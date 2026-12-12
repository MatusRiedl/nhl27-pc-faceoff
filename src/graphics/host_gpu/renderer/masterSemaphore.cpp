#include "graphics/host_gpu/renderer/masterSemaphore.h"

#include "graphics/host_gpu/renderer/commandScheduler.h"

#include "common/assert.h"
#include "common/experiments.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "common/debugCounters.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/frameBreakdown.h"
#include "kernel/memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace Libs::Graphics {

// NHL27LONGWAIT (KYTY_PERF_STATS): host-GPU waits of 3 ms or more, grouped by host call stack, the
// top entries by time every 5 s. The exe is linked at a fixed base: resolve the addresses with the
// linker map (address - 0x140000000 = RVA).
static void NoteLongWait(uint64_t ns, bool on_gpu_thread) {
	struct Stat {
		uint64_t                count = 0;
		uint64_t                ns    = 0;
		uint64_t                max   = 0;
		bool                    gpu   = false;
		std::array<uint64_t, 12> frames {};
		int                     depth = 0;
	};
	static std::mutex                         mutex;
	static std::unordered_map<uint64_t, Stat> stats;
	static auto                               last = std::chrono::steady_clock::now();

	std::array<uint64_t, 12> frames {};
	const int depth = LibKernel::Memory::CaptureHostStack(frames.data(), static_cast<int>(frames.size()));
	uint64_t  key   = 1469598103934665603ull;
	for (int i = 0; i < depth; i++) {
		key = (key ^ frames[static_cast<size_t>(i)]) * 1099511628211ull;
	}
	std::scoped_lock lock(mutex);
	auto& stat = stats[key];
	stat.count++;
	stat.ns += ns;
	stat.max = std::max(stat.max, ns);
	stat.gpu = on_gpu_thread;
	stat.frames = frames;
	stat.depth  = depth;
	const auto now = std::chrono::steady_clock::now();
	if (now - last < std::chrono::seconds(5)) {
		return;
	}
	last = now;
	std::vector<const Stat*> top;
	for (const auto& [k, s]: stats) {
		top.push_back(&s);
	}
	std::sort(top.begin(), top.end(), [](const Stat* a, const Stat* b) { return a->ns > b->ns; });
	for (size_t i = 0; i < top.size() && i < 6; i++) {
		const auto& s = *top[i];
		std::printf("NHL27LONGWAIT: count=%" PRIu64 " ms=%.1f max_ms=%.1f gpu_thread=%d stack=", s.count,
		            static_cast<double>(s.ns) / 1e6, static_cast<double>(s.max) / 1e6, s.gpu ? 1 : 0);
		for (int f = 0; f < s.depth; f++) {
			std::printf("%s0x%" PRIx64, f == 0 ? "" : ",", s.frames[static_cast<size_t>(f)]);
		}
		std::printf("\n");
	}
	std::fflush(stdout);
	stats.clear();
}

MasterSemaphore::MasterSemaphore(GraphicContext& graphics): m_graphics(graphics) {
	vk::SemaphoreTypeCreateInfo type_info {};
	type_info.semaphoreType = vk::SemaphoreType::eTimeline;
	type_info.initialValue  = 0;

	vk::SemaphoreCreateInfo create_info {};
	create_info.pNext = &type_info;

	const auto result = m_graphics.device.createSemaphore(&create_info, nullptr, &m_semaphore);
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess || m_semaphore == nullptr);
}

MasterSemaphore::~MasterSemaphore() {
	if (m_semaphore != nullptr) {
		m_graphics.device.destroySemaphore(m_semaphore, nullptr);
	}
}

void MasterSemaphore::Refresh() {
	uint64_t   counter = 0;
	const auto result  = m_graphics.device.getSemaphoreCounterValue(m_semaphore, &counter);
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess);

	auto known = m_gpu_tick.load(std::memory_order_acquire);
	while (known < counter &&
	       !m_gpu_tick.compare_exchange_weak(known, counter, std::memory_order_release,
	                                         std::memory_order_relaxed)) {
	}
}

// One line for each wait for the card of 100 ms or more. behind = how many submissions the card still had
// to finish when the wait began (about 33 submissions are one frame): a small number with a long wait
// means the card or the operating system stood still, a big number means the emulator ran far ahead.
// Out of line: MasterSemaphore::Wait keeps its control flow.
// commandScheduler.cpp: the card's own times for the waited submission (KYTY_LONGWAIT_GPU=1).
void GpuLongWaitReport(uint64_t tick);

[[gnu::noinline]] static void LongWaitLog(uint64_t tick, uint64_t known, std::chrono::steady_clock::time_point start,
                                          const GraphicContext& graphics, bool gpu_thread) {
	const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
	if (ms < 100.0) {
		return;
	}
	std::printf("NHL27LONGWAIT: ms=%.1f tick=%llu behind=%llu thread=%s used_mb=%llu\n", ms,
	            static_cast<unsigned long long>(tick), static_cast<unsigned long long>(tick - std::min(tick, known)),
	            gpu_thread ? "draw" : "other",
	            static_cast<unsigned long long>(graphics.GetDeviceMemoryUsage() >> 20u));
	GpuLongWaitReport(tick);
}

// KYTY_WAIT_SLICE_US=N (test switch, 0 = off = default): the wait for the card is a row of waits of N microseconds
// each, in place of one wait with no time limit. It answers one question: when a wait for ONE small submission
// takes 100-500 ms, is the card busy for that time, or does the wait return late? With slices, a late return is
// at most one slice long. late = the slices that ended by time while the card had the tick already.
// Out of line: MasterSemaphore::Wait keeps its control flow.
[[gnu::noinline]] static vk::Result WaitForTick(const GraphicContext& graphics, const vk::SemaphoreWaitInfo& info,
                                                vk::Semaphore semaphore, uint64_t tick) {
	static const uint64_t slice_ns = [] {
		const char* value = std::getenv("KYTY_WAIT_SLICE_US");
		return value != nullptr ? std::strtoull(value, nullptr, 10) * 1000 : uint64_t {0};
	}();
	if (slice_ns == 0) {
		return graphics.device.waitSemaphores(&info, UINT64_MAX);
	}
	const auto start  = std::chrono::steady_clock::now();
	uint32_t   slices = 0;
	uint32_t   late   = 0;
	vk::Result result = vk::Result::eTimeout;
	while ((result = graphics.device.waitSemaphores(&info, slice_ns)) == vk::Result::eTimeout) {
		slices++;
		uint64_t counter = 0;
		if (graphics.device.getSemaphoreCounterValue(semaphore, &counter) == vk::Result::eSuccess && counter >= tick) {
			late++;
		}
	}
	static std::atomic<uint32_t> lines {0};
	const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
	if ((late != 0 || ms >= 50.0) && lines.fetch_add(1, std::memory_order_relaxed) < 400) {
		std::printf("NHL27WAITSLICE: ms=%.1f slices=%u late=%u tick=%llu\n", ms, slices, late,
		            static_cast<unsigned long long>(tick));
	}
	return result;
}

void MasterSemaphore::Wait(uint64_t tick) {
	if (IsFree(tick)) {
		return;
	}
	Refresh();
	if (IsFree(tick)) {
		return;
	}

	// KYTY_PERF_STATS: time the GPU thread spends blocked on host GPU progress.
	const bool on_gpu_thread = GuestGpu::IsGpuThread();
	FrameBreakdown::Timer wait_timer(FrameBreakdown::g_counters.gpu_wait_ns, on_gpu_thread);
	FrameBreakdown::GpuBusyScope busy_scope(FrameBreakdown::GB_WAIT);
	if (on_gpu_thread) {
		FrameBreakdown::Add(FrameBreakdown::g_counters.gpu_wait_count);
	}

	vk::SemaphoreWaitInfo wait_info {};
	wait_info.semaphoreCount = 1;
	wait_info.pSemaphores    = &m_semaphore;
	wait_info.pValues        = &tick;

	const bool timed  = BufferCache::PerfTimersEnabled() && GuestGpu::IsGpuThread();
	const bool stats  = FrameBreakdown::Enabled();
	const auto start  = timed || stats ? std::chrono::steady_clock::now()
	                                   : std::chrono::steady_clock::time_point {};
	Common::Timeline::Mark("host-wait", tick);
	Common::Timeline::MarkStack();
	Common::DebugCounters::ScopedTimer timer(Common::DebugCounters::Counter::GpuWaits,
	                                         Common::DebugCounters::Counter::GpuWaitNs);
	const auto long_known = KnownGpuTick();
	const auto long_start = std::chrono::steady_clock::now();
	const auto result = WaitForTick(m_graphics, wait_info, m_semaphore, tick);
	LongWaitLog(tick, long_known, long_start, m_graphics, on_gpu_thread);
	Common::Timeline::Mark("host-done", tick);
	// Diagnostic (not a fix): the third-party menu crash aborted here with no
	// result recorded, so a device-lost, a timeout and any other failure all
	// looked identical in the log. Print the actual result and tick before
	// aborting so the next crash log names the failure. vk::Result values:
	// 0 = eSuccess, 2 = eTimeout, -4 = eErrorDeviceLost.
	if (result != vk::Result::eSuccess) {
		std::printf("NHL27SEMAWAIT: waitSemaphores failed result=%d tick=%llu gpu_thread=%d\n",
			static_cast<int>(result), static_cast<unsigned long long>(tick),
			on_gpu_thread ? 1 : 0);
		std::fflush(stdout);
		// Diagnostic (not a fix): ReportDeviceLost already exists and
		// VK_EXT_device_fault is enabled at device creation, but the
		// semaphore-wait path never called it, so device-lost crashes
		// aborted with no NHL26FAULT lines in the log. Dump breadcrumbs
		// and fault info before aborting, device-lost only.
		if (result == vk::Result::eErrorDeviceLost) {
			ReportDeviceLost(m_graphics);
		}
	}
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess);
	if (stats) {
		const auto ns = static_cast<uint64_t>(
		    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
		if (ns >= 3000000u) {
			NoteLongWait(ns, on_gpu_thread);
		}
	}
	if (timed) {
		BufferCache::PerfAddTime(BufferCache::PerfTimer::GpuWait,
		                         static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
		                             std::chrono::steady_clock::now() - start).count()));
	}
	Refresh();
}

// Wait with a timeout (duy64 e5afd69c): the same fast path and accounting as Wait, but the
// semaphore wait ends after timeout_ns and the caller learns whether the tick completed. A
// timeout is not an error; any other failure keeps Wait's diagnostics and abort. Wait itself is
// left as it is (a separate function keeps its PGO profile). WaitFor does not call NoteLongWait:
// a second caller would stop that static function from being inlined into Wait and change Wait's
// CFG, and with it Wait's PGO profile. NHL27RDWAIT times these waits instead; an escape's long
// wait still goes through Wait.
bool MasterSemaphore::WaitFor(uint64_t tick, uint64_t timeout_ns) {
	if (IsFree(tick)) {
		return true;
	}
	Refresh();
	if (IsFree(tick)) {
		return true;
	}

	const bool on_gpu_thread = GuestGpu::IsGpuThread();
	FrameBreakdown::Timer wait_timer(FrameBreakdown::g_counters.gpu_wait_ns, on_gpu_thread);
	FrameBreakdown::GpuBusyScope busy_scope(FrameBreakdown::GB_WAIT);
	if (on_gpu_thread) {
		FrameBreakdown::Add(FrameBreakdown::g_counters.gpu_wait_count);
	}

	vk::SemaphoreWaitInfo wait_info {};
	wait_info.semaphoreCount = 1;
	wait_info.pSemaphores    = &m_semaphore;
	wait_info.pValues        = &tick;

	const bool timed = BufferCache::PerfTimersEnabled() && on_gpu_thread;
	const auto start = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
	Common::Timeline::Mark("host-wait", tick);
	Common::Timeline::MarkStack();
	Common::DebugCounters::ScopedTimer timer(Common::DebugCounters::Counter::GpuWaits,
	                                         Common::DebugCounters::Counter::GpuWaitNs);
	const auto result = m_graphics.device.waitSemaphores(&wait_info, timeout_ns);
	Common::Timeline::Mark("host-done", tick);
	if (result != vk::Result::eSuccess && result != vk::Result::eTimeout) {
		std::printf("NHL27SEMAWAIT: waitSemaphores failed result=%d tick=%llu gpu_thread=%d (timed wait)\n",
		            static_cast<int>(result), static_cast<unsigned long long>(tick), on_gpu_thread ? 1 : 0);
		std::fflush(stdout);
		if (result == vk::Result::eErrorDeviceLost) {
			ReportDeviceLost(m_graphics);
		}
	}
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess && result != vk::Result::eTimeout);
	Refresh();
	if (result != vk::Result::eSuccess) {
		return false;
	}
	if (timed) {
		BufferCache::PerfAddTime(BufferCache::PerfTimer::GpuWait,
		                         static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
		                             std::chrono::steady_clock::now() - start).count()));
	}
	return true;
}

} // namespace Libs::Graphics
