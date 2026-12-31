#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/cache/readbackWindow.h"
#include "graphics/host_gpu/pageWriteSeq.h"
#include "common/experiments.h"
#include "common/hitchWhy.h"

#include "common/alignment.h"
#include "common/assert.h"
#include "common/debugCounters.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/runtimeFlags.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/frameBreakdown.h"
#include "graphics/host_gpu/renderer/frameDump.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/shader.h"
#include "kernel/eventFlag.h"
#include "kernel/memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <bit>
#include <memory>
#include <tuple>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <string>
#include <utility>
#include <vector>

#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#endif

namespace Libs::Graphics {

namespace {

constexpr uint64_t MiB           = 1024 * 1024;

// The reusable download buffer. KYTY_DBG_DOWNLOAD_BUFFER_MB=n (1..1024) is a test switch: a small
// value sends the larger downloads to buffers of their own.
uint64_t DownloadBufferSize() {
	if (const char* value = std::getenv("KYTY_DBG_DOWNLOAD_BUFFER_MB"); value != nullptr && value[0] != 0) {
		return static_cast<uint64_t>(std::clamp(std::atoi(value), 1, 1024)) * MiB;
	}
	return 64 * MiB;
}
constexpr uint64_t GdsBufferSize = 64 * 1024;

bool EnvFlag(const char* name) {
	const char* setting = std::getenv(name);
	return setting != nullptr && setting[0] == '1';
}

// KYTY_READBACK_WINDOW_KIB: read-back window in KiB, a power of two from 16 to 4096; anything else is off.
uint64_t ReadbackWindowBytes() {
	static const uint64_t bytes = [] {
		const char* value = std::getenv("KYTY_READBACK_WINDOW_KIB");
		const auto  kib   = value != nullptr ? std::strtoull(value, nullptr, 10) : 0ull;
		const bool  valid = kib >= 16 && kib <= 4096 && (kib & (kib - 1)) == 0;
		if (valid) {
			std::printf("NHL27READWIN kib=%llu\n", static_cast<unsigned long long>(kib));
		}
		return valid ? kib * 1024 : 0ull;
	}();
	return bytes;
}

// KYTY_PERF_STATS=1: count synchronous GPU->CPU readbacks (ReadMemory -> DownloadBufferMemory).
constexpr size_t PerfBuckets = 4; // color clear, fault, invalidate (CPU write), other
struct PerfStats {
	std::atomic<uint64_t> waits[PerfBuckets] {};
	std::atomic<uint64_t> wait_ns[PerfBuckets] {};
	std::atomic<uint64_t> events[static_cast<size_t>(BufferCache::PerfEvent::Count)] {};
	std::atomic<uint32_t> pm4_op {0};
	std::atomic<uint64_t> created_bytes {0};
	std::atomic<uint64_t> memory_used {0};
	std::atomic<uint64_t> texture_trigger {0};
	std::atomic<uint64_t> buffer_trigger {0};
	std::atomic<uint64_t> timer_count[static_cast<size_t>(BufferCache::PerfTimer::Count)] {};
	std::atomic<uint64_t> timer_ns[static_cast<size_t>(BufferCache::PerfTimer::Count)] {};
	// Only touched from the GPU thread.
	uint64_t                              last_waits[PerfBuckets] {};
	uint64_t                              last_wait_ns[PerfBuckets] {};
	uint64_t last_events[static_cast<size_t>(BufferCache::PerfEvent::Count)] {};
	std::chrono::steady_clock::time_point last_print {};
};
PerfStats g_perf;

// NHL27MEM: the game buffers alive now, their bytes, and the largest one created since the last
// line (swapchain.cpp prints them every 30 s). Updated on create/delete, read from another thread.
std::atomic<uint64_t> g_mem_buffers {0};
std::atomic<uint64_t> g_mem_bytes {0};
std::atomic<uint64_t> g_mem_largest {0};
std::atomic<uint64_t> g_mem_retries {0};

// The fence wait of a read-back on the second queue. A failure means the card is lost: the
// breadcrumbs and the driver's fault record are printed before the caller stops the program
// (this path printed nothing before). Out of line: the caller keeps its control flow.
[[gnu::noinline]] static vk::Result ReadbackFenceWait(GraphicContext& graphics, const vk::Fence& fence) {
	const auto result = graphics.device.waitForFences(1, &fence, VK_TRUE, UINT64_MAX);
	if (result != vk::Result::eSuccess) {
		std::printf("NHL27READBACK: the fence wait failed (%s)\n", vk::to_string(result).c_str());
		std::fflush(stdout);
		ReportDeviceLost(graphics);
	}
	return result;
}

// KYTY_MEM_REPORT=1 (diagnostic): one line for each game buffer of 32 MiB or more that is made or
// deleted, with the kind of card write that asked for it. Out of line: the callers keep their
// control flow.
[[gnu::noinline]] static void BigBufferLog(const char* what, uint64_t vaddr, uint64_t size, const char* writer) {
	static const bool report = std::getenv("KYTY_MEM_REPORT") != nullptr;
	if (!report || size < (32ull << 20u)) {
		return;
	}
	std::printf("NHL27BIGBUF: %s addr=0x%llx size=0x%llx mb=%llu writer=%s\n", what,
	            static_cast<unsigned long long>(vaddr), static_cast<unsigned long long>(size),
	            static_cast<unsigned long long>(size >> 20u), writer != nullptr ? writer : "-");
}

// KYTY_GC_EVICT_DIRTY=0 (test switch): the cleaner keeps buffers that the card wrote, also when memory is
// critical. Default 1: it copies them back to game memory and deletes them (a full wait for the card).
// Out of line: RunGarbageCollector keeps its control flow.
[[gnu::noinline]] static bool GcEvictsDirty(bool aggressive) {
	static const bool allowed = [] {
		const char* value = std::getenv("KYTY_GC_EVICT_DIRTY");
		return value == nullptr || value[0] != '0';
	}();
	return aggressive && allowed;
}

// KYTY_GC_DIRTY_AGE=N (test switch): when memory is critical, a card-written buffer is copied back only
// after N cleaner ticks without use (about 33 ticks are one frame). Default 80, as before: the scan visits
// only buffers that are idle for 80 ticks. Out of line: RunGarbageCollector keeps its control flow.
// KYTY_GC_DIRTY_MIN_KB=N: a smaller one stays on the card. Copying it back waits for the card (up to 170 ms
// on a full one) and frees nothing that matters. Default 256; 0 = every size, as before.
[[gnu::noinline]] static bool GcDirtyOldEnough(bool evict_dirty, uint64_t now, uint64_t last_used, uint64_t size) noexcept {
	static const uint64_t min_size = [] {
		const char* value = std::getenv("KYTY_GC_DIRTY_MIN_KB");
		return (value != nullptr ? std::strtoull(value, nullptr, 10) : uint64_t {256}) << 10u;
	}();
	static const uint64_t age = [] {
		const char* value = std::getenv("KYTY_GC_DIRTY_AGE");
		return value != nullptr ? std::strtoull(value, nullptr, 10) : uint64_t {80};
	}();
	return evict_dirty && size >= min_size && now - std::min(now, last_used) >= age;
}

// One line for each cleaner pass that copied card-written buffers back: how many, how big, how long.
// scan = the copy commands, card = the wait for the card, publish = the wait for the copies to reach
// game memory. Printed with KYTY_MEM_REPORT=1, or without it when the pass took 100 ms or more.
struct GcPassTimes {
	std::chrono::steady_clock::time_point start, scanned, card_done, published;
};

[[gnu::noinline]] static void GcDownloadLog(size_t count, uint64_t bytes, uint64_t biggest, uint64_t used,
                                            const GcPassTimes& times) {
	static const bool report = std::getenv("KYTY_MEM_REPORT") != nullptr;
	const auto        span   = [](auto from, auto to) {
		return std::chrono::duration<double, std::milli>(to - from).count();
	};
	const double ms = span(times.start, std::chrono::steady_clock::now());
	if (!report && ms < 100.0) {
		return;
	}
	std::printf("NHL27BUFGC: copied back n=%zu mb=%.1f biggest_mb=%.1f ms=%.1f used_mb=%llu scan=%.1f card=%.1f "
	            "publish=%.1f\n",
	            count, static_cast<double>(bytes) / 1048576.0, static_cast<double>(biggest) / 1048576.0, ms,
	            static_cast<unsigned long long>(used >> 20u), span(times.start, times.scanned),
	            span(times.scanned, times.card_done), span(times.card_done, times.published));
}

void NoteBufferCreated(uint64_t size) {
	g_mem_buffers.fetch_add(1, std::memory_order_relaxed);
	g_mem_bytes.fetch_add(size, std::memory_order_relaxed);
	auto largest = g_mem_largest.load(std::memory_order_relaxed);
	while (size > largest &&
	       !g_mem_largest.compare_exchange_weak(largest, size, std::memory_order_relaxed)) {
	}
}

void NoteBufferDeleted(uint64_t size) {
	g_mem_buffers.fetch_sub(1, std::memory_order_relaxed);
	g_mem_bytes.fetch_sub(size, std::memory_order_relaxed);
}

// Per-4KiB-page statistics of fault-triggered downloads; GPU thread only, reset every print.
struct FaultPageStat {
	uint64_t    count       = 0;
	uint64_t    bytes       = 0;
	uint64_t    exact       = 0; // faulting byte itself was GPU-dirty
	uint64_t    tid         = 0;
	bool        gpu_thread  = false;
	const char* writer      = "?";
	uint64_t    writer_hash = 0;
	double      ms          = 0;
	uint32_t    pm4_op      = 0; // PM4 opcode being processed when the GPU thread itself faulted
	const char* via         = "fault";
};
std::unordered_map<uint64_t, FaultPageStat> g_fault_pages;

// Namespace-scope constants: these gates run on every buffer operation, and a function-local
// static costs a thread-safe-static guard check per call.
const bool g_perf_stats_enabled = EnvFlag("KYTY_PERF_STATS");
const bool g_perf_no_sync_readback = EnvFlag("KYTY_PERF_NO_SYNC_READBACK");

bool PerfStatsEnabled() {
	return g_perf_stats_enabled;
}

// NHL27RDSPLIT: where a guest thread's ReadMemory goes, summed over guest threads, reads and writes apart.
// hop: queued until the GPU thread takes the urgent command. lambda: the GPU thread's part, which holds
// finish (pending guest reads that overlap), copy (DownloadBufferMemory) and flush. back: GPU thread done
// until the guest thread runs. retry: waits for an unfinished writer. wait: the async read's tick and its
// publish. hop2, pub: the second round trip of an async read.
enum RdSplitPart : size_t { RdHop, RdLambda, RdFinish, RdCopy, RdFlush, RdBack, RdRetry, RdWait, RdHop2, RdPub, RdParts };

struct RdSplitTrace {
	uint64_t writer = 0; // Hash of the shader that wrote the page (KYTY_DBG_READ_CENSUS).
	uint64_t ns[RdParts] {};
	uint64_t entered     = 0;
	uint64_t left        = 0;
	uint64_t bytes       = 0;
	bool     downloaded  = false;
	bool     writer_done = false;
};

struct RdSplitStat {
	std::atomic<uint64_t> ns[RdParts] {};
	std::atomic<uint64_t> n {0};
	std::atomic<uint64_t> downloads {0};
	std::atomic<uint64_t> writer_done {0};
	std::atomic<uint64_t> bytes {0};
	std::atomic<uint64_t> total_ns {0};
};
RdSplitStat           g_rd_split[2]; // read, write
std::atomic<uint64_t> g_rd_publish_n {0};
std::atomic<uint64_t> g_rd_publish_ns {0};

// GPU-written bytes: per tick without repeats, the volume an eager write-back would copy, and raw by source.
struct RdSplitWrites {
	std::mutex lock;
	RangeSet   open;
	uint64_t   open_tick   = 0;
	uint64_t   write_ticks = 0;
	uint64_t   unique      = 0;
	uint64_t   bound       = 0;
	uint64_t   parsed      = 0;
};
RdSplitWrites g_rd_writes;

void RdSplitNoteWrite(uint64_t tick, uint64_t vaddr, uint64_t size, bool parsed) {
	auto&       w = g_rd_writes;
	std::unique_lock lock(w.lock);
	if (tick != w.open_tick) {
		w.open.ForEach([&](uint64_t begin, uint64_t end) { w.unique += end - begin; });
		w.open.Clear();
		w.open_tick = tick;
		w.write_ticks++;
	}
	w.open.Add(vaddr, size);
	(parsed ? w.parsed : w.bound) += size;
}

// Adds the time since its construction to one part of a trace.
class RdSplitSpan {
public:
	RdSplitSpan(RdSplitTrace& trace, RdSplitPart part, bool enabled)
	    : m_slot(enabled ? &trace.ns[part] : nullptr), m_start(enabled ? FrameBreakdown::NowNs() : 0) {}
	~RdSplitSpan() {
		if (m_slot != nullptr) {
			*m_slot += FrameBreakdown::NowNs() - m_start;
		}
	}
	RdSplitSpan(const RdSplitSpan&)            = delete;
	RdSplitSpan& operator=(const RdSplitSpan&) = delete;

private:
	uint64_t* m_slot;
	uint64_t  m_start;
};

// Stamps the moment a lambda is left, on every way out.
struct RdSplitLeave {
	uint64_t* left;
	~RdSplitLeave() {
		if (left != nullptr) {
			*left = FrameBreakdown::NowNs();
		}
	}
};

void RdSplitCommit(const RdSplitTrace& trace, bool is_write, uint64_t total_ns) {
	auto& stat = g_rd_split[is_write ? 1 : 0];
	for (size_t i = 0; i < RdParts; ++i) {
		stat.ns[i].fetch_add(trace.ns[i], std::memory_order_relaxed);
	}
	stat.n.fetch_add(1, std::memory_order_relaxed);
	stat.downloads.fetch_add(trace.downloaded ? 1 : 0, std::memory_order_relaxed);
	stat.writer_done.fetch_add(trace.writer_done ? 1 : 0, std::memory_order_relaxed);
	stat.bytes.fetch_add(trace.bytes, std::memory_order_relaxed);
	stat.total_ns.fetch_add(total_ns, std::memory_order_relaxed);
}

// NHL27RDFROM (KYTY_DBG_READ_CENSUS=1 with KYTY_PERF_STATS=1): which game code reads card-written memory
// (fault = its address), what wrote it, and how many reads hit a page that was also read 4 to 60 ms before
// (again): such pages could be copied ahead of the read. Every 5 s, the ten most expensive.
bool RdCensusEnabled() {
	static const bool on = std::getenv("KYTY_DBG_READ_CENSUS") != nullptr;
	return on;
}

void RdCensus(uint64_t rip, uint64_t writer, bool is_write, uint64_t vaddr, uint64_t bytes, uint64_t ns) {
	struct Entry {
		uint64_t n = 0, again = 0, bytes = 0, ns = 0, last = 0;
	};
	static std::mutex                                                   lock;
	static std::map<std::tuple<uint64_t, uint64_t, bool>, Entry>        entries;
	static std::unordered_map<uint64_t, uint64_t>                       pages;
	static uint64_t                                                     printed = 0;
	const uint64_t                                                      now     = FrameBreakdown::NowNs();
	std::scoped_lock                                                    guard(lock);
	auto&                                                               entry = entries[{rip, writer, is_write}];
	auto&                                                               seen  = pages[vaddr & ~(TRACKER_PAGE_SIZE - 1)];
	entry.n++;
	entry.again += now - seen >= 4000000 && now - seen <= 60000000 ? 1 : 0;
	entry.bytes += bytes;
	entry.ns += ns;
	entry.last = vaddr;
	seen       = now;
	if (now - printed < 5000000000ull) {
		return;
	}
	printed = now;
	std::vector<std::pair<std::tuple<uint64_t, uint64_t, bool>, Entry>> top(entries.begin(), entries.end());
	std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
	for (size_t i = 0; i < top.size() && i < 10; ++i) {
		const auto& [key, e] = top[i];
		std::printf("NHL27RDFROM: %s rip=0x%llx writer=%016llx n=%llu again=%llu KiB=%llu ms=%.1f last=0x%llx\n",
		            std::get<2>(key) ? "write" : "read", static_cast<unsigned long long>(std::get<0>(key)),
		            static_cast<unsigned long long>(std::get<1>(key)), static_cast<unsigned long long>(e.n),
		            static_cast<unsigned long long>(e.again), static_cast<unsigned long long>(e.bytes / 1024),
		            static_cast<double>(e.ns) / 1e6, static_cast<unsigned long long>(e.last));
	}
	entries.clear();
	pages.clear();
}

void RdSplitPrint(uint64_t flips, uint64_t tick) {
	static const char* const kinds[2] = {"read", "write"};
	for (size_t kind = 0; kind < 2; ++kind) {
		auto& stat = g_rd_split[kind];
		double ms[RdParts] {};
		for (size_t i = 0; i < RdParts; ++i) {
			ms[i] = static_cast<double>(stat.ns[i].exchange(0, std::memory_order_relaxed)) / 1e6;
		}
		std::printf("NHL27RDSPLIT: %s n=%llu dl=%llu writer_done=%llu MiB=%.1f total_ms=%.1f hop=%.1f lambda=%.1f "
		            "finish=%.1f copy=%.1f flush=%.1f back=%.1f retry=%.1f wait=%.1f hop2=%.1f pub=%.1f\n",
		            kinds[kind], static_cast<unsigned long long>(stat.n.exchange(0, std::memory_order_relaxed)),
		            static_cast<unsigned long long>(stat.downloads.exchange(0, std::memory_order_relaxed)),
		            static_cast<unsigned long long>(stat.writer_done.exchange(0, std::memory_order_relaxed)),
		            static_cast<double>(stat.bytes.exchange(0, std::memory_order_relaxed)) / (1024.0 * 1024.0),
		            static_cast<double>(stat.total_ns.exchange(0, std::memory_order_relaxed)) / 1e6, ms[RdHop],
		            ms[RdLambda], ms[RdFinish], ms[RdCopy], ms[RdFlush], ms[RdBack], ms[RdRetry], ms[RdWait],
		            ms[RdHop2], ms[RdPub]);
	}
	static uint64_t last_tick = 0;
	auto&           w         = g_rd_writes;
	std::unique_lock lock(w.lock);
	std::printf("NHL27RDSPLIT: gpu_writes flips=%llu ticks=%llu write_ticks=%llu unique_MiB=%.1f bound_MiB=%.1f "
	            "parsed_MiB=%.1f publish_n=%llu publish_ms=%.1f\n",
	            static_cast<unsigned long long>(flips), static_cast<unsigned long long>(tick - last_tick),
	            static_cast<unsigned long long>(w.write_ticks), static_cast<double>(w.unique) / (1024.0 * 1024.0),
	            static_cast<double>(w.bound) / (1024.0 * 1024.0), static_cast<double>(w.parsed) / (1024.0 * 1024.0),
	            static_cast<unsigned long long>(g_rd_publish_n.exchange(0, std::memory_order_relaxed)),
	            static_cast<double>(g_rd_publish_ns.exchange(0, std::memory_order_relaxed)) / 1e6);
	last_tick     = tick;
	w.write_ticks = 0;
	w.unique      = 0;
	w.bound       = 0;
	w.parsed      = 0;
}

// Reads of large pictures from game memory. A scene change sends hundreds of megabytes, and the draw thread alone needs
// 100 ms for that: helper threads share the copy (the draw thread waits for them, so nothing else changes).
// KYTY_COPY_THREADS=<0-6>: helper threads, 0 = the draw thread copies alone. KYTY_COPY_AB=1 (test only): every second
// copy without the helpers.
class CopyHelpers {
public:
	static constexpr uint64_t kMinBytes   = 2 * 1024 * 1024;
	static constexpr uint64_t kChunkBytes = 512 * 1024;

	static CopyHelpers& Instance() {
		static auto* instance = new CopyHelpers;
		return *instance;
	}

	bool Read(uint64_t vaddr, uint8_t* data, uint64_t size) {
		using Clock = std::chrono::steady_clock;
		std::lock_guard owner(m_owner);
		const auto      begin = Clock::now();
		const bool      share = m_count != 0 && !(m_ab && (m_alternate = !m_alternate));
		bool            ok    = true;
		if (share) {
			{
				std::unique_lock lock(m_mutex);
				m_idle.wait(lock, [this] { return m_active == 0; });
				m_vaddr  = vaddr;
				m_data   = data;
				m_size   = size;
				m_failed = false;
				m_next.store(0, std::memory_order_relaxed);
				m_job++;
			}
			m_wake.notify_all();
			Work();
			std::unique_lock lock(m_mutex);
			m_idle.wait(lock, [this] { return m_active == 0; });
			ok = !m_failed.load(std::memory_order_relaxed);
		} else {
			ok = Libs::LibKernel::Memory::TryReadSparseBacking(vaddr, data, size);
		}
		const auto end = Clock::now();
		auto&      sum = m_stats[share ? 1 : 0];
		const auto ms  = std::chrono::duration<double, std::milli>(end - begin).count();
		sum.n++;
		sum.bytes += size;
		sum.ms += ms;
		if (end >= m_report) {
			m_report = end + std::chrono::seconds(10);
			std::printf("NHL27COPY: helpers=%u alone n=%u MiB=%.1f ms=%.1f shared n=%u MiB=%.1f ms=%.1f\n", m_count, m_stats[0].n,
			            static_cast<double>(m_stats[0].bytes) / (1024.0 * 1024.0), m_stats[0].ms, m_stats[1].n,
			            static_cast<double>(m_stats[1].bytes) / (1024.0 * 1024.0), m_stats[1].ms);
			std::fflush(stdout);
			m_stats = {};
		}
		return ok;
	}

private:
	struct Stats {
		uint32_t n     = 0;
		uint64_t bytes = 0;
		double   ms    = 0.0;
	};

	CopyHelpers() {
		const char* value = std::getenv("KYTY_COPY_THREADS");
		m_count           = value == nullptr ? 0u : static_cast<uint32_t>(std::clamp(std::atoi(value), 0, 6));
		m_ab              = EnvFlag("KYTY_COPY_AB");
		for (uint32_t i = 0; i < m_count; i++) {
			std::thread([this] { Run(); }).detach();
		}
	}
	void Work() {
		while (true) {
			const auto offset = m_next.fetch_add(kChunkBytes, std::memory_order_relaxed);
			if (offset >= m_size) {
				return;
			}
			if (!Libs::LibKernel::Memory::TryReadSparseBacking(m_vaddr + offset, m_data + offset,
			                                                   std::min(kChunkBytes, m_size - offset))) {
				m_failed.store(true, std::memory_order_relaxed);
			}
		}
	}
	void Run() {
		uint64_t         seen = 0;
		std::unique_lock lock(m_mutex);
		while (true) {
			m_wake.wait(lock, [&] { return m_job != seen; });
			seen = m_job;
			m_active++;
			lock.unlock();
			Work();
			lock.lock();
			if (--m_active == 0) {
				m_idle.notify_all();
			}
		}
	}

	uint32_t                              m_count     = 0;
	bool                                  m_ab        = false;
	bool                                  m_alternate = false;
	std::mutex                            m_owner;
	std::mutex                            m_mutex;
	std::condition_variable               m_wake;
	std::condition_variable               m_idle;
	uint64_t                              m_job    = 0;
	uint32_t                              m_active = 0;
	uint64_t                              m_vaddr  = 0;
	uint8_t*                              m_data   = nullptr;
	uint64_t                              m_size   = 0;
	std::atomic<uint64_t>                 m_next {0};
	std::atomic<bool>                     m_failed {false};
	std::array<Stats, 2>                  m_stats {};
	std::chrono::steady_clock::time_point m_report = std::chrono::steady_clock::now() + std::chrono::seconds(10);
};

[[gnu::noinline]] bool ReadImageBacking(uint64_t vaddr, uint8_t* data, uint64_t size) {
	return size >= CopyHelpers::kMinBytes ? CopyHelpers::Instance().Read(vaddr, data, size)
	                                      : Libs::LibKernel::Memory::TryReadSparseBacking(vaddr, data, size);
}

std::pair<Buffer*, uint64_t> UploadMemory(GraphicContext& graphics, CommandScheduler& scheduler,
                                        StreamBuffer& staging, uint64_t size, uint64_t alignment,
                                        vk::BufferUsageFlags usage, const auto& write) {
	const auto [mapped, offset] = staging.Map(size, alignment);
	if (mapped != nullptr) {
		write(mapped, offset);
		staging.Commit();
		return {&staging, offset};
	}

	// Large transfers use the same one-time host allocation as ordinary buffer uploads.
	auto temporary = std::make_unique<Buffer>(graphics, scheduler, MemoryUsage::Upload, 0,
	                                         usage, size);
	write(temporary->Mapped().data(), 0);
	temporary->Flush(0, size);
	auto* buffer = temporary.get();
	scheduler.DeferOperation([owner = std::move(temporary)]() mutable { owner.reset(); });
	return {buffer, 0};
}

} // namespace

bool BufferCache::GuestSyncOnly() {
	return Common::RuntimeFlags::CurrentBit(Common::RuntimeFlags::kBitGuestSync);
}

bool BufferCache::PerfNoSyncReadback() {
	return g_perf_no_sync_readback;
}

void BufferCache::PerfSetPm4Op(uint32_t opcode) {
	if (PerfStatsEnabled()) {
		g_perf.pm4_op.store(opcode, std::memory_order_relaxed);
	}
}

bool BufferCache::PerfTimersEnabled() {
	return PerfStatsEnabled();
}

void BufferCache::PerfAddTime(PerfTimer timer, uint64_t ns) {
	const auto index = static_cast<size_t>(timer);
	g_perf.timer_count[index].fetch_add(1, std::memory_order_relaxed);
	g_perf.timer_ns[index].fetch_add(ns, std::memory_order_relaxed);
}

void BufferCache::PerfSetMemoryUsage(uint64_t used, uint64_t texture_trigger, uint64_t buffer_trigger) {
	if (!PerfStatsEnabled()) return;
	g_perf.memory_used.store(used, std::memory_order_relaxed);
	if (texture_trigger != 0) g_perf.texture_trigger.store(texture_trigger, std::memory_order_relaxed);
	if (buffer_trigger != 0) g_perf.buffer_trigger.store(buffer_trigger, std::memory_order_relaxed);
}

uint64_t BufferCache::PerfFlipCount() {
	return g_perf.events[static_cast<size_t>(PerfEvent::Flip)].load(std::memory_order_relaxed);
}

void BufferCache::PerfCount(PerfEvent event) {
	if (PerfStatsEnabled()) {
		g_perf.events[static_cast<size_t>(event)].fetch_add(1, std::memory_order_relaxed);
	}
}

void BufferCache::PerfMaybePrint() {
	if (!PerfStatsEnabled()) {
		return;
	}
	const auto now = std::chrono::steady_clock::now();
	if (g_perf.last_print == std::chrono::steady_clock::time_point {}) {
		g_perf.last_print = now;
		return;
	}
	const double seconds = std::chrono::duration<double>(now - g_perf.last_print).count();
	if (seconds < 5.0) {
		return;
	}
	g_perf.last_print = now;
	uint64_t waits[PerfBuckets] {};
	double   ms[PerfBuckets] {};
	uint64_t total_waits = 0;
	double   total_ms    = 0;
	for (size_t i = 0; i < PerfBuckets; ++i) {
		const auto count_now = g_perf.waits[i].load(std::memory_order_relaxed);
		const auto ns_now    = g_perf.wait_ns[i].load(std::memory_order_relaxed);
		waits[i]             = count_now - g_perf.last_waits[i];
		ms[i]                = static_cast<double>(ns_now - g_perf.last_wait_ns[i]) / 1e6;
		g_perf.last_waits[i]   = count_now;
		g_perf.last_wait_ns[i] = ns_now;
		total_waits += waits[i];
		total_ms += ms[i];
	}
	constexpr size_t EventCount = static_cast<size_t>(PerfEvent::Count);
	uint64_t         events[EventCount] {};
	for (size_t i = 0; i < EventCount; ++i) {
		const auto now_count = g_perf.events[i].load(std::memory_order_relaxed);
		events[i]            = now_count - g_perf.last_events[i];
		g_perf.last_events[i] = now_count;
	}
	std::printf("NHL27PERF: %.1fs sync_waits=%llu wait_ms=%.1f | color_clear=%llu (%.1f ms) "
	            "fault=%llu (%.1f ms) invalidate=%llu (%.1f ms) other=%llu (%.1f ms) | "
	            "avoided: color_clear_shadow=%llu wait_reg_mem_backing=%llu | no_sync=%d\n",
	            seconds, static_cast<unsigned long long>(total_waits), total_ms,
	            static_cast<unsigned long long>(waits[0]), ms[0],
	            static_cast<unsigned long long>(waits[1]), ms[1],
	            static_cast<unsigned long long>(waits[2]), ms[2],
	            static_cast<unsigned long long>(waits[3]), ms[3],
	            static_cast<unsigned long long>(events[0]),
	            static_cast<unsigned long long>(events[1]), PerfNoSyncReadback() ? 1 : 0);
	std::printf("NHL27PERF: work dispatches=%llu draws=%llu auto_dispatch_barriers=%llu "
	            "guest_barriers=%llu (skipped %llu) acquire_mem=%llu render_passes=%llu experiments=%llu\n",
	            static_cast<unsigned long long>(events[2]),
	            static_cast<unsigned long long>(events[3]),
	            static_cast<unsigned long long>(events[4]),
	            static_cast<unsigned long long>(events[5]),
	            static_cast<unsigned long long>(
	                events[static_cast<size_t>(PerfEvent::BarrierSkipped)]),
	            static_cast<unsigned long long>(events[6]),
	            static_cast<unsigned long long>(events[7]), static_cast<unsigned long long>(Common::Experiments::Mask()));
	{
		constexpr size_t TimerCount = static_cast<size_t>(PerfTimer::Count);
		static uint64_t  last_count[TimerCount] {};
		static uint64_t  last_ns[TimerCount] {};
		uint64_t         count[TimerCount] {};
		double           timer_ms[TimerCount] {};
		for (size_t i = 0; i < TimerCount; ++i) {
			const auto c  = g_perf.timer_count[i].load(std::memory_order_relaxed);
			const auto ns = g_perf.timer_ns[i].load(std::memory_order_relaxed);
			count[i]      = c - last_count[i];
			timer_ms[i]   = static_cast<double>(ns - last_ns[i]) / 1e6;
			last_count[i] = c;
			last_ns[i]    = ns;
		}
		std::printf("NHL27PERF: cmd begins=%llu (%.1f ms) submits=%llu (%.1f ms) "
		            "gpu_waits=%llu (%.1f ms) false_share_reads=%llu pm4_shadow=%llu\n",
		            static_cast<unsigned long long>(count[0]), timer_ms[0],
		            static_cast<unsigned long long>(count[1]), timer_ms[1],
		            static_cast<unsigned long long>(count[2]), timer_ms[2],
		            static_cast<unsigned long long>(events[static_cast<size_t>(PerfEvent::FalseShareRead)]),
		            static_cast<unsigned long long>(events[static_cast<size_t>(PerfEvent::Pm4ShadowPacket)]));
		const auto flips = events[static_cast<size_t>(PerfEvent::Flip)];
		static uint64_t last_created_bytes = 0;
		const uint64_t  created_now        = g_perf.created_bytes.load(std::memory_order_relaxed);
		const uint64_t  created_bytes      = created_now - last_created_bytes;
		last_created_bytes                 = created_now;
		const auto per_frame = [&](PerfTimer timer) {
			return flips != 0 ? timer_ms[static_cast<size_t>(timer)] / static_cast<double>(flips) : 0.0;
		};
		std::printf("NHL27PHASE: ms/frame pm4=%.1f draw_programs=%.1f draw_targets=%.1f "
		            "draw_execute=%.1f (draws %llu) dispatch=%.1f dispatch_program=%.1f "
		            "(dispatches %llu) gpu_waits=%.1f submits=%.1f\n",
		            per_frame(PerfTimer::Pm4), per_frame(PerfTimer::DrawPrograms),
		            per_frame(PerfTimer::DrawTargets), per_frame(PerfTimer::DrawExecute),
		            static_cast<unsigned long long>(count[static_cast<size_t>(PerfTimer::DrawExecute)]),
		            per_frame(PerfTimer::Dispatch), per_frame(PerfTimer::DispatchProgram),
		            static_cast<unsigned long long>(count[static_cast<size_t>(PerfTimer::Dispatch)]),
		            per_frame(PerfTimer::GpuWait), per_frame(PerfTimer::Submit));
		std::printf("NHL27DRAW: ms/frame bind_prepare=%.1f bind_resolve=%.1f vertex=%.1f "
		            "pipeline=%.1f attachments=%.1f commit=%.1f record=%.1f | per frame: "
		            "buffer_creates=%.1f (%.1f MiB) buffer_deletes=%.1f (gc %.1f) buffer_uploads=%.1f "
		            "image_inserts=%.1f image_gc_frees=%.1f image_uploads=%.1f | memory %.0f MiB, gc triggers "
		            "texture %.0f buffer %.0f MiB\n",
		            per_frame(PerfTimer::DrawBindPrepare), per_frame(PerfTimer::DrawBindResolve),
		            per_frame(PerfTimer::DrawVertex), per_frame(PerfTimer::DrawPipeline),
		            per_frame(PerfTimer::DrawAttachments), per_frame(PerfTimer::DrawCommit),
		            per_frame(PerfTimer::DrawRecord),
		            flips != 0 ? static_cast<double>(events[static_cast<size_t>(PerfEvent::BufferCreate)]) / flips : 0.0,
		            flips != 0 ? static_cast<double>(created_bytes) / (1024.0 * 1024.0) / flips : 0.0,
		            flips != 0 ? static_cast<double>(events[static_cast<size_t>(PerfEvent::BufferDelete)]) / flips : 0.0,
		            flips != 0 ? static_cast<double>(events[static_cast<size_t>(PerfEvent::BufferGcDelete)]) / flips : 0.0,
		            flips != 0 ? static_cast<double>(events[static_cast<size_t>(PerfEvent::BufferUpload)]) / flips : 0.0,
		            flips != 0 ? static_cast<double>(events[static_cast<size_t>(PerfEvent::ImageInsert)]) / flips : 0.0,
		            flips != 0 ? static_cast<double>(events[static_cast<size_t>(PerfEvent::ImageGcFree)]) / flips : 0.0,
		            flips != 0 ? static_cast<double>(events[static_cast<size_t>(PerfEvent::ImageUpload)]) / flips : 0.0,
		            static_cast<double>(g_perf.memory_used.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
		            static_cast<double>(g_perf.texture_trigger.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
		            static_cast<double>(g_perf.buffer_trigger.load(std::memory_order_relaxed)) / (1024.0 * 1024.0));
	}
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	{
		// GPU-thread CPU time per presented frame: the frame cost of emulation work without the
		// time spent blocked on the GPU or on guest submissions.
		static uint64_t last_cpu_100ns = 0;
		FILETIME        created {}, exited {}, kernel {}, user {};
		if (GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user) != 0) {
			const auto as_u64 = [](const FILETIME& t) {
				return (static_cast<uint64_t>(t.dwHighDateTime) << 32u) | t.dwLowDateTime;
			};
			const uint64_t cpu   = as_u64(kernel) + as_u64(user);
			const double   cpu_ms = static_cast<double>(cpu - last_cpu_100ns) / 1e4;
			last_cpu_100ns        = cpu;
			const auto flips      = events[static_cast<size_t>(PerfEvent::Flip)];
			std::printf("NHL27PERF: frame flips=%llu wall_ms/frame=%.1f gpu_thread_cpu_ms/frame=%.1f "
			            "(busy %.0f%%)\n",
			            static_cast<unsigned long long>(flips),
			            flips != 0 ? seconds * 1000.0 / static_cast<double>(flips) : 0.0,
			            flips != 0 ? cpu_ms / static_cast<double>(flips) : 0.0,
			            100.0 * cpu_ms / (seconds * 1000.0));
		}
	}
#endif
	{
		static uint64_t last[5] {};
		uint64_t        now[5] {};
		ProtectStats::Read(now[0], now[1], now[2], now[3], now[4]);
		std::printf("NHL27PERF: protect calls=%llu (gpu-thread %llu) MiB=%.1f | tracking faults "
		            "read=%llu write=%llu\n",
		            static_cast<unsigned long long>(now[0] - last[0]),
		            static_cast<unsigned long long>(now[2] - last[2]),
		            static_cast<double>(now[1] - last[1]) / (1024.0 * 1024.0),
		            static_cast<unsigned long long>(now[3] - last[3]),
		            static_cast<unsigned long long>(now[4] - last[4]));
		std::copy(std::begin(now), std::end(now), std::begin(last));
	}
	std::vector<std::pair<uint64_t, FaultPageStat>> pages(g_fault_pages.begin(), g_fault_pages.end());
	std::sort(pages.begin(), pages.end(),
	          [](const auto& a, const auto& b) { return a.second.count > b.second.count; });
	for (size_t i = 0; i < pages.size() && i < 8; ++i) {
		const auto& [page, stat] = pages[i];
		std::printf("NHL27PERF: fault page=0x%llx count=%llu bytes=%llu exact=%llu ms=%.1f "
		            "thread=%s tid=%llu pm4_op=0x%x writer=%s hash=%016llx via=%s\n",
		            static_cast<unsigned long long>(page),
		            static_cast<unsigned long long>(stat.count),
		            static_cast<unsigned long long>(stat.bytes),
		            static_cast<unsigned long long>(stat.exact), stat.ms,
		            stat.gpu_thread ? "gpu-cp" : "guest-cpu",
		            static_cast<unsigned long long>(stat.tid), stat.pm4_op, stat.writer,
		            static_cast<unsigned long long>(stat.writer_hash), stat.via);
	}
	if (!pages.empty()) {
		uint64_t gpu_count = 0, cpu_count = 0, unique_pages = pages.size();
		double   gpu_ms = 0, cpu_ms = 0;
		for (const auto& [page, stat]: pages) {
			(stat.gpu_thread ? gpu_count : cpu_count) += stat.count;
			(stat.gpu_thread ? gpu_ms : cpu_ms) += stat.ms;
		}
		std::printf("NHL27PERF: fault totals pages=%llu gpu-cp=%llu (%.1f ms) guest-cpu=%llu (%.1f ms)\n",
		            static_cast<unsigned long long>(unique_pages),
		            static_cast<unsigned long long>(gpu_count), gpu_ms,
		            static_cast<unsigned long long>(cpu_count), cpu_ms);
	}
	g_fault_pages.clear();
	RdSplitPrint(events[static_cast<size_t>(PerfEvent::Flip)], m_scheduler.CurrentTick());
	std::fflush(stdout);
}

void BufferCache::LogGpuWrite(uint64_t vaddr, uint64_t size) {
	FrameBreakdown::SpecNoteGpuWrite(vaddr, size);
	constexpr size_t MaxRecords = 512;
	const WriterRecord record {vaddr, vaddr + size, m_writer_hash, m_writer_kind};
	if (m_writer_log.size() < MaxRecords) {
		m_writer_log.push_back(record);
	} else {
		m_writer_log[m_writer_head] = record;
		m_writer_head               = (m_writer_head + 1) % MaxRecords;
	}
}

namespace {
constexpr uint32_t GpuFillChunkShift = 16;

// Sets (or tests) the m_gpu_fill_filter bits of the 64 KiB chunks [begin, end) touches.
void MarkGpuFillChunks(std::array<uint64_t, 4>& filter, uint64_t begin, uint64_t end) {
	const uint64_t first = begin >> GpuFillChunkShift;
	const uint64_t last  = (end - 1) >> GpuFillChunkShift;
	if (last - first >= 255u) {
		filter.fill(~uint64_t {0});
		return;
	}
	for (uint64_t chunk = first; chunk <= last; chunk++) {
		filter[(chunk >> 6u) & 3u] |= uint64_t {1} << (chunk & 63u);
	}
}

// Whether any m_gpu_fill_filter bit of the 64 KiB chunks [begin, end) touches is set.
bool TestGpuFillChunks(const std::array<uint64_t, 4>& filter, uint64_t begin, uint64_t end) {
	const uint64_t first = begin >> GpuFillChunkShift;
	const uint64_t last  = (end - 1) >> GpuFillChunkShift;
	if (last - first >= 255u) {
		return (filter[0] | filter[1] | filter[2] | filter[3]) != 0;
	}
	for (uint64_t chunk = first; chunk <= last;) {
		const uint64_t bit   = chunk & 63u;
		const uint64_t count = std::min<uint64_t>(64u - bit, last - chunk + 1u);
		const uint64_t mask  = (count == 64u ? ~uint64_t {0} : (uint64_t {1} << count) - 1u) << bit;
		if ((filter[(chunk >> 6u) & 3u] & mask) != 0) {
			return true;
		}
		chunk += count;
	}
	return false;
}
} // namespace

void BufferCache::DropGpuFills(uint64_t vaddr, uint64_t size) {
	if (m_gpu_fill_count.load(std::memory_order_acquire) == 0) {
		return;
	}
	std::scoped_lock lock(m_gpu_fills_mutex);
	const auto end = vaddr + size;
	// Written buffers (bound by many draws, often megabytes) test the filter a word at a time.
	if (size != 0 && !TestGpuFillChunks(m_gpu_fill_filter, vaddr, end)) {
		return;
	}
	const auto before = m_gpu_fills.size();
	std::erase_if(m_gpu_fills, [&](const GpuFill& fill) { return fill.begin < end && vaddr < fill.end; });
	if (m_gpu_fills.size() != before) {
		m_gpu_fill_filter = {};
		for (const auto& fill: m_gpu_fills) {
			MarkGpuFillChunks(m_gpu_fill_filter, fill.begin, fill.end);
		}
	}
	m_gpu_fill_count.store(m_gpu_fills.size(), std::memory_order_release);
}

void BufferCache::RecordGpuFill(uint64_t vaddr, uint64_t size, uint32_t value) {
	if (!PerfNoSyncReadback() || (vaddr & 3u) != 0 || size == 0 || (size & 3u) != 0 ||
	    size > UINT64_MAX - vaddr) {
		return;
	}
	const auto       end = vaddr + size;
	std::scoped_lock lock(m_gpu_fills_mutex);
	std::erase_if(m_gpu_fills, [&](const GpuFill& fill) { return fill.begin < end && vaddr < fill.end; });
	constexpr size_t MaxFills = 64;
	if (m_gpu_fills.size() >= MaxFills) {
		m_gpu_fills.erase(m_gpu_fills.begin());
	}
	m_gpu_fills.push_back({vaddr, vaddr + size, value});
	MarkGpuFillChunks(m_gpu_fill_filter, vaddr, vaddr + size);
	m_gpu_fill_count.store(m_gpu_fills.size(), std::memory_order_release);
}

void BufferCache::RecordGpuFillPattern(uint64_t vaddr, uint64_t size, uint32_t stride,
                                       std::span<const uint32_t> words) {
	if (!PerfNoSyncReadback() || words.empty() || words.size() > 4 || (vaddr & 3u) != 0 ||
	    stride < words.size() * 4u || size == 0 || size % stride != 0 || size > UINT64_MAX - vaddr) {
		return;
	}
	DropGpuFills(vaddr, size);
	constexpr size_t MaxFills = 64;
	if (m_gpu_fills.size() >= MaxFills) {
		m_gpu_fills.erase(m_gpu_fills.begin());
	}
	GpuFill fill {vaddr, vaddr + size, words[0]};
	fill.words  = static_cast<uint32_t>(words.size());
	fill.stride = stride;
	std::copy(words.begin(), words.end(), fill.pattern.begin());
	std::array<uint8_t, 16> bytes {};
	std::memcpy(bytes.data(), fill.pattern.data(), fill.words * 4u);
	fill.non_uniform = std::any_of(bytes.begin(), bytes.begin() + fill.words * 4u,
	                               [&](uint8_t byte) { return byte != bytes[0]; });
	if (!fill.non_uniform) {
		return; // Only non-uniform patterns are consumed; others keep the readback.
	}
	m_gpu_fills.push_back(fill);
	if (FrameBreakdown::Enabled()) {
		static std::atomic<uint64_t> recorded {0};
		static std::atomic<int64_t>  last_print {0};
		const auto n = recorded.fetch_add(1, std::memory_order_relaxed) + 1;
		const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
		                        std::chrono::steady_clock::now().time_since_epoch()).count();
		int64_t last = last_print.load(std::memory_order_relaxed);
		if (now - last >= 5000 && last_print.compare_exchange_strong(last, now)) {
			std::printf("NHL27PATTERN: fills recorded=%llu last=0x%llx size=0x%llx words=%u %08x %08x %08x %08x\n",
			            static_cast<unsigned long long>(n), static_cast<unsigned long long>(vaddr),
			            static_cast<unsigned long long>(size), fill.words, fill.pattern[0], fill.pattern[1],
			            fill.pattern[2], fill.pattern[3]);
			std::fflush(stdout);
		}
	}
}

bool BufferCache::GpuFillCoversNonUniform(uint64_t vaddr, uint64_t size) const {
	if (size == 0 || size > UINT64_MAX - vaddr) {
		return false;
	}
	for (const auto& fill: m_gpu_fills) {
		if (fill.stride == 0 || !fill.non_uniform || vaddr < fill.begin || vaddr + size > fill.end)
			continue;
		// Any window of stride + element bytes holds one whole written element.
		if (size >= uint64_t {fill.stride} + uint64_t {fill.words} * 4u) return true;
	}
	return false;
}

bool BufferCache::TryGetGpuFill(uint64_t vaddr, uint64_t size, uint32_t& value) const {
	if (size == 0 || size > UINT64_MAX - vaddr) {
		return false;
	}
	if (m_gpu_fill_count.load(std::memory_order_acquire) == 0) {
		return false;
	}
	std::scoped_lock lock(m_gpu_fills_mutex);
	for (const auto& fill: m_gpu_fills) {
		if (fill.stride != 0) continue;
		if (vaddr >= fill.begin && vaddr + size <= fill.end && ((vaddr - fill.begin) & 3u) == 0) {
			value = fill.value;
			return true;
		}
	}
	return false;
}

void BufferCache::DiscardGpuModified(uint64_t vaddr, uint64_t size) {
	// Without whole pages the tracker could drop ownership of unrelated bytes. Leave the range
	// dirty instead; the caller's invalidation then performs the ordinary download.
	if (size == 0 || (vaddr & (TRACKER_PAGE_SIZE - 1)) != 0 || (size & (TRACKER_PAGE_SIZE - 1)) != 0 ||
	    !GuestRange {vaddr, size}.Valid()) {
		return;
	}
	DropGpuFills(vaddr, size);
	{
		std::unique_lock ranges_lock(m_gpu_ranges_mutex);
		m_gpu_modified_ranges.Subtract(vaddr, size);
		PublishGpuRangesVersion();
	}
	m_memory_tracker.UnmarkRegionAsGpuModified(vaddr, size);
}

void BufferCache::DiscardMemory(uint64_t vaddr, uint64_t size, bool poison) {
	if (!m_pending_guest_reads.empty()) {
		FinishPendingGuestReads(vaddr, size);
	}
	if (poison) {
		std::vector<std::pair<uint64_t, uint64_t>> bytes;
		m_gpu_modified_ranges.ForEachInRange(vaddr, size,
		                                     [&](uint64_t begin, uint64_t end) { bytes.emplace_back(begin, end); });
		for (const auto& [begin, end]: bytes) {
			const std::vector<uint8_t> fill(end - begin, 0xCD);
			Libs::LibKernel::Memory::WriteBacking(begin, fill.data(), fill.size());
		}
	}
	DiscardGpuModified(vaddr, size);
	ForgetColorMetadataChecks(vaddr, size);
}

void BufferCache::ForgetGpuWrite(uint64_t vaddr, uint64_t size) {
	if (size == 0 || !GuestRange {vaddr, size}.Valid()) {
		return;
	}
	DropGpuFills(vaddr, size);
	{
		std::unique_lock ranges_lock(m_gpu_ranges_mutex);
		m_gpu_modified_ranges.Subtract(vaddr, size);
		PublishGpuRangesVersion();
	}
	const auto first = vaddr & ~(TRACKER_PAGE_SIZE - 1);
	const auto last  = (vaddr + size + TRACKER_PAGE_SIZE - 1) & ~(TRACKER_PAGE_SIZE - 1);
	for (auto page = first; page < last; page += TRACKER_PAGE_SIZE) {
		if (!m_gpu_modified_ranges.Intersects(page, TRACKER_PAGE_SIZE)) {
			m_memory_tracker.UnmarkRegionAsGpuModified(page, TRACKER_PAGE_SIZE);
		}
	}
}

void BufferCache::WriteDataBuffer(Buffer& buffer, uint64_t address, const void* source,
                                  uint64_t size) {
	if (m_split_count != 0) {
		CompleteSplitReadsBeforeWrite(address, size);
	}
	auto* bytes = static_cast<const uint8_t*>(source);
	// A readback on the second queue waits for the buffer's last writer only: without this, one
	// that followed a label write (TryWriteLabel) copied the buffer before the label's copy ran
	// and published the old value over the label in guest memory (match-start hangs on a
	// counter one short).
	buffer.last_write_tick = m_scheduler.CurrentTick();
	while (size != 0) {
		const auto chunk  = std::min(size, m_staging_buffer.Size());
		// Copy waits for ring reuse and flushes the fresh host data before submission.
		const auto offset = m_staging_buffer.Copy(bytes, chunk, 4);
		const auto destination_offset = buffer.Offset(address);
		EXIT_IF(destination_offset > buffer.Size() || chunk > buffer.Size() - destination_offset);
		m_scheduler.EndRendering();
		const auto command = m_scheduler.Current().Handle();
		vk::BufferMemoryBarrier2 before {};
		before.srcStageMask  = vk::PipelineStageFlagBits2::eAllCommands;
		before.srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
		before.dstStageMask  = vk::PipelineStageFlagBits2::eTransfer;
		before.dstAccessMask = vk::AccessFlagBits2::eTransferWrite;
		before.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		before.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		before.buffer        = buffer.Handle();
		before.offset        = destination_offset;
		before.size          = chunk;
		vk::DependencyInfo dependency {};
		dependency.dependencyFlags          = vk::DependencyFlagBits::eByRegion;
		dependency.bufferMemoryBarrierCount = 1;
		dependency.pBufferMemoryBarriers    = &before;
		command.pipelineBarrier2(dependency);
		const vk::BufferCopy copy {offset, destination_offset, chunk};
		{
			const HostTiming timing(command, "h-write", &buffer == m_bda_pagetable_buffer.get() ? 1 : 0, chunk);
			command.copyBuffer(m_staging_buffer.Handle(), buffer.Handle(), 1, &copy);
		}
		auto after          = before;
		after.srcStageMask  = vk::PipelineStageFlagBits2::eTransfer;
		after.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
		after.dstStageMask  = vk::PipelineStageFlagBits2::eAllCommands;
		after.dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
		dependency.pBufferMemoryBarriers = &after;
		command.pipelineBarrier2(dependency);
		bytes += chunk;
		address += chunk;
		size -= chunk;
	}
}

void BufferCache::Register(BufferId id) {
	ChangeRegister<true>(id);
}

void BufferCache::Unregister(BufferId id) {
	ChangeRegister<false>(id);
}

// Rare: the first buffer above the covered guest addresses. The table doubles until it holds `end` bytes; work
// recorded earlier keeps the old table.
void BufferCache::GrowBdaTable(uint64_t end) {
	EXIT_IF(end > BDA_PAGETABLE_SIZE);
	const uint64_t old_size = m_bda_pagetable_buffer->Size();
	uint64_t       size     = old_size;
	while (size < end) {
		size = std::min<uint64_t>(size * 2, BDA_PAGETABLE_SIZE);
	}
	auto grown = std::make_unique<Buffer>(m_graphics, m_scheduler, MemoryUsage::DeviceLocal, 0, AllFlags, size);
	SetVulkanObjectNameF(m_graphics.device, grown->Handle(), "BDA Page Table Buffer");
	grown->Fill(0, size, 0);
	const auto any = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
	grown->CopyFrom(m_scheduler.Current(), *m_bda_pagetable_buffer, 0, 0, old_size, any, any, any, any);
	m_scheduler.DeferHostOperation([old = std::move(m_bda_pagetable_buffer)]() mutable { old.reset(); });
	m_bda_pagetable_buffer = std::move(grown);
	std::printf("NHL27BDATABLE: %llu -> %llu MB\n", static_cast<unsigned long long>(old_size >> 20u),
	            static_cast<unsigned long long>(size >> 20u));
	std::fflush(stdout);
}

template <bool insert>
void BufferCache::ChangeRegister(BufferId id) {
	++m_registration_generation;
	FrameBreakdown::VAdd(FrameBreakdown::g_counters.buffer_registrations);
	auto& buffer = m_slot_buffers[id];
	PageTable::PageRange pages {};
	EXIT_IF(!(GuestRange {buffer.CpuAddress(), buffer.Size()}.Valid()) ||
	        !PageTable::TryGetPageRange(buffer.CpuAddress(), buffer.Size(), pages));
	for (size_t page = pages.first; page < pages.last_exclusive; ++page) {
		if constexpr (insert) {
			m_page_table[page] = id;
		} else {
			m_page_table[page] = {};
		}
	}
	const auto size_pages = pages.last_exclusive - pages.first;
	const auto table_offset = PageIndex(buffer.CpuAddress()) * sizeof(vk::DeviceAddress);
	if constexpr (insert) {
		const auto [it, inserted] = m_buffers.emplace(buffer.CpuAddress(), id);
		(void)it;
		EXIT_IF(!inserted);
		m_memory_tracker.QueueCpuDirtyRange(buffer.CpuAddress(), buffer.Size());
		m_buffer_set_epoch++;
		m_total_used_memory += buffer.Size();
		buffer.lru_id   = m_lru_cache.Insert(id, m_gc_tick);
		buffer.lru_tick = m_gc_tick;
		std::vector<vk::DeviceAddress> addresses;
		addresses.reserve(size_pages);
		for (uint64_t i = 0; i < size_pages; ++i) {
			addresses.push_back(buffer.BufferDeviceAddress() + (i << CACHING_PAGEBITS));
		}
		const auto table_bytes = addresses.size() * sizeof(vk::DeviceAddress);
		if (table_offset + table_bytes > m_bda_pagetable_buffer->Size()) {
			GrowBdaTable(table_offset + table_bytes);
		}
		WriteDataBuffer(*m_bda_pagetable_buffer, table_offset, addresses.data(), table_bytes);
	} else {
		const auto found = m_buffers.find(buffer.CpuAddress());
		EXIT_IF(found == m_buffers.end() || found->second != id);
		m_buffers.erase(found);
		m_buffer_set_epoch++;
		EXIT_IF(buffer.Size() > m_total_used_memory);
		m_total_used_memory -= buffer.Size();
		m_lru_cache.Free(buffer.lru_id);
		m_bda_pagetable_buffer->Fill(table_offset,
		                             size_pages * sizeof(vk::DeviceAddress), 0);
		buffer.is_deleted = true;
	}
}

void BufferCache::TouchBuffer(const Buffer& buffer) {
	// The LRU item lives in another allocation; skip it when this tick already touched it.
	if (!buffer.is_deleted && buffer.lru_tick != m_gc_tick) {
		buffer.lru_tick = m_gc_tick;
		m_lru_cache.Touch(buffer.lru_id, m_gc_tick);
	}
}

void BufferCache::DeleteBuffer(BufferId id) {
	if (IsBufferInvalid(id)) {
		return;
	}
	if (m_split_count != 0) {
		CompleteSplitReadsOf(id);
	}
	PerfCount(PerfEvent::BufferDelete);
	BigBufferLog("delete", m_slot_buffers[id].CpuAddress(), m_slot_buffers[id].Size(), nullptr);
	NoteBufferDeleted(m_slot_buffers[id].Size());
	Unregister(id);
	if (m_scheduler.Active()) {
		m_scheduler.DeferHostOperation([this, id] { m_slot_buffers.erase(id); });
	} else {
		m_slot_buffers.erase(id);
	}
}

// The command buffer (tick) that last wrote each byte range on the GPU, finer than a buffer's
// last_write_tick. Two direct-mapped tables keep the highest write tick seen per 4 KiB page (writes
// up to 256 KiB) and per 1 MiB block (writes up to 64 MiB); larger writes raise one global tick
// that every lookup includes. Collisions only make a lookup later, never earlier. Used by the
// DirectGpuReads experiment; NHL27RBTICK (KYTY_PERF_STATS) reports what downloads wait for.
namespace {
namespace RangeTicks {
constexpr uint64_t PageShift  = 12;
constexpr uint64_t BlockShift = 20;
constexpr uint64_t PageSlots  = uint64_t {1} << 20u;
constexpr uint64_t BlockSlots = uint64_t {1} << 16u;
constexpr uint64_t SmallLimit = uint64_t {256} * 1024;
constexpr uint64_t BlockLimit = uint64_t {64} * 1024 * 1024;

std::atomic<uint64_t> g_huge_tick {0};

std::atomic<uint64_t>* Table(bool pages) {
	static const auto page_table  = std::make_unique<std::atomic<uint64_t>[]>(PageSlots);
	static const auto block_table = std::make_unique<std::atomic<uint64_t>[]>(BlockSlots);
	return pages ? page_table.get() : block_table.get();
}

void RaiseTo(std::atomic<uint64_t>& slot, uint64_t tick) {
	uint64_t old = slot.load(std::memory_order_relaxed);
	while (old < tick && !slot.compare_exchange_weak(old, tick, std::memory_order_relaxed)) {
	}
}

void Note(uint64_t vaddr, uint64_t size, uint64_t tick) {
	if (size == 0 || size > UINT64_MAX - vaddr) {
		return;
	}
	const uint64_t last = vaddr + size - 1;
	if (size <= SmallLimit) {
		auto* table = Table(true);
		for (uint64_t page = vaddr >> PageShift; page <= last >> PageShift; ++page) {
			RaiseTo(table[page & (PageSlots - 1)], tick);
		}
	} else if (size <= BlockLimit) {
		auto* table = Table(false);
		for (uint64_t block = vaddr >> BlockShift; block <= last >> BlockShift; ++block) {
			RaiseTo(table[block & (BlockSlots - 1)], tick);
		}
	} else {
		RaiseTo(g_huge_tick, tick);
	}
}

uint64_t Lookup(uint64_t vaddr, uint64_t size) {
	if (size == 0 || size > UINT64_MAX - vaddr) {
		return 0;
	}
	const uint64_t last  = vaddr + size - 1;
	uint64_t       tick  = g_huge_tick.load(std::memory_order_relaxed);
	auto*          pages = Table(true);
	for (uint64_t page = vaddr >> PageShift; page <= last >> PageShift; ++page) {
		tick = std::max(tick, pages[page & (PageSlots - 1)].load(std::memory_order_relaxed));
	}
	auto* blocks = Table(false);
	for (uint64_t block = vaddr >> BlockShift; block <= last >> BlockShift; ++block) {
		tick = std::max(tick, blocks[block & (BlockSlots - 1)].load(std::memory_order_relaxed));
	}
	return tick;
}

// [0] = second (readback) queue path, [1] = current command buffer path (flush + wait for all).
struct PathStats {
	std::atomic<uint64_t> n {0}, ns {0}, older_n {0}, older_ns {0}, done_n {0}, done_ns {0}, untracked_n {0};
};
PathStats g_paths[2];

// Experiment DirectGpuReads: copies [src, src + size) out of mapped video memory into dst. That memory
// is write-combined and uncached for the CPU, so ordinary loads cost one bus round trip per 8-16
// bytes; streaming loads (MOVNTDQA) fetch whole 64-byte lines. The lines covering the range are read
// in full: game buffers are page-aligned and page-sized, so they stay inside the allocation.
#if defined(_M_X64) || defined(__x86_64__)
#if defined(__clang__) || defined(__GNUC__)
__attribute__((target("sse4.1")))
#endif
void CopyFromVideoMemory(uint8_t* dst, const uint8_t* src, uint64_t size) {
	thread_local std::vector<__m128i> lines;
	const auto begin = reinterpret_cast<uintptr_t>(src) & ~uintptr_t {63};
	const auto end   = (reinterpret_cast<uintptr_t>(src) + size + 63) & ~uintptr_t {63};
	lines.resize((end - begin) / sizeof(__m128i));
	auto* from = reinterpret_cast<__m128i*>(begin);
	for (size_t i = 0; i < lines.size(); i += 4) {
		const __m128i a = _mm_stream_load_si128(from + i);
		const __m128i b = _mm_stream_load_si128(from + i + 1);
		const __m128i c = _mm_stream_load_si128(from + i + 2);
		const __m128i d = _mm_stream_load_si128(from + i + 3);
		lines[i]     = a;
		lines[i + 1] = b;
		lines[i + 2] = c;
		lines[i + 3] = d;
	}
	std::memcpy(dst, reinterpret_cast<const uint8_t*>(lines.data()) + (reinterpret_cast<uintptr_t>(src) - begin),
	            size);
}
#else
void CopyFromVideoMemory(uint8_t* dst, const uint8_t* src, uint64_t size) {
	std::memcpy(dst, src, size);
}
#endif

// Experiment DirectGpuReads: downloads served from the mapped game buffer, and why others were not.
std::atomic<uint64_t> g_direct_n {0}, g_direct_ns {0}, g_direct_bytes {0}, g_direct_busy {0},
    g_direct_big {0}, g_direct_untracked {0}, g_direct_unmapped {0};

void Record(bool second_queue, uint64_t ns, bool untracked, bool older, bool done) {
	auto& path = g_paths[second_queue ? 0 : 1];
	path.n.fetch_add(1, std::memory_order_relaxed);
	path.ns.fetch_add(ns, std::memory_order_relaxed);
	if (untracked) {
		path.untracked_n.fetch_add(1, std::memory_order_relaxed);
	} else {
		if (older) {
			path.older_n.fetch_add(1, std::memory_order_relaxed);
			path.older_ns.fetch_add(ns, std::memory_order_relaxed);
		}
		if (done) {
			path.done_n.fetch_add(1, std::memory_order_relaxed);
			path.done_ns.fetch_add(ns, std::memory_order_relaxed);
		}
	}
	static std::mutex print_mutex;
	static auto       last = std::chrono::steady_clock::now();
	std::scoped_lock  lock {print_mutex};
	const auto        now = std::chrono::steady_clock::now();
	if (now - last < std::chrono::seconds(5)) {
		return;
	}
	const double window = std::chrono::duration<double>(now - last).count();
	last                = now;
	auto take = [](std::atomic<uint64_t>& v) { return v.exchange(0, std::memory_order_relaxed); };
	std::printf("NHL27RBTICK: window=%.1fs", window);
	for (int i = 0; i < 2; i++) {
		auto&          p      = g_paths[i];
		const uint64_t n      = take(p.n);
		const double   ms     = static_cast<double>(take(p.ns)) / 1e6;
		const uint64_t on     = take(p.older_n);
		const double   oms    = static_cast<double>(take(p.older_ns)) / 1e6;
		const uint64_t dn     = take(p.done_n);
		const double   dms    = static_cast<double>(take(p.done_ns)) / 1e6;
		const uint64_t un     = take(p.untracked_n);
		std::printf(" | %s n=%llu ms=%.1f older=%llu(%.1fms) done=%llu(%.1fms) untracked=%llu",
		            i == 0 ? "queue2" : "current", static_cast<unsigned long long>(n), ms,
		            static_cast<unsigned long long>(on), oms, static_cast<unsigned long long>(dn), dms,
		            static_cast<unsigned long long>(un));
	}
	std::printf(" || direct n=%llu ms=%.1f KiB=%.1f | not: busy=%llu big=%llu untracked=%llu unmapped=%llu\n",
	            static_cast<unsigned long long>(take(g_direct_n)),
	            static_cast<double>(take(g_direct_ns)) / 1e6, static_cast<double>(take(g_direct_bytes)) / 1024.0,
	            static_cast<unsigned long long>(take(g_direct_busy)),
	            static_cast<unsigned long long>(take(g_direct_big)),
	            static_cast<unsigned long long>(take(g_direct_untracked)),
	            static_cast<unsigned long long>(take(g_direct_unmapped)));
	std::fflush(stdout);
}
} // namespace RangeTicks
// KYTY_DBG_CP_READS=1: what the synchronous downloads wait for, printed as NHL27RBWAIT every 2 s.
// lag = submissions between the last write of the buffer and the command buffer being recorded
// (0: the write is in it, so it must be submitted first); done = the write had finished on the
// GPU when the download began; from = who read (gpu = the execution thread itself, cp = the
// command processor, guest = a guest thread, ? = another path); exact = the bytes read were
// GPU-written themselves (else they only share a page with such bytes); via = the ReadMemory
// caller (fault, clear = fast-clear metadata, other = an explicit read such as a strict resource
// table read).
thread_local uint32_t g_readback_origin = 3;
thread_local uint32_t g_readback_exact  = 2;
thread_local uint32_t g_readback_caller = 3;
thread_local uint64_t g_readback_shader = 0;
struct ReadbackWaitNote {
	bool                                  active = false;
	bool                                  queue  = false;
	uint32_t                              key    = 0;
	uint64_t                              shader = 0;
	std::chrono::steady_clock::time_point start;

	void Begin(CommandScheduler& scheduler, uint64_t write_tick) {
		const auto current = scheduler.CurrentTick();
		const auto lag  = static_cast<uint32_t>(std::min<uint64_t>(current - std::min(write_tick, current), 3));
		const bool done = scheduler.GetMasterSemaphore().KnownGpuTick() >= write_tick;
		active          = true;
		key = g_readback_caller * 10000 + g_readback_origin * 1000 + g_readback_exact * 100 + lag * 10 + (done ? 1 : 0);
		// Strict resource reads of GPU-written bytes (caller other, exact): by shader.
		shader = g_readback_caller == 0 && g_readback_exact == 1 ? g_readback_shader : 0;
		start             = std::chrono::steady_clock::now();
		g_readback_origin = 3;
		g_readback_exact  = 2;
		g_readback_caller = 3;
	}
	~ReadbackWaitNote() {
		if (!active) {
			return;
		}
		struct Stat {
			uint64_t count = 0;
			uint64_t ns    = 0;
		};
		static std::map<uint32_t, Stat>                   stats;
		static std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
		const auto                                        now = std::chrono::steady_clock::now();
		auto& stat = stats[key + (queue ? 100000u : 0u)];
		stat.count++;
		const auto ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - start).count());
		stat.ns += ns;
		static std::map<uint64_t, Stat> shaders;
		if (shader != 0) {
			shaders[shader].count++;
			shaders[shader].ns += ns;
		}
		if (now - last < std::chrono::seconds(2)) {
			return;
		}
		last = now;
		for (const auto& [k, s]: stats) {
			static const char* const origins[] = {"gpu", "cp", "guest", "?"};
			// Writes: own = the stored bytes are GPU-written, many = next to more than 256 GPU-written
			// bytes of the page, lazy-off = next to a few (LazySharedWrites off).
			static const char* const exacts[]  = {"no", "yes", "?", "own", "many", "lazy-off"};
			static const char* const callers[] = {"other", "clear", "fault", "?"};
			std::printf("NHL27RBWAIT: %s via=%s from=%s exact=%s lag=%u done=%u count=%llu ms=%.1f\n",
			            k >= 100000 ? "queue " : "inline", callers[(k / 10000) % 10], origins[(k / 1000) % 10],
			            exacts[(k / 100) % 10], (k / 10) % 10, k % 10, static_cast<unsigned long long>(s.count),
			            static_cast<double>(s.ns) / 1e6);
		}
		std::vector<std::pair<uint64_t, Stat>> by_time(shaders.begin(), shaders.end());
		std::sort(by_time.begin(), by_time.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
		for (size_t i = 0; i < by_time.size() && i < 6; i++) {
			std::printf("NHL27RBWAIT: strict GPU-written reads of shader %016llx count=%llu ms=%.1f\n",
			            static_cast<unsigned long long>(by_time[i].first),
			            static_cast<unsigned long long>(by_time[i].second.count),
			            static_cast<double>(by_time[i].second.ns) / 1e6);
		}
		std::fflush(stdout);
		stats.clear();
		shaders.clear();
	}
};
} // namespace

// A merge is refused as a whole when any byte of its range has no backing, where a plain publish
// skips such gaps (TryWriteBacking). The merge does the same here in 4 KiB steps; it used to exit
// the emulator. Every async download merges (lazy writes on or off), so this applies to both.
static void MergeBackedPages(uint64_t address, const uint8_t* gpu, const uint8_t* expected, uint64_t bytes) {
	constexpr uint64_t Page    = 0x1000;
	const auto         end     = address + bytes;
	uint64_t           skipped = 0;
	for (auto at = address; at < end;) {
		const auto part = std::min(end, (at + Page) & ~(Page - 1)) - at;
		if (!Libs::LibKernel::Memory::TryMergeBacking(at, gpu + (at - address), expected + (at - address), part)) {
			skipped += part;
		}
		at += part;
	}
	static std::atomic<uint32_t> reported {0};
	if (reported.fetch_add(1, std::memory_order_relaxed) < 16) {
		std::printf("NHL27MERGESKIP: download 0x%016llx+0x%llx: %llu bytes without backing left out\n",
		            static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes),
		            static_cast<unsigned long long>(skipped));
		std::fflush(stdout);
	}
}

// NHL27ASYNCKEEP is diagnostics: it reads the published range once more and compares it with the
// snapshot. At most 64 lines are printed, so the work stops there too. It also stays off for big
// copies: for the cleaner's copy-back of a 196 MB buffer it was a second 196 MB read and compare
// inside the publish, while the draw thread waited for that publish.
static std::atomic<uint32_t> g_async_keep_reported {0};

[[gnu::noinline]] static bool AsyncKeepCheckWanted(uint64_t size) {
	return size <= (uint64_t {4} << 20u) && g_async_keep_reported.load(std::memory_order_relaxed) < 64;
}

// One read of finished data (AsyncReadback). The first of the guest thread and the execution thread that needs the
// bytes waits for the copy and publishes it. Its staging buffer goes with it back to m_split_free.
struct BufferCache::SplitRead {
	std::mutex                   mutex;
	bool                         done      = false;
	uint64_t                     wait_tick = 0;
	uint64_t                     capacity  = 0;
	BufferId                     buffer_id = NULL_BUFFER_ID;
	vk::CommandBuffer            command   = nullptr;
	vk::Fence                    fence     = nullptr;
	std::unique_ptr<Buffer>      staging;
	Common::UniqueFunction<void> publish;
};
static std::atomic<uint64_t> g_split_reads {0};
static std::atomic<uint64_t> g_split_gpu_wait_ns {0};

std::shared_ptr<BufferCache::SplitRead> BufferCache::TakeSplitRead(uint64_t bytes) {
	constexpr uint64_t MinBytes = 64 * 1024;
	constexpr uint64_t MaxBytes = 1024 * 1024;
	if (bytes > MaxBytes || m_graphics.readback_queues[1] == nullptr) {
		return nullptr;
	}
	std::shared_ptr<SplitRead> split;
	// Not one that its guest thread still holds: that thread may yet look at it.
	const auto unused = std::ranges::find_if(m_split_free, [](const auto& free) { return free.use_count() == 1; });
	if (unused != m_split_free.end()) {
		std::atomic_thread_fence(std::memory_order_acquire);
		split = std::move(*unused);
		m_split_free.erase(unused);
	} else {
		if (m_split_pool == nullptr) {
			vk::CommandPoolCreateInfo pool_info {};
			pool_info.flags            = vk::CommandPoolCreateFlagBits::eResetCommandBuffer;
			pool_info.queueFamilyIndex = m_graphics.readback_families[1];
			if (m_graphics.device.createCommandPool(&pool_info, nullptr, &m_split_pool) != vk::Result::eSuccess) {
				m_split_pool = nullptr;
				return nullptr;
			}
		}
		split = std::make_shared<SplitRead>();
		vk::CommandBufferAllocateInfo alloc {};
		alloc.commandPool        = m_split_pool;
		alloc.level              = vk::CommandBufferLevel::ePrimary;
		alloc.commandBufferCount = 1;
		vk::FenceCreateInfo fence_info {};
		if (m_graphics.device.allocateCommandBuffers(&alloc, &split->command) != vk::Result::eSuccess ||
		    m_graphics.device.createFence(&fence_info, nullptr, &split->fence) != vk::Result::eSuccess) {
			return nullptr;
		}
	}
	if (split->capacity < bytes) {
		split->capacity = std::max(MinBytes, std::bit_ceil(bytes));
		split->staging  = std::make_unique<Buffer>(m_graphics, m_scheduler, MemoryUsage::Download, 0,
		                                           vk::BufferUsageFlagBits::eTransferDst, split->capacity);
	}
	split->done = false;
	return split;
}

bool BufferCache::SubmitSplitRead(SplitRead& split, const Buffer& source, std::span<const vk::BufferCopy> copies,
                                  uint64_t wait_tick) {
	vk::CommandBufferBeginInfo begin {};
	begin.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
	if (split.command.begin(&begin) != vk::Result::eSuccess) {
		return false;
	}
	split.command.copyBuffer(source.Handle(), split.staging->Handle(), static_cast<uint32_t>(copies.size()), copies.data());
	vk::MemoryBarrier host {};
	host.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
	host.dstAccessMask = vk::AccessFlagBits::eHostRead;
	split.command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost, {}, 1, &host, 0,
	                              nullptr, 0, nullptr);
	if (split.command.end() != vk::Result::eSuccess) {
		return false;
	}
	// The writer has finished (the caller checked); the wait gives the copy its memory dependency.
	const auto                      semaphore = m_scheduler.GetMasterSemaphore().Handle();
	const vk::PipelineStageFlags    stage     = vk::PipelineStageFlagBits::eTransfer;
	vk::TimelineSemaphoreSubmitInfo timeline {};
	timeline.waitSemaphoreValueCount = 1;
	timeline.pWaitSemaphoreValues    = &wait_tick;
	vk::SubmitInfo submit {};
	submit.pNext              = &timeline;
	submit.waitSemaphoreCount = 1;
	submit.pWaitSemaphores    = &semaphore;
	submit.pWaitDstStageMask  = &stage;
	submit.commandBufferCount = 1;
	submit.pCommandBuffers    = &split.command;
	const auto                           asked = Common::HopTrace::NowNs();
	Common::LockGuard                    lock(m_graphics.queue_mutex);
	const Common::HopTrace::QueueOpScope queue_op(Common::HopTrace::QueueOp::Readback, asked);
	return m_graphics.readback_queues[1].submit(1, &submit, split.fence) == vk::Result::eSuccess;
}

void BufferCache::CompleteSplitRead(SplitRead& split) {
	const std::scoped_lock lock(split.mutex);
	if (split.done) {
		return;
	}
	EXIT_NOT_IMPLEMENTED(ReadbackFenceWait(m_graphics, split.fence) != vk::Result::eSuccess);
	// Older asynchronous downloads of these bytes publish first, as on the synchronous path.
	m_scheduler.WaitPriorityOperations(split.wait_tick);
	split.publish();
	split.publish = {};
	split.done    = true;
}

// GPU thread: a write recorded now must not reach the card before a copy of the old bytes has finished.
void BufferCache::CompleteSplitReadsBeforeWrite(uint64_t vaddr, uint64_t size) {
	for (const auto& read: m_pending_guest_reads) {
		if (read.split != nullptr && read.vaddr < vaddr + size && vaddr < read.vaddr + read.size) {
			const auto start = FrameBreakdown::NowNs();
			CompleteSplitRead(*read.split);
			g_split_gpu_wait_ns.fetch_add(FrameBreakdown::NowNs() - start, std::memory_order_relaxed);
		}
	}
}

// GPU thread: a buffer that a copy still reads must not go away.
void BufferCache::CompleteSplitReadsOf(BufferId id) {
	for (const auto& read: m_pending_guest_reads) {
		if (read.split != nullptr && read.split->buffer_id == id) {
			CompleteSplitRead(*read.split);
		}
	}
}

template <bool async, bool merge>
bool BufferCache::DownloadBufferMemory(Buffer& buffer, uint64_t vaddr, uint64_t size,
                                       [[maybe_unused]] std::shared_ptr<SplitRead>* split) {
	static_assert(async || !merge);
	DropGpuFills(vaddr, size);
	// The publish writes only what is still mapped by then (unmaps no longer wait for it).
	const auto unmap_sequence = m_scheduler.Context().UnmapSequence();
	std::vector<vk::BufferCopy> copies;
	uint64_t                    total_size     = 0;
	const auto                  buffer_address = buffer.CpuAddress();
	const auto collect = [&](uint64_t address, uint64_t bytes) noexcept {
		    m_memory_tracker.ValidateGpuDirtyPages(m_gpu_modified_ranges, address, bytes,
		                                           "buffer download");
		    m_gpu_modified_ranges.ForEachInRange(address, bytes, [&](uint64_t start, uint64_t end) {
			    copies.emplace_back(start - buffer_address, total_size, end - start);
			    // Keep packed ranges on separate cache lines, as in shadPS4.
			    total_size += Common::AlignUp(end - start, 64);
		    });
		    std::unique_lock ranges_lock(m_gpu_ranges_mutex);
		    m_gpu_modified_ranges.Subtract(address, bytes);
		    PublishGpuRangesVersion();
		    ForgetColorMetadataChecks(address, bytes);

	    };
	m_memory_tracker.ForEachDownloadRange<false>(vaddr, size, collect);
	if constexpr (async && !merge) {
		if (split != nullptr && !copies.empty()) {
			for (const auto page: m_group_reads) {
				DropGpuFills(page, TRACKER_PAGE_SIZE);
				m_memory_tracker.ForEachDownloadRange<false>(page, TRACKER_PAGE_SIZE, collect);
			}
		}
	}
	m_last_download_bytes = 0;
	if (copies.empty()) {
		return false;
	}
	for (const auto& copy: copies) {
		m_last_download_bytes += copy.size;
	}
	// NHL27RBTICK: "older" = the copied bytes were last written before the tick this download waits
	// for; "done" = their writer had already finished on the GPU when the download started.
	const bool tick_stats  = !async && PerfStatsEnabled();
	uint64_t   range_tick  = 0;
	bool       range_older = false;
	bool       range_done  = false;
	std::chrono::steady_clock::time_point tick_start {};
	if (tick_stats) {
		for (const auto& copy: copies) {
			range_tick = std::max(range_tick, RangeTicks::Lookup(buffer_address + copy.srcOffset, copy.size));
		}
		const bool second_queue = buffer.last_write_tick < m_scheduler.CurrentTick() &&
		                          Common::RuntimeFlags::Current().readback_queue;
		range_older = range_tick < (second_queue ? buffer.last_write_tick : m_scheduler.CurrentTick());
		range_done  = range_tick != 0 && m_scheduler.IsFree(range_tick);
		tick_start  = std::chrono::steady_clock::now();
	}
	const auto note_tick = [&](bool second_queue) {
		if (tick_stats) {
			RangeTicks::Record(second_queue,
			                   static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
			                       std::chrono::steady_clock::now() - tick_start).count()),
			                   range_tick == 0, range_older, range_done);
		}
	};
	(void)note_tick;

	if constexpr (!async) {
		// Experiment DirectGpuReads: when the last GPU writer of every copied byte has finished, read
		// the bytes straight from the mapped game buffer instead of copying them on the GPU and
		// waiting for that copy. Large downloads stay on the GPU path: reads of video memory over
		// PCIe are slow per byte.
		constexpr uint64_t DirectLimit = uint64_t {64} * 1024;
		if (Common::Experiments::Enabled(Common::Experiments::DirectGpuReads)) {
			const auto start = std::chrono::steady_clock::now();
			uint64_t   tick  = range_tick;
			if (!tick_stats) {
				for (const auto& copy: copies) {
					tick = std::max(tick, RangeTicks::Lookup(buffer_address + copy.srcOffset, copy.size));
				}
			}
			const auto count = [](std::atomic<uint64_t>& v) { v.fetch_add(1, std::memory_order_relaxed); };
			if (buffer.Mapped().empty()) {
				count(RangeTicks::g_direct_unmapped);
			} else if (m_last_download_bytes > DirectLimit) {
				count(RangeTicks::g_direct_big);
			} else if (tick == 0) {
				count(RangeTicks::g_direct_untracked);
			} else if (!m_scheduler.IsFree(tick)) {
				count(RangeTicks::g_direct_busy);
			} else {
				// Older asynchronous downloads of these bytes publish first, as on the GPU path.
				m_scheduler.WaitPriorityOperations(tick);
				const auto*                  gpu = buffer.Mapped().data();
				thread_local std::vector<uint8_t> bytes;
				for (const auto& copy: copies) {
					buffer.Invalidate(copy.srcOffset, copy.size);
					bytes.resize(copy.size);
					RangeTicks::CopyFromVideoMemory(bytes.data(), gpu + copy.srcOffset, copy.size);
					Libs::LibKernel::Memory::WriteBacking(buffer_address + copy.srcOffset, bytes.data(), copy.size);
				}
				count(RangeTicks::g_direct_n);
				RangeTicks::g_direct_bytes.fetch_add(m_last_download_bytes, std::memory_order_relaxed);
				RangeTicks::g_direct_ns.fetch_add(
				    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
				        std::chrono::steady_clock::now() - start).count()),
				    std::memory_order_relaxed);
				return true;
			}
		}
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::BufferDownloadBytes, total_size);


	std::shared_ptr<SplitRead> split_read;
	if constexpr (async && !merge) {
		if (split != nullptr) {
			split_read = TakeSplitRead(total_size);
		}
	}
	uint8_t*                mapped = nullptr;
	uint64_t                offset = 0;
	std::unique_ptr<Buffer> temporary;
	if (split_read != nullptr) {
		mapped = split_read->staging->Mapped().data();
	} else {
		std::tie(mapped, offset) = m_download_buffer.Map(total_size, 64);
	}
	if (split_read != nullptr) {
	} else if (mapped == nullptr) {
		temporary = std::make_unique<Buffer>(m_graphics, m_scheduler, MemoryUsage::Download, 0,
		                                     vk::BufferUsageFlagBits::eTransferDst, total_size);
		mapped = temporary->Mapped().data();
	} else {
		m_download_buffer.Commit();
	}
	const Buffer& download = split_read != nullptr ? *split_read->staging : temporary ? *temporary : m_download_buffer;
	for (auto& copy: copies) {
		copy.dstOffset += offset;
	}
	// Experiment LazySharedWrites: the guest bytes as they are before the faulting CPU write runs.
	// Asynchronous guest reads publish the same way: bytes the CPU stored while the download was
	// pending (through a mapping or a path that did not fault) are newer than the GPU's.
	std::vector<uint8_t> snapshot;
	if constexpr (async) {
		snapshot.resize(m_last_download_bytes);
		uint64_t at = 0;
		for (const auto& copy: copies) {
			if (!Libs::LibKernel::Memory::TryReadBacking(buffer_address + copy.srcOffset,
			                                             snapshot.data() + at, copy.size)) {
				snapshot.clear();
				break;
			}
			at += copy.size;
		}
	}
	auto publish = [this, mapped, offset, total_size, buffer_address, copies = copies, unmap_sequence,
	                staging = split_read != nullptr ? split_read->staging.get() : nullptr,
	                owner = std::move(temporary), snapshot = std::move(snapshot)]() mutable {
		const auto publish_start = async && PerfStatsEnabled() ? FrameBreakdown::NowNs() : 0;
		(staging != nullptr ? *staging : owner ? *owner : m_download_buffer).Invalidate(offset, total_size);
		uint64_t at = 0;
		for (const auto& copy: copies) {
			const auto* gpu = mapped + (copy.dstOffset - offset);
			if constexpr (!merge) {
				// Diagnostics: a pending guest read whose bytes changed before their publish (the old
				// publish wrote the GPU's bytes over them).
				if (!snapshot.empty() && AsyncKeepCheckWanted(copy.size)) {
					std::vector<uint8_t> now(copy.size);
					if (Libs::LibKernel::Memory::TryReadBacking(buffer_address + copy.srcOffset, now.data(), copy.size) &&
					    std::memcmp(now.data(), snapshot.data() + at, copy.size) != 0) {
						uint64_t changed = 0;
						for (uint64_t i = 0; i < copy.size; i++) {
							changed += now[i] != snapshot[at + i] ? 1u : 0u;
						}
						if (g_async_keep_reported.fetch_add(1, std::memory_order_relaxed) < 64) {
							std::printf("NHL27ASYNCKEEP: guest read download 0x%016llx+0x%llx: %llu bytes changed while "
							            "pending, kept\n",
							            static_cast<unsigned long long>(buffer_address + copy.srcOffset),
							            static_cast<unsigned long long>(copy.size),
							            static_cast<unsigned long long>(changed));
							std::fflush(stdout);
						}
					}
				}
			}
			const auto copy_address = buffer_address + copy.srcOffset;
			const auto* expected     = snapshot.empty() ? nullptr : snapshot.data() + at;
			m_scheduler.Context().WriteUnlessUnmapped(
			    unmap_sequence, copy_address, copy.size, [&](uint64_t address, uint64_t bytes) {
				    const auto skip = address - copy_address;
				    if (expected != nullptr) {
					    // Bytes the CPU stored since the download was queued are newer than the GPU's.
					    if (!Libs::LibKernel::Memory::TryMergeBacking(address, gpu + skip, expected + skip, bytes)) {
						    MergeBackedPages(address, gpu + skip, expected + skip, bytes);
					    }
				    } else {
					    Libs::LibKernel::Memory::WriteBacking(address, gpu + skip, bytes);
				    }
			    });
			at += copy.size;
		}
		if (publish_start != 0) {
			g_rd_publish_n.fetch_add(1, std::memory_order_relaxed);
			g_rd_publish_ns.fetch_add(FrameBreakdown::NowNs() - publish_start, std::memory_order_relaxed);
		}
	};
	if constexpr (async && !merge) {
		if (split_read != nullptr) {
			split_read->wait_tick = buffer.last_write_tick;
			split_read->publish   = std::move(publish);
			// The ordinary way is no longer open here: the bytes left the dirty ranges, and a failed submission
			// on this queue means a lost card.
			EXIT_NOT_IMPLEMENTED(!SubmitSplitRead(*split_read, buffer, copies, split_read->wait_tick));
			g_split_reads.fetch_add(1, std::memory_order_relaxed);
			*split = std::move(split_read);
			return true;
		}
	}
	ReadbackWaitNote wait_note;
	if constexpr (!async) {
		const uint64_t wait_tick = buffer.last_write_tick;
		if (CpReadDebugEnabled()) {
			wait_note.Begin(m_scheduler, wait_tick);
		}
		// KYTY_READBACK_QUEUE: a buffer last written by an already submitted command buffer is
		// copied on the second queue once that submission finishes, not after everything queued.
		if (wait_tick < m_scheduler.CurrentTick() &&
		    Common::RuntimeFlags::Current().readback_queue) {
			const auto rb_start = std::chrono::steady_clock::now();
			const bool ok = ReadbackOnSecondQueue(buffer, download, copies, wait_tick);
			if (FrameBreakdown::Enabled()) {
				FrameBreakdown::Add(ok ? FrameBreakdown::g_counters.port_rbq_used
				                       : FrameBreakdown::g_counters.port_rbq_fallback);
				FrameBreakdown::Add(FrameBreakdown::g_counters.port_rbq_wait_ns,
				                    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
				                        std::chrono::steady_clock::now() - rb_start).count()));
			}
			if (ok) {
				// Older asynchronous downloads of these bytes publish first, as on the normal path.
				m_scheduler.WaitPriorityOperations(wait_tick);
				publish();
				note_tick(true);
				wait_note.queue = true;
				return true;
			}
		}
	}

	auto& command = m_scheduler.Current();
	command.EndRendering();
	const auto              native = command.Handle();
	vk::BufferMemoryBarrier before {};
	before.srcAccessMask       = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
	before.dstAccessMask       = vk::AccessFlagBits::eTransferRead;
	before.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	before.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	before.buffer              = buffer.Handle();
	before.offset              = 0;
	before.size                = buffer.Size();
	native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
	                       vk::PipelineStageFlagBits::eTransfer, {}, 0, nullptr, 1, &before, 0,
	                       nullptr);
	{
		const HostTiming timing(native, "h-down", buffer.CpuAddress(), 0);
		native.copyBuffer(buffer.Handle(), download.Handle(),
		                  static_cast<uint32_t>(copies.size()), copies.data());
	}

	auto after          = before;
	after.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
	after.dstAccessMask = vk::AccessFlagBits::eHostRead;
	after.buffer        = download.Handle();
	after.offset        = offset;
	after.size          = total_size;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                       vk::PipelineStageFlagBits::eAllCommands |
	                           vk::PipelineStageFlagBits::eHost,
	                       {}, 0, nullptr, 1, &after, 0, nullptr);
	uint64_t written_begin = UINT64_MAX;
	uint64_t written_end   = 0;
	for (const auto& copy: copies) {
		written_begin = std::min(written_begin, buffer_address + copy.srcOffset);
		written_end   = std::max(written_end, buffer_address + copy.srcOffset + copy.size);
	}
	if constexpr (async) {
		m_scheduler.DeferPriorityOperation(std::move(publish), written_begin,
		                                   written_end - written_begin);
	} else {
		const auto tick = m_scheduler.CurrentTick();
		m_scheduler.Wait(tick);
		m_scheduler.WaitPriorityOperations(tick);
		publish();
		note_tick(false);
	}
	return true;
}

bool BufferCache::ReadbackOnSecondQueue(const Buffer& source, const Buffer& destination,
                                        std::span<const vk::BufferCopy> copies,
                                        uint64_t                        wait_tick) {
	auto& graphics = m_graphics;
	// Experiments ReadbackTransfer / ReadbackCompute: a queue of another family copies beside the
	// graphics work instead of after the work running on the graphics engine.
	uint32_t kind = 0;
	// KYTY_READBACK_TRANSFER=1 (env only; -2% +- 7.5 as experiment bit 8): the transfer-only family.
	static const bool readback_transfer = [] {
		const char* value = std::getenv("KYTY_READBACK_TRANSFER");
		return value != nullptr && value[0] == '1';
	}();
	if (readback_transfer && graphics.readback_queues[2] != nullptr) {
		kind = 2;
	} else if (Common::Experiments::Enabled(Common::Experiments::ReadbackCompute) &&
	           graphics.readback_queues[1] != nullptr) {
		kind = 1;
	}
	const auto queue = graphics.readback_queues[kind];
	if (queue == nullptr || copies.empty()) {
		return false;
	}
	auto& readback_buffer = m_readback_buffer[kind];
	auto& readback_fence  = m_readback_fence[kind];
	if (readback_buffer == nullptr) {
		vk::CommandPoolCreateInfo pool_info {};
		pool_info.flags            = vk::CommandPoolCreateFlagBits::eResetCommandBuffer;
		pool_info.queueFamilyIndex = graphics.readback_families[kind];
		if (graphics.device.createCommandPool(&pool_info, nullptr, &m_readback_pool[kind]) !=
		    vk::Result::eSuccess) {
			return false;
		}
		vk::CommandBufferAllocateInfo alloc {};
		alloc.commandPool        = m_readback_pool[kind];
		alloc.level              = vk::CommandBufferLevel::ePrimary;
		alloc.commandBufferCount = 1;
		vk::FenceCreateInfo fence_info {};
		if (graphics.device.allocateCommandBuffers(&alloc, &readback_buffer) != vk::Result::eSuccess ||
		    graphics.device.createFence(&fence_info, nullptr, &readback_fence) != vk::Result::eSuccess) {
			readback_buffer = nullptr;
			return false;
		}
	}
	vk::CommandBufferBeginInfo begin {};
	begin.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
	if (readback_buffer.begin(&begin) != vk::Result::eSuccess) {
		return false;
	}
	readback_buffer.copyBuffer(source.Handle(), destination.Handle(),
	                             static_cast<uint32_t>(copies.size()), copies.data());
	vk::MemoryBarrier host {};
	host.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
	host.dstAccessMask = vk::AccessFlagBits::eHostRead;
	readback_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                                  vk::PipelineStageFlagBits::eHost, {}, 1, &host, 0, nullptr, 0,
	                                  nullptr);
	if (readback_buffer.end() != vk::Result::eSuccess) {
		return false;
	}
	const auto                      semaphore = m_scheduler.GetMasterSemaphore().Handle();
	const vk::PipelineStageFlags    stage     = vk::PipelineStageFlagBits::eTransfer;
	vk::TimelineSemaphoreSubmitInfo timeline {};
	timeline.waitSemaphoreValueCount = 1;
	timeline.pWaitSemaphoreValues    = &wait_tick;
	vk::SubmitInfo submit {};
	submit.pNext              = &timeline;
	submit.waitSemaphoreCount = 1;
	submit.pWaitSemaphores    = &semaphore;
	submit.pWaitDstStageMask  = &stage;
	submit.commandBufferCount = 1;
	submit.pCommandBuffers    = &readback_buffer;
	// A wait for a tick the recording thread has not submitted yet (wait before signal) lost the
	// device on NHL 27 with the threaded GPU pipeline.
	m_scheduler.WaitSubmitted(wait_tick);
	// The compute queue's own wait for the writer timed the GPU out (TDR, device lost) at one
	// point of NHL 27's match load in about one boot of four (none in five boots without the
	// second queue): the CPU waits for the writer first, so the queue's wait (kept for its memory
	// dependency) is already satisfied.
	m_scheduler.GetMasterSemaphore().Wait(wait_tick);
	vk::Result result;
	{
		const auto        asked = Common::HopTrace::NowNs();
		Common::LockGuard lock(graphics.queue_mutex);
		const Common::HopTrace::QueueOpScope queue_op(Common::HopTrace::QueueOp::Readback, asked);
		result = queue.submit(1, &submit, readback_fence);
	}
	if (result != vk::Result::eSuccess) {
		// The ordinary path (record into the current command buffer, wait for it) still works.
		static std::atomic<uint32_t> reported {0};
		if (reported.fetch_add(1, std::memory_order_relaxed) < 8) {
			std::printf("NHL27READBACK: second-queue submission failed (%s, tick %llu, gpu thread %d); "
			            "using the ordinary readback\n",
			            vk::to_string(result).c_str(), static_cast<unsigned long long>(wait_tick),
			            GuestGpu::IsGpuThread() ? 1 : 0);
			std::fflush(stdout);
		}
		(void)readback_buffer.reset({});
		return false;
	}
	Common::Timeline::Mark("readback-queue", wait_tick);
	// KYTY_READBACK_SPIN=1: most copies of finished data take tens of microseconds, less than
	// waking a thread that sleeps on the fence (measured within noise as experiment bit 9).
	static const bool readback_spin = [] {
		const char* value = std::getenv("KYTY_READBACK_SPIN");
		return value != nullptr && value[0] == '1';
	}();
	if (readback_spin) {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(150);
		while (graphics.device.getFenceStatus(readback_fence) == vk::Result::eNotReady &&
		       std::chrono::steady_clock::now() < deadline) {
			std::this_thread::yield();
		}
	}
	EXIT_NOT_IMPLEMENTED(ReadbackFenceWait(graphics, readback_fence) != vk::Result::eSuccess);
	Common::Timeline::Mark("readback-done", wait_tick);
	(void)graphics.device.resetFences(1, &readback_fence);
	(void)readback_buffer.reset({});
	return true;
}

// The table has one 8-byte entry for each 16 KiB of guest address space: 768 MiB of video memory for all of it, and a
// game uses a few MiB. With robustBufferAccess2 a read past the end gives 0 ("not cached"), so the table starts with
// the first 128 GiB (64 MiB) and grows with the highest registered address. KYTY_BDA_TABLE_MB: the start size (0 = all).
static uint64_t BdaTableStartSize() {
	const char*    value = std::getenv("KYTY_BDA_TABLE_MB");
	const uint64_t start = (value != nullptr ? std::strtoull(value, nullptr, 10) : 64) << 20u;
	if (start == 0 || !g_shader_robust_buffer_access2.load(std::memory_order_relaxed)) {
		return BufferCache::BDA_PAGETABLE_SIZE;
	}
	return std::min<uint64_t>(start, BufferCache::BDA_PAGETABLE_SIZE);
}

static uint64_t DirectUploadBytes() {
	if (const char* value = std::getenv("KYTY_UPLOAD_DIRECT"); value != nullptr) {
		return std::min<uint64_t>(std::strtoull(value, nullptr, 10), 1024) * MiB;
	}
	return 0;
}

BufferCache::BufferCache(GraphicContext& graphics, CommandScheduler& scheduler,
                         PageManager& page_manager, TextureCache& texture_cache)
    : m_graphics(graphics), m_scheduler(scheduler), m_fault_manager(graphics, scheduler, *this),
      m_gds_buffer(graphics, scheduler, MemoryUsage::Stream, 0, AllFlags, GdsBufferSize),
      m_bda_pagetable_buffer(std::make_unique<Buffer>(graphics, scheduler, MemoryUsage::DeviceLocal, 0, AllFlags,
                                                      BdaTableStartSize())),
      m_memory_tracker(page_manager),
      m_staging_buffer(graphics, scheduler, MemoryUsage::Upload, 512 * MiB),
      m_stream_buffer(graphics, scheduler, MemoryUsage::Stream, 64 * MiB),
      m_download_buffer(graphics, scheduler, MemoryUsage::Download, DownloadBufferSize()),
      m_device_buffer(graphics, scheduler, MemoryUsage::DeviceLocal, 128 * MiB),
      m_texture_cache(texture_cache) {
	std::memset(m_gds_buffer.Mapped().data(), 0, static_cast<size_t>(m_gds_buffer.Size()));
	// KYTY_UPLOAD_DIRECT=<MB>: the CPU writes uploads of game buffers into the card's own memory (Resizable BAR), so the
	// card copies them at the speed of its memory and does not wait for the bus (about 16 MB a frame: 0.7 -> 0.26 ms of
	// card time in play). Off by default: two of eight test
	// games with it had a 40 % slower draw thread, cause unknown.
	if (const uint64_t ring = DirectUploadBytes(); ring != 0) {
		m_direct_staging = std::make_unique<StreamBuffer>(graphics, scheduler, MemoryUsage::Stream, ring);
		if (!m_direct_staging->IsCoherent()) {
			m_direct_staging.reset();
		}
	}
	std::printf("NHL27UPLOAD: direct uploads, %llu MB\n",
	            static_cast<unsigned long long>(m_direct_staging ? m_direct_staging->Size() / MiB : 0));
	m_gds_buffer.Flush(0, m_gds_buffer.Size());
	SetVulkanObjectNameF(m_graphics.device, m_bda_pagetable_buffer->Handle(),
	                     "BDA Page Table Buffer");
	m_scheduler.BeginCommand();
	for (auto* buffer: {m_bda_pagetable_buffer.get(), m_fault_manager.GetFaultBuffer()}) {
		buffer->Fill(0, buffer->Size(), 0);
	}
	const auto null_id =
	    m_slot_buffers.insert(m_graphics, m_scheduler, MemoryUsage::DeviceLocal, 0, AllFlags, 16);
	EXIT_IF(null_id != NULL_BUFFER_ID);
	SetVulkanObjectNameF(m_graphics.device, GetBuffer(null_id).Handle(), "Kyty.NullBuffer");
	if (!m_graphics.CanReportMemoryUsage()) {
		return;
	}
	constexpr int64_t GiB              = 1024ll * 1024 * 1024;
	constexpr int64_t target_threshold = 8 * GiB;
	const auto        budget =
	    static_cast<int64_t>(std::min<uint64_t>(m_graphics.GetTotalMemoryBudget(), INT64_MAX));
	Common::Experiments::SetReadDoneSyncForBudget(static_cast<uint64_t>(budget));
	const auto threshold = std::min(budget, target_threshold);
	const auto expected  = std::min(budget - 6 * threshold / 10, budget - GiB);
	const auto critical  = std::min(budget - 2 * threshold / 10, budget - GiB / 2);
	m_trigger_gc_memory  = static_cast<uint64_t>(std::max<int64_t>(expected, GiB));
	m_critical_gc_memory = static_cast<uint64_t>(std::max<int64_t>(critical, 2 * GiB));
	m_start_trigger      = m_trigger_gc_memory;
	m_start_critical     = m_critical_gc_memory;
}

BufferCache::~BufferCache() {
	if (!m_gpu_modified_ranges.Empty()) {
		EXIT("BufferCache: destroyed with pending GPU-modified ranges\n");
	}
	for (const auto& [vaddr, id]: m_buffers) {
		(void)vaddr;
		const auto& buffer = m_slot_buffers[id];
		if (m_memory_tracker.IsRegionGpuModified(buffer.CpuAddress(), buffer.Size())) {
			EXIT("BufferCache: destroyed with GPU-modified buffer\n");
		}
	}
	m_buffers.clear();
}

// NHL27LABEL (KYTY_PERF_STATS=1): how direct label writes resolve. A failed label write falls back to
// PrepareGpuWrite, which downloads GPU-dirty bytes on the page and waits for queued GPU work. Every 5 s.
namespace {
enum LabelOutcome : size_t {
	LabelOk,
	LabelUncached,
	LabelBadSize,
	LabelNoBuffer,
	LabelNotCovered,
	LabelOwnerCovers,
	LabelBacking,
	LabelCount
};
std::atomic<uint64_t> g_label_outcomes[LabelCount] {};
void NoteLabel(LabelOutcome outcome, uint64_t vaddr) {
	if (!PerfStatsEnabled()) {
		return;
	}
	g_label_outcomes[outcome].fetch_add(1, std::memory_order_relaxed);
	static std::atomic<int64_t>  last_ns {0};
	static std::atomic<uint64_t> last_vaddr {0};
	if (outcome != LabelOk && outcome != LabelUncached) {
		last_vaddr.store(vaddr, std::memory_order_relaxed);
	}
	const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
	                        std::chrono::steady_clock::now().time_since_epoch())
	                        .count();
	int64_t prev = last_ns.load(std::memory_order_relaxed);
	if (now - prev < 5'000'000'000 || !last_ns.compare_exchange_strong(prev, now)) {
		return;
	}
	uint64_t n[LabelCount] {};
	for (size_t i = 0; i < LabelCount; i++) {
		n[i] = g_label_outcomes[i].exchange(0, std::memory_order_relaxed);
	}
	std::printf("NHL27LABEL: ok=%llu uncached_ok=%llu bad_size=%llu no_buffer=%llu not_covered=%llu "
	            "(page_owner_covers=%llu) backing_fail=%llu last_fail_vaddr=0x%016llx\n",
	            static_cast<unsigned long long>(n[LabelOk]), static_cast<unsigned long long>(n[LabelUncached]),
	            static_cast<unsigned long long>(n[LabelBadSize]), static_cast<unsigned long long>(n[LabelNoBuffer]),
	            static_cast<unsigned long long>(n[LabelNotCovered]),
	            static_cast<unsigned long long>(n[LabelOwnerCovers]), static_cast<unsigned long long>(n[LabelBacking]),
	            static_cast<unsigned long long>(last_vaddr.load(std::memory_order_relaxed)));
	std::fflush(stdout);
}
} // namespace

// NHL27LABELUSE (KYTY_PERF_STATS=1): where the label writes that record a GPU copy go, and what each one costs: a
// render pass ended, GPU work recorded since the one before it. Render execution thread only.
static void NoteLabelUse(uint64_t vaddr, uint64_t size, const void* data, const Buffer& buffer, bool page_dirty, bool range_dirty,
                         bool rendering, bool cpu_dirty) {
	struct Page {
		uint64_t count = 0, dirty = 0, range = 0, cpu = 0, rendering = 0, alone = 0, bytes = 0, first = 0, base = 0, buffer_bytes = 0, value = 0;
	};
	static std::mutex                         mutex;
	static std::unordered_map<uint64_t, Page> pages;
	static uint64_t                           last_work = 0;
	static auto                               last      = std::chrono::steady_clock::now();
	const std::lock_guard                     lock(mutex);
	const uint64_t                            work = CpuCrumbCount();
	auto&                                     page = pages[vaddr >> 12u];
	page.count++;
	page.dirty += page_dirty ? 1 : 0;
	page.range += range_dirty ? 1 : 0;
	page.cpu += cpu_dirty ? 1 : 0;
	page.rendering += rendering ? 1 : 0;
	page.alone += work != last_work ? 1 : 0;
	page.bytes += size;
	page.first        = vaddr;
	page.base         = buffer.CpuAddress();
	page.buffer_bytes = buffer.Size();
	std::memcpy(&page.value, data, std::min<uint64_t>(size, sizeof(page.value)));
	last_work      = work;
	const auto now = std::chrono::steady_clock::now();
	if (now - last < std::chrono::seconds(10)) {
		return;
	}
	last = now;
	std::vector<std::pair<uint64_t, Page>> list(pages.begin(), pages.end());
	Page                                   sum;
	for (const auto& [at, p]: list) {
		sum.count += p.count;
		sum.dirty += p.dirty;
		sum.range += p.range;
		sum.cpu += p.cpu;
		sum.rendering += p.rendering;
		sum.alone += p.alone;
		sum.bytes += p.bytes;
	}
	std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.second.count > b.second.count; });
	std::printf("NHL27LABELUSE 10s: %llu labels, %llu bytes, %zu pages; page GPU-written %llu, label bytes GPU-written %llu, page "
	            "CPU-changed %llu, ended a render pass %llu, first after GPU work %llu\n",
	            static_cast<unsigned long long>(sum.count), static_cast<unsigned long long>(sum.bytes), list.size(),
	            static_cast<unsigned long long>(sum.dirty), static_cast<unsigned long long>(sum.range),
	            static_cast<unsigned long long>(sum.cpu), static_cast<unsigned long long>(sum.rendering), static_cast<unsigned long long>(sum.alone));
	for (size_t i = 0; i < std::min<size_t>(list.size(), 12); i++) {
		const auto& p = list[i].second;
		std::printf("NHL27LABELUSE page=%llx n=%llu bytes=%llu dirty=%llu range=%llu cpu=%llu rendering=%llu alone=%llu last=%llx value=%llx "
		            "buffer=%llx+%llx\n",
		            static_cast<unsigned long long>(list[i].first << 12u), static_cast<unsigned long long>(p.count),
		            static_cast<unsigned long long>(p.bytes), static_cast<unsigned long long>(p.dirty),
		            static_cast<unsigned long long>(p.range), static_cast<unsigned long long>(p.cpu),
		            static_cast<unsigned long long>(p.rendering),
		            static_cast<unsigned long long>(p.alone), static_cast<unsigned long long>(p.first),
		            static_cast<unsigned long long>(p.value), static_cast<unsigned long long>(p.base),
		            static_cast<unsigned long long>(p.buffer_bytes));
	}
	std::fflush(stdout);
	pages.clear();
}

bool BufferCache::TryWriteLabel(uint64_t vaddr, const void* data, uint64_t size) {
	if (size == 0 || size > 256 || (size & 3u) != 0 || (vaddr & 3u) != 0 || data == nullptr ||
	    !GuestRange {vaddr, size}.Valid()) {
		NoteLabel(LabelBadSize, vaddr);
		return false;
	}
	Libs::LibKernel::Memory::NoteHostWrite(vaddr, size, Libs::LibKernel::Memory::HostWriteSource::Label,
	                                       data);
	// KYTY_LABEL_UNCACHED_DIRECT=1 (experiment, off by default): a label no buffer covers has no GPU copy
	// to keep coherent, so write the backing directly. Its page can still be protected for other
	// GPU-written bytes; preparing it would download those and wait for queued GPU work (about 19 ms per
	// label in the NHL 27 menus). Labels inside an image, or on GPU-dirty bytes, keep the old path.
	static const bool uncached_direct = [] {
		const char* value = std::getenv("KYTY_LABEL_UNCACHED_DIRECT");
		return value != nullptr && value[0] == '1';
	}();
	const auto write_uncached = [&] {
		if (!uncached_direct || HasGpuDirtyBytes(vaddr, size) || m_texture_cache.HasImagesInRegion(vaddr, size) ||
		    !Libs::LibKernel::Memory::TryWriteBacking(vaddr, data, size)) {
			return false;
		}
		DropGpuFills(vaddr, size);
		return true;
	};
	// Labels fit within one cache page. Do not create a buffer or change page ownership.
	const auto found = m_buffers.upper_bound(vaddr);
	if (found == m_buffers.begin()) {
		const bool written = write_uncached();
		NoteLabel(written ? LabelUncached : LabelNoBuffer, vaddr);
		return written;
	}
	auto& buffer = m_slot_buffers[std::prev(found)->second];
	if (vaddr < buffer.CpuAddress() || vaddr - buffer.CpuAddress() > buffer.Size() ||
	    size > buffer.Size() - (vaddr - buffer.CpuAddress())) {
		const auto* owner = m_page_table.Find(vaddr >> PageTable::kPageBits);
		const bool owner_covers = owner != nullptr && *owner && m_slot_buffers[*owner].IsInBounds(vaddr, size);
		if (owner_covers) {
			NoteLabel(LabelOwnerCovers, vaddr);
			return false;
		}
		const bool written = write_uncached();
		NoteLabel(written ? LabelUncached : LabelNotCovered, vaddr);
		return written;
	}
	if (!Libs::LibKernel::Memory::TryWriteBacking(vaddr, data, size)) {
		NoteLabel(LabelBacking, vaddr);
		return false;
	}
	NoteLabel(LabelOk, vaddr);
	if (PerfStatsEnabled()) {
		NoteLabelUse(vaddr, size, data, buffer, m_memory_tracker.IsRegionGpuModified(vaddr, size),
		             HasGpuDirtyBytes(vaddr, size), m_scheduler.Current().IsRendering(),
		             m_memory_tracker.IsRegionCpuModified(vaddr, size));
	}
	DropGpuFills(vaddr, size);
	// A label on a page without GPU-written bytes counts as a CPU write: the next use of the page uploads it. NHL 27
	// writes about 200 labels a frame into GPU buffers, none of them on a GPU-written page. A copy for each of
	// them ended the render pass (12 a frame) and stopped the GPU twice (two full barriers): GPU time in play 7.8 ->
	// 6.7 ms, execution thread 8.8 -> 8.1 ms without them. KYTY_LABEL_LAZY=0: always a copy.
	static const bool lazy = [] {
		const char* value = std::getenv("KYTY_LABEL_LAZY");
		return value == nullptr || value[0] != '0';
	}();
	if (lazy && (vaddr >> 12u) == ((vaddr + size - 1) >> 12u) && !HasGpuDirtyBytes(vaddr, size) &&
	    m_memory_tracker.TryTakeOrderedWrite(vaddr, size)) {
		TouchBuffer(buffer);
		return true;
	}
	// Keep the GPU copy coherent so a later download cannot restore an old label.
	// Other GPU-owned bytes on the page are untouched and remain tracked as dirty.
	WriteDataBuffer(buffer, vaddr, data, size);
	TouchBuffer(buffer);
	return true;
}

void BufferCache::InvalidateMemory(uint64_t vaddr, uint64_t size) {
	if (!GuestRange {vaddr, size}.Valid()) {
		EXIT("BufferCache: invalid memory-invalidation range\n");
	}
	DropGpuFills(vaddr, size);
	m_memory_tracker.InvalidateRegion(vaddr, size,
	                                  [this, vaddr, size] { ReadMemory(vaddr, size, true); });
}

static bool SharedWritesDebug() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_DBG_SHARED_WRITES");
		return value != nullptr && value[0] == '1';
	}();
	return enabled;
}

// Where a lazy shared write may be taken. One player's game crashed in the Edit / Create Player
// screens (30 Hz) while scrolling through equipment with lazy writes on, and stopped crashing with
// them off; the crash was never reproduced and left no log. So by default only play (the game asks
// for 60 Hz) takes them, and every 30 Hz screen waits for the GPU as with the switch off.
// KYTY_LAZY_SHARED_WRITES_RATES=all: at any rate, as every build up to v0.10.0 did.
// KYTY_LAZY_SHARED_WRITES_HOLD_MS=<n>: also for n ms after the game left 60 Hz (replays).
static bool LazySharedWriteRateOk() {
	static const bool all_rates = [] {
		const char* value = std::getenv("KYTY_LAZY_SHARED_WRITES_RATES");
		return value != nullptr && std::strcmp(value, "all") == 0;
	}();
	static const uint64_t hold_ms = [] {
		const char* value = std::getenv("KYTY_LAZY_SHARED_WRITES_HOLD_MS");
		return value != nullptr ? std::min<uint64_t>(std::strtoull(value, nullptr, 10), 600000) : 0;
	}();
	return all_rates || Common::HitchWhy::InPlay(hold_ms);
}

bool BufferCache::LazySharedWriteEligible(uint64_t vaddr, uint64_t size) {
	// The stored bytes must not be GPU-written themselves, and the GPU must own only a few bytes
	// of each page involved.
	if (size == 0 || HasGpuDirtyBytes(vaddr, size)) {
		return false;
	}
	const auto first = vaddr & ~(TRACKER_PAGE_SIZE - 1);
	const auto last  = (vaddr + size + TRACKER_PAGE_SIZE - 1) & ~(TRACKER_PAGE_SIZE - 1);
	uint64_t   dirty = 0;
	m_gpu_modified_ranges.ForEachInRange(first, last - first,
	                                     [&](uint64_t start, uint64_t end) { dirty += end - start; });
	return dirty != 0 && dirty <= 256;
}

bool BufferCache::OverlapsPendingGuestBytes(uint64_t vaddr, uint64_t size) const {
	for (const auto& read: m_pending_guest_reads) {
		if (!(read.vaddr < vaddr + size && vaddr < read.vaddr + read.size)) continue;
		for (const auto& [begin, end]: read.bytes) {
			if (begin < vaddr + size && vaddr < end) return true;
		}
	}
	return false;
}

bool BufferCache::OverlapsPendingGuestRead(uint64_t vaddr, uint64_t size) const {
	for (const auto& read: m_pending_guest_reads) {
		if (read.vaddr < vaddr + size && vaddr < read.vaddr + read.size) return true;
	}
	return false;
}

void BufferCache::RebuildPendingReadRanges() {
	std::unique_lock ranges_lock(m_gpu_ranges_mutex);
	m_pending_read_ranges.Clear();
	for (const auto& read: m_pending_guest_reads) {
		m_pending_read_ranges.Add(read.vaddr, read.size);
	}
	PublishGpuRangesVersion();
}

void BufferCache::FinishPendingGuestReads(uint64_t vaddr, uint64_t size) {
	// Once their bytes are in guest memory, finished reads leave the shared set.
	struct Rebuild {
		BufferCache* cache;
		bool         finished = false;
		~Rebuild() {
			if (finished) cache->RebuildPendingReadRanges();
		}
	} rebuild {this};
	std::vector<std::pair<uint64_t, uint64_t>> ranges;
	for (size_t i = 0; i < m_pending_guest_reads.size();) {
		const auto read = m_pending_guest_reads[i];
		if (!(read.vaddr < vaddr + size && vaddr < read.vaddr + read.size)) {
			++i;
			continue;
		}
		ranges.clear();
		// The publish wrote the downloaded bytes to guest memory. Pages the GPU wrote again since
		// keep their protection, like ForgetGpuWrite.
		if (read.split != nullptr) {
			const auto start = FrameBreakdown::NowNs();
			CompleteSplitRead(*read.split);
			g_split_gpu_wait_ns.fetch_add(FrameBreakdown::NowNs() - start, std::memory_order_relaxed);
			(void)m_graphics.device.resetFences(1, &read.split->fence);
			(void)read.split->command.reset({});
			// All ranges of one copy finish together (KYTY_READ_GROUP).
			std::erase_if(m_pending_guest_reads, [&](const PendingGuestRead& other) {
				if (other.split != read.split) {
					return false;
				}
				ranges.emplace_back(other.vaddr, other.size);
				return true;
			});
			m_split_free.push_back(read.split);
			m_split_count--;
			i = 0;
		} else {
			m_pending_guest_reads.erase(m_pending_guest_reads.begin() + static_cast<ptrdiff_t>(i));
			ranges.emplace_back(read.vaddr, read.size);
			m_scheduler.WaitPriorityOperations(read.tick);
		}
		m_pending_guest_read_count.fetch_sub(ranges.size(), std::memory_order_release);
		rebuild.finished = true;
		for (const auto& [begin, bytes]: ranges) {
			const auto first = begin & ~(TRACKER_PAGE_SIZE - 1);
			const auto last  = (begin + bytes + TRACKER_PAGE_SIZE - 1) & ~(TRACKER_PAGE_SIZE - 1);
			for (auto page = first; page < last; page += TRACKER_PAGE_SIZE) {
				if (!m_gpu_modified_ranges.Intersects(page, TRACKER_PAGE_SIZE) &&
				    !OverlapsPendingGuestRead(page, TRACKER_PAGE_SIZE)) {
					m_memory_tracker.UnmarkRegionAsGpuModified(page, TRACKER_PAGE_SIZE);
				}
			}
		}
	}
}

// KYTY_READ_GROUP=1: NHL 27 reads the same 14 or so card-written pages in each frame, and each read was a round
// trip of its own (0.1 ms on a game thread). The first read of a frame takes along the pages of the same buffer
// that the game keeps reading. The writer of all bytes of the buffer has finished then (split reads only).
static bool ReadGroupEnabled() {
	static const bool on = [] {
		const char* value = std::getenv("KYTY_READ_GROUP");
		return value != nullptr && value[0] == '1';
	}();
	return on;
}

[[gnu::noinline]] void BufferCache::NoteGuestRead(uint64_t page) {
	const auto now = FrameBreakdown::NowNs();
	if (m_read_history.size() > 4096) {
		std::erase_if(m_read_history, [now](const auto& entry) { return now - entry.second.last_ns > 1000000000ull; });
	}
	auto&      entry = m_read_history[page];
	const auto gap   = now - entry.last_ns;
	if (gap >= 2000000) {
		entry.streak = gap <= 100000000 ? entry.streak + 1 : 0;
	}
	entry.last_ns = now;
	entry.credit  = entry.streak >= 3 ? 60 : 0;
}

[[gnu::noinline]] void BufferCache::PickGroupReads(const Buffer& buffer, uint64_t skip_begin, uint64_t skip_end) {
	constexpr size_t MaxPages = 64;
	m_group_reads.clear();
	const auto now   = FrameBreakdown::NowNs();
	const auto begin = buffer.CpuAddress();
	const auto end   = begin + buffer.Size();
	for (auto it = m_read_history.lower_bound(begin); it != m_read_history.end() && it->first + TRACKER_PAGE_SIZE <= end;
	     ++it) {
		auto& [page, entry] = *it;
		if (entry.credit == 0 || now - entry.last_ns > 100000000 || (page >= skip_begin && page < skip_end) ||
		    !m_gpu_modified_ranges.Intersects(page, TRACKER_PAGE_SIZE) ||
		    OverlapsPendingGuestRead(page, TRACKER_PAGE_SIZE)) {
			continue;
		}
		entry.credit--;
		entry.last_ns = now;
		m_group_reads.push_back(page);
		if (m_group_reads.size() == MaxPages) {
			break;
		}
	}
	static uint64_t printed = 0;
	static uint64_t reads   = 0;
	static uint64_t pages   = 0;
	reads++;
	pages += m_group_reads.size();
	if (now - printed > 5000000000ull) {
		std::printf("NHL27READGROUP: reads=%llu with %llu more pages, known pages %zu\n",
		            static_cast<unsigned long long>(reads), static_cast<unsigned long long>(pages), m_read_history.size());
		printed = now;
		reads = pages = 0;
	}
}

// At a scene change the game copies tens of megabytes over memory that the card wrote before: a round trip to the card
// for each 64 KiB, up to 900 in one frame, while the execution thread waits (50-70 ms). A store that goes on where the
// last download ended takes four times as much as that one, up to 1 MiB. KYTY_WRITE_STREAMS=0: always 64 KiB.
uint64_t BufferCache::WriteStreams::End(uint64_t begin, uint64_t end) {
	static const bool on = [] {
		const char* value = std::getenv("KYTY_WRITE_STREAMS");
		return value == nullptr || value[0] != '0';
	}();
	constexpr uint64_t MaxBytes = 1024 * 1024;
	if (!on) {
		return end;
	}
	for (auto& stream: m_streams) {
		if (begin < stream.next && stream.next - begin <= stream.bytes) {
			return std::max(end, stream.next); // the same store again: the writer had not finished
		}
		if (stream.next != 0 && begin >= stream.next && begin - stream.next < end - begin) {
			stream.bytes = std::min(stream.bytes * 4, MaxBytes);
			stream.next  = std::max(end, begin + stream.bytes);
			return stream.next;
		}
	}
	m_streams[m_oldest] = {end, end - begin};
	m_oldest            = (m_oldest + 1) % m_streams.size();
	return end;
}

static thread_local uint64_t g_fault_rip = 0;
static thread_local BufferCache::WriteTag g_write_tag = BufferCache::WriteTag::None;

BufferCache::WriteTagScope::WriteTagScope(WriteTag tag) noexcept: m_saved(g_write_tag) {
	g_write_tag = tag;
}

BufferCache::WriteTagScope::~WriteTagScope() {
	g_write_tag = m_saved;
}

// Index Count: a guest thread's invalidation outside a write fault (file I/O, unmap).
static const char* WriteTagName(uint64_t rip) {
	static constexpr const char* names[] = {"gpu-untagged", "eop-label", "write-data",    "texture-keys",
	                                        "unmap",        "fill",      "guest-no-fault"};
	static_assert(std::size(names) == static_cast<size_t>(BufferCache::WriteTag::Count) + 1);
	return rip < std::size(names) ? names[rip] : nullptr;
}

void BufferCache::NoteReadbackShader(uint64_t hash) noexcept {
	g_readback_shader = hash;
}

void BufferCache::NoteFaultRip(uint64_t rip) {
	g_fault_rip = rip;
}

// NHL27WRITEBACK: CPU-write readbacks (a write to a GPU-written page) by faulting guest instruction,
// cumulative, the top entries by wait time every 5 s. Writes with no faulting guest instruction (rip=0:
// GPU-thread writes such as CP labels, unmaps, metadata and fills) are split by thread and invalidation
// size, so their sources can be told apart: a CP label write invalidates 1 byte, an unmap its whole range.
struct WriteBackStat {
	uint64_t rip    = 0;
	uint64_t count  = 0;
	uint64_t ns     = 0;
	uint64_t vaddr  = 0;
	uint64_t size   = 0;
	uint64_t bytes  = 0;
	bool     on_gpu = false;
	// KYTY_DBG_WRITEBACK_DIFF: pages compared before/after the download, how many came back identical
	// (the GPU had not changed them), total bytes that differed, and the last GPU writer of the page.
	uint64_t    compared  = 0;
	uint64_t    unchanged = 0;
	uint64_t    diff_bytes = 0;
	const char* writer     = "";
	uint64_t    writer_hash = 0;
};
struct WriteBackDiff {
	bool        valid      = false;
	uint64_t    diff_bytes = 0;
	const char* writer     = "unknown";
	uint64_t    writer_hash = 0;
};

static bool WriteBackDiffEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_DBG_WRITEBACK_DIFF");
		return value != nullptr && value[0] == '1';
	}();
	return enabled;
}
static std::mutex                                g_writeback_mutex;
static std::unordered_map<uint64_t, WriteBackStat> g_writeback;

static void WriteBackRecord(uint64_t rip, bool on_gpu, uint64_t vaddr, uint64_t size, uint64_t bytes,
                            uint64_t ns, const WriteBackDiff& diff = {}) {
	std::scoped_lock lock {g_writeback_mutex};
	const uint64_t   key = rip != 0 ? rip
	                                : (uint64_t {1} << 63u) | (on_gpu ? uint64_t {1} << 62u : 0u) |
	                                      (size & ((uint64_t {1} << 62u) - 1u));
	auto& stat = g_writeback[key];
	stat.rip    = rip;
	stat.on_gpu = on_gpu;
	stat.size   = size;
	stat.count++;
	stat.ns += ns;
	stat.bytes += bytes;
	stat.vaddr = vaddr;
	if (diff.valid) {
		stat.compared++;
		stat.unchanged += diff.diff_bytes == 0 ? 1 : 0;
		stat.diff_bytes += diff.diff_bytes;
		stat.writer      = diff.writer;
		stat.writer_hash = diff.writer_hash;
	}
	static auto last = std::chrono::steady_clock::now();
	const auto  now  = std::chrono::steady_clock::now();
	if (now - last < std::chrono::seconds(5)) {
		return;
	}
	last = now;
	std::vector<std::pair<uint64_t, WriteBackStat>> top(g_writeback.begin(), g_writeback.end());
	std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
	for (size_t i = 0; i < top.size() && i < 12; i++) {
		const auto& stat = top[i].second;
		char rip[32];
		if (const char* name = WriteTagName(stat.rip)) {
			std::snprintf(rip, sizeof(rip), "%s", name);
		} else {
			std::snprintf(rip, sizeof(rip), "0x%016" PRIx64, stat.rip);
		}
		std::printf("NHL27WRITEBACK: rip=%s thread=%s size=0x%" PRIx64 " count=%" PRIu64
		            " ms=%.1f downloaded_KiB=%.1f last_vaddr=0x%016" PRIx64
		            " compared=%" PRIu64 " unchanged=%" PRIu64 " diff_bytes=%" PRIu64 " writer=%s:%016" PRIx64 "\n",
		            rip, stat.on_gpu ? "gpu" : "guest", stat.size, stat.count,
		            static_cast<double>(stat.ns) / 1e6, static_cast<double>(stat.bytes) / 1024.0, stat.vaddr,
		            stat.compared, stat.unchanged, stat.diff_bytes, stat.writer, stat.writer_hash);
	}
	std::fflush(stdout);
}

void BufferCache::NoteDirtyRead(uint64_t vaddr, uint64_t size) {
	if (!Common::Experiments::Enabled(Common::Experiments::EarlySubmitWriters)) {
		return;
	}
	constexpr size_t MaxWatched = 64;
	for (const auto& [address, bytes]: m_watched_writes) {
		if (address <= vaddr && vaddr + size <= address + bytes) {
			return;
		}
	}
	if (m_watched_writes.size() < MaxWatched) {
		m_watched_writes.emplace_back(vaddr, size);
	} else {
		m_watched_writes[m_watched_next] = {vaddr, size};
		m_watched_next                   = (m_watched_next + 1) % MaxWatched;
	}
}

void BufferCache::ReadMemory(uint64_t vaddr, uint64_t size, bool is_write, ReadCaller caller) {
	if (!GuestGpu::IsGpuThread() && CommandScheduler::InDeferredOperation()) {
		EXIT("unsupported buffer readback from an asynchronous GPU completion, "
		     "addr=0x%016" PRIx64 " size=0x%016" PRIx64 "\n",
		     vaddr, size);
	}
	FrameBreakdown::FaultTimer fault_readmem_timer(FrameBreakdown::g_fault_cost.readmem_ns);
	const Common::HitchWhy::Span hitch_span(Common::HitchWhy::Cause::Read);
	// The pipelined command processor counts as the GPU: its faults (PM4 and register data next to
	// GPU-written bytes) are served after the operations it emitted, and the sync download waits
	// only for the writer's submission (KYTY_READBACK_QUEUE). The asynchronous guest-read path
	// below would wait for every queued GPU operation instead: 34% of its time in a match, and
	// -10% fps in an in-match A/B (8 rounds).
	const bool     on_gpu  = GuestGpu::IsGpuThread() || GuestGpu::IsCommandProcessorThread();
	const uint32_t origin  = GuestGpu::IsGpuThread() ? 0u : GuestGpu::IsCommandProcessorThread() ? 1u : 2u;
	const uint64_t tid   = static_cast<uint64_t>(std::hash<std::thread::id> {}(std::this_thread::get_id()));
	// Experiment AsyncGuestReads: a guest thread's read is queued and submitted by the GPU
	// thread, which then goes on recording; the guest thread waits for the copy itself.
	uint64_t       async_tick = 0;
	std::shared_ptr<SplitRead> split_read;
	const uint64_t fault_rip = on_gpu ? static_cast<uint64_t>(g_write_tag)
	                                : g_fault_rip != 0 ? g_fault_rip : static_cast<uint64_t>(WriteTag::Count);
	const bool     split       = PerfStatsEnabled() && !on_gpu;
	const uint64_t split_start = split ? FrameBreakdown::NowNs() : 0;
	RdSplitTrace   trace;
	// A guest thread's download whose writer the GPU has not finished comes back with the writer's
	// tick instead: the guest thread waits for it here while the execution thread goes on, then
	// asks again (AbPending3: the execution thread waits). Waits for unfinished writers were 7 ms
	// each, 4% of the execution thread in play.
	for (uint32_t attempt = 0;; ++attempt) {
		uint64_t       retry_tick = 0;
		const uint64_t split_sent = split ? FrameBreakdown::NowNs() : 0;
		m_scheduler.Context().GetGpu().SendUrgentCommandSync([this, vaddr, size, is_write, caller, on_gpu, tid,
		                                                      fault_rip, origin, &async_tick, &split_read, attempt, &retry_tick,
		                                                      split, &trace] {
			const RdSplitLeave split_leave {split ? &trace.left : nullptr};
			trace.entered = split ? FrameBreakdown::NowNs() : 0;
			if (!on_gpu && attempt == 0 && ReadGroupEnabled()) {
				NoteGuestRead(vaddr & ~(TRACKER_PAGE_SIZE - 1));
			}
			if (!m_pending_guest_reads.empty()) {
				RdSplitSpan span(trace, RdFinish, split);
				FinishPendingGuestReads(vaddr, size);
			}
			if (is_write && !IsRegionRegistered(vaddr, size)) {
				return;
			}
			auto& buffer = m_slot_buffers[FindBuffer(vaddr, size)];
			const bool writer_done = buffer.last_write_tick == 0 || m_scheduler.IsFree(buffer.last_write_tick);
			if (split && attempt == 0) {
				trace.writer_done = writer_done;
				if (RdCensusEnabled()) {
					const auto page = vaddr & ~(TRACKER_PAGE_SIZE - 1);
					for (size_t n = 0; n < m_writer_log.size(); ++n) {
						const auto& rec = m_writer_log[(m_writer_head + m_writer_log.size() - 1 - n) % m_writer_log.size()];
						if (rec.begin < page + TRACKER_PAGE_SIZE && page < rec.end) {
							trace.writer = rec.hash;
							break;
						}
					}
				}
			}
			// KYTY_READBACK_WINDOW_KIB=<n> (upstream 1d5c8787 uses 512; default 0 = off): a read of
			// GPU-written bytes widens to the aligned n KiB window of its buffer, on the asynchronous guest
			// path and the synchronous one. GPU-written ranges come as many small scattered islands, so one
			// download takes the neighbours a later read would fault on. Only GPU-written bytes are copied
			// either way; the cost is waiting for more writers.
			uint64_t read_vaddr = vaddr;
			uint64_t read_size  = size;
			if (!is_write && ReadbackWindowBytes() != 0) {
				WidenReadback(buffer.CpuAddress(), buffer.Size(), ReadbackWindowBytes(),
				              m_gpu_modified_ranges.Intersects(vaddr, size), read_vaddr, read_size);
			}
			// Experiment AsyncReadDoneSync: a finished writer needs no place in the main queue; the
			// sync path below copies on the second queue while the main queue goes on.
			// Experiment AsyncReadback: the same copy, but this thread goes on and the guest thread waits.
			const bool done_sync  = writer_done && Common::Experiments::Enabled(Common::Experiments::AsyncReadDoneSync);
			const bool split_copy = done_sync && buffer.last_write_tick != 0 &&
			                        Common::Experiments::Enabled(Common::Experiments::AsyncReadback);
			if (!is_write && !on_gpu && Common::Experiments::Enabled(Common::Experiments::AsyncGuestReads) &&
			    (!done_sync || split_copy)) {
				// The download covers whole tracker pages; so does the pending record. The bytes it
				// carries are the GPU-written ones of those pages.
				const auto first = read_vaddr & ~(TRACKER_PAGE_SIZE - 1);
				const auto last  = (read_vaddr + read_size + TRACKER_PAGE_SIZE - 1) & ~(TRACKER_PAGE_SIZE - 1);
				std::vector<std::pair<uint64_t, uint64_t>> bytes;
				m_gpu_modified_ranges.ForEachInRange(first, last - first,
				                                     [&](uint64_t begin, uint64_t end) { bytes.emplace_back(begin, end); });
				// Shared queries stay conservative while downloads move bytes out of the ordinary
				// dirty ranges. Publish before DownloadBufferMemory removes those ranges.
				m_group_reads.clear();
				if (split_copy && ReadGroupEnabled() && !bytes.empty()) {
					PickGroupReads(buffer, first, last);
				}
				std::vector<PendingGuestRead> group;
				for (const auto page: m_group_reads) {
					PendingGuestRead other {page, TRACKER_PAGE_SIZE, 0, {}, nullptr};
					m_gpu_modified_ranges.ForEachInRange(
					    page, TRACKER_PAGE_SIZE, [&](uint64_t begin, uint64_t end) { other.bytes.emplace_back(begin, end); });
					group.push_back(std::move(other));
				}
				m_pending_guest_read_count.fetch_add(1 + group.size(), std::memory_order_release);
				{
					std::unique_lock ranges_lock(m_gpu_ranges_mutex);
					m_pending_read_ranges.Add(first, last - first);
					for (const auto& other: group) {
						m_pending_read_ranges.Add(other.vaddr, other.size);
					}
					PublishGpuRangesVersion();
				}
				const bool async_downloaded = [&] {
					RdSplitSpan span(trace, RdCopy, split);
					return DownloadBufferMemory<true>(buffer, read_vaddr, read_size, split_copy ? &split_read : nullptr);
				}();
				if (async_downloaded) {
					trace.downloaded = true;
					trace.bytes      = m_last_download_bytes;
					for (auto& other: group) {
						other.tick  = split_read != nullptr ? split_read->wait_tick : m_scheduler.CurrentTick();
						other.split = split_read;
						m_pending_guest_reads.push_back(std::move(other));
					}
					if (split_read != nullptr) {
						split_read->buffer_id = FindBuffer(vaddr, size);
						m_pending_guest_reads.push_back(
						    {first, last - first, split_read->wait_tick, std::move(bytes), split_read});
						m_split_count++;
						return;
					}
					async_tick       = m_scheduler.CurrentTick();
					m_pending_guest_reads.push_back({first, last - first, async_tick, std::move(bytes), nullptr});
					g_scheduler_flush_sites[2].fetch_add(1, std::memory_order_relaxed);
					{
						RdSplitSpan span(trace, RdFlush, split);
						m_scheduler.Flush();
					}
					Common::Timeline::Mark("async-guest-read", vaddr);
				} else {
					m_pending_guest_read_count.fetch_sub(1 + group.size(), std::memory_order_release);
					RebuildPendingReadRanges();
				}
				return;
			}

			const bool timed = PerfStatsEnabled();
			const auto start = timed ? std::chrono::steady_clock::now()
			                         : std::chrono::steady_clock::time_point {};
			const bool exact_dirty =
			    timed && caller == ReadCaller::Fault && !is_write && HasGpuDirtyBytes(vaddr, 1);
			// Experiment LazySharedWrites: a guest thread's store next to a few GPU-written bytes
			// (NHL 27 builds command buffers in pages a compute shader wrote 16 bytes of) need not wait
			// for that shader. The download is queued and merged later, keeping any bytes the CPU
			// changes meanwhile, which are newer.
			const bool lazy = is_write && !on_gpu &&
			                  Common::Experiments::Enabled(Common::Experiments::LazySharedWrites) &&
			                  LazySharedWriteRateOk() && LazySharedWriteEligible(vaddr, size);
			if (CpReadDebugEnabled()) {
				g_readback_origin = origin;
				g_readback_exact  = !is_write                          ? (HasGpuDirtyBytes(vaddr, size) ? 1u : 0u)
				                    : HasGpuDirtyBytes(vaddr, size)    ? 3u
				                    : !LazySharedWriteEligible(vaddr, size) ? 4u
				                                                       : 5u;
				g_readback_caller = static_cast<uint32_t>(caller);
				// A guest store over GPU-written bytes: the GPU-written ranges of its page (NHL27OWNW,
				// at most 24 lines per 5 s), to see whether the store would cover them all.
				if (is_write && !on_gpu && g_readback_exact == 3u) {
					static auto     window = std::chrono::steady_clock::now();
					static uint32_t lines  = 0;
					const auto      now    = std::chrono::steady_clock::now();
					if (now - window >= std::chrono::seconds(5)) {
						window = now;
						lines  = 0;
					}
					if (lines++ < 24) {
						const auto  page = vaddr & ~(TRACKER_PAGE_SIZE - 1);
						std::string ranges;
						uint64_t    bytes = 0;
						m_gpu_modified_ranges.ForEachInRange(page, TRACKER_PAGE_SIZE, [&](uint64_t start, uint64_t end) {
							bytes += end - start;
							if (ranges.size() < 160) {
								char text[48];
								std::snprintf(text, sizeof(text), " +0x%llx..0x%llx",
								              static_cast<unsigned long long>(start - page),
								              static_cast<unsigned long long>(end - page));
								ranges += text;
							}
						});
						std::printf("NHL27OWNW: vaddr=0x%016" PRIx64 " rip=0x%016" PRIx64 " page_gpu_bytes=%llu last_write=%llu "
						            "current=%llu ranges:%s\n",
						            vaddr, fault_rip, static_cast<unsigned long long>(bytes),
						            static_cast<unsigned long long>(buffer.last_write_tick),
						            static_cast<unsigned long long>(m_scheduler.CurrentTick()), ranges.c_str());
					}
				}
			}
			// Experiment WideWriteDownloads: NHL 27 fills whole GPU-written pages with memcpy-style
			// stores (vmovntdq/vmovdqa), each page one fault and one readback (~90 us). The GPU-written
			// bytes of the store's 64 KiB window (the window a CPU write fault releases) come down at
			// once, so the next pages of the fill fault only for CPU-write tracking.
			uint64_t download_vaddr = vaddr;
			uint64_t download_size  = size;
			if (is_write && !on_gpu && !lazy &&
			    Common::Experiments::Enabled(Common::Experiments::WideWriteDownloads)) {
				constexpr uint64_t Window = 16 * TRACKER_PAGE_SIZE;
				const auto begin = std::max(vaddr & ~(Window - 1), buffer.CpuAddress());
				const auto end   = std::min(m_write_streams.End(begin, (vaddr + size + Window - 1) & ~(Window - 1)),
				                            buffer.CpuAddress() + buffer.Size());
				if (begin <= vaddr && vaddr + size <= end) {
					download_vaddr = begin;
					download_size  = end - begin;
				}
			}
			if (!is_write && read_vaddr != vaddr) {
				download_vaddr = read_vaddr;
				download_size  = read_size;
			}
			if (!lazy && !on_gpu && attempt < 4 && buffer.last_write_tick != 0 &&
			    !Common::Experiments::Enabled(Common::Experiments::AbPending3) &&
			    !m_scheduler.IsFree(buffer.last_write_tick) &&
			    m_gpu_modified_ranges.Intersects(download_vaddr, download_size)) {
				if (buffer.last_write_tick >= m_scheduler.CurrentTick()) {
					// The writer is in the open command buffer.
					m_scheduler.Flush();
				}
				retry_tick = buffer.last_write_tick;
				return;
			}
			// KYTY_DBG_CP_READS: the GPU thread's own writes into pages the GPU wrote, whose downloads
			// wait for the writer (NHL27GPUWRITEWAIT, at most 200 lines): the write's tag, address
			// and how long it waited.
			const bool gpu_write_debug = CpReadDebugEnabled() && is_write && on_gpu && !lazy;
			const auto gpu_write_start = gpu_write_debug ? std::chrono::steady_clock::now()
			                                             : std::chrono::steady_clock::time_point {};
			const auto gpu_write_tick  = buffer.last_write_tick;
			const bool downloaded = [&] {
				RdSplitSpan span(trace, RdCopy, split);
				return lazy ? DownloadBufferMemory<true, true>(buffer, vaddr, size)
				            : DownloadBufferMemory<false>(buffer, download_vaddr, download_size);
			}();
			if (downloaded) {
				trace.downloaded = true;
				trace.bytes += m_last_download_bytes;
			}
			if (gpu_write_debug && downloaded) {
				const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
				                                                           gpu_write_start).count();
				static std::atomic<uint32_t> lines {0};
				if (ms >= 1.0 && lines.fetch_add(1, std::memory_order_relaxed) < 200) {
					const char* name = WriteTagName(fault_rip);
					std::printf("NHL27GPUWRITEWAIT: tag=%s vaddr=0x%016" PRIx64 " size=%" PRIu64 " downloaded=%" PRIu64
					            " writer_tick=%" PRIu64 " current=%" PRIu64 " ms=%.1f\n",
					            name != nullptr ? name : "?", vaddr, size, m_last_download_bytes, gpu_write_tick,
					            m_scheduler.CurrentTick(), ms);
					std::fflush(stdout);
				}
			}
			if (lazy) {
				Common::Timeline::Mark("lazy-shared-write", vaddr);
			}
			if (timed) {
				if (downloaded && !is_write) {
					const auto page = vaddr & ~(TRACKER_PAGE_SIZE - 1);
					auto&      stat = g_fault_pages[page];
					stat.via        = caller == ReadCaller::Fault        ? "fault"
					                  : caller == ReadCaller::ColorClear ? "clear"
					                                                     : "other";
					stat.count++;
					stat.bytes += m_last_download_bytes;
					stat.exact += exact_dirty ? 1 : 0;
					stat.tid        = tid;
					stat.gpu_thread = on_gpu;
					stat.pm4_op     = on_gpu ? g_perf.pm4_op.load(std::memory_order_relaxed) : 0;
					stat.ms += static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(
					               std::chrono::steady_clock::now() - start).count()) / 1e6;
					stat.writer = "unknown";
					stat.writer_hash = 0;
					for (size_t n = 0; n < m_writer_log.size(); ++n) {
						const auto& rec = m_writer_log[(m_writer_head + m_writer_log.size() - 1 - n) %
						                               m_writer_log.size()];
						if (rec.begin < page + TRACKER_PAGE_SIZE && page < rec.end) {
							stat.writer      = rec.kind;
							stat.writer_hash = rec.hash;
							break;
						}
					}
				}
				if (downloaded) {
					const auto bucket = is_write                         ? size_t {2}
					                    : caller == ReadCaller::ColorClear ? size_t {0}
					                    : caller == ReadCaller::Fault      ? size_t {1}
					                                                       : size_t {3};
					// Buckets: 0 color clear, 1 fault, 2 invalidate (CPU write), 3 other.
					const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
					                    std::chrono::steady_clock::now() - start)
					                    .count();
					FrameBreakdown::AddReadback(static_cast<uint64_t>(ns));
					if (is_write) {
											WriteBackRecord(fault_rip, on_gpu, vaddr, size, m_last_download_bytes, static_cast<uint64_t>(ns));
					}
					g_perf.waits[bucket].fetch_add(1, std::memory_order_relaxed);
					g_perf.wait_ns[bucket].fetch_add(static_cast<uint64_t>(ns),
					                                 std::memory_order_relaxed);
				}
				PerfMaybePrint();
			}
			if (downloaded && is_write && SharedWritesDebug()) {
				static uint32_t lines = 0;
				if (lines++ < 200) {
					const auto page = vaddr & ~(TRACKER_PAGE_SIZE - 1);
					const char* kind = "unknown";
					uint64_t    hash = 0, wbegin = 0, wend = 0;
					for (size_t n = 0; n < m_writer_log.size(); ++n) {
						const auto& rec = m_writer_log[(m_writer_head + m_writer_log.size() - 1 - n) %
						                               m_writer_log.size()];
						if (rec.begin < page + TRACKER_PAGE_SIZE && page < rec.end) {
							kind = rec.kind; hash = rec.hash; wbegin = rec.begin; wend = rec.end;
							break;
						}
					}
					std::printf("NHL27SHD: fault=0x%llx bytes=%llu buffer=0x%llx+0x%llx last_write=%llu "
					            "current=%llu writer=%s %016llx [0x%llx,0x%llx) tid=%llx\n",
					            static_cast<unsigned long long>(vaddr),
					            static_cast<unsigned long long>(m_last_download_bytes),
					            static_cast<unsigned long long>(buffer.CpuAddress()),
					            static_cast<unsigned long long>(buffer.Size()),
					            static_cast<unsigned long long>(buffer.last_write_tick),
					            static_cast<unsigned long long>(m_scheduler.CurrentTick()), kind,
					            static_cast<unsigned long long>(hash), static_cast<unsigned long long>(wbegin),
					            static_cast<unsigned long long>(wend), static_cast<unsigned long long>(tid));
				}
			}
			// A write hands its own pages from the GPU to the CPU in one critical section
			// (TakeGpuPagesForCpu, upstream PR 1412), also when nothing was downloaded. The rest of a
			// widened download window (WideWriteDownloads, KYTY_READBACK_WINDOW_KIB) is released here;
			// releasing the write's pages twice is harmless, the second release is the atomic one.
			if (downloaded && !(is_write && download_vaddr == vaddr && download_size == size)) {
				m_memory_tracker.UnmarkRegionAsGpuModified(download_vaddr, download_size);
			}
			if (is_write) {
				m_memory_tracker.TakeGpuPagesForCpu(vaddr, size);
			}
		});
		if (split) {
			trace.ns[RdHop] += trace.entered - split_sent;
			trace.ns[RdLambda] += trace.left - trace.entered;
			trace.ns[RdBack] += FrameBreakdown::NowNs() - trace.left;
		}
		if (retry_tick == 0) {
			break;
		}
		RdSplitSpan span(trace, RdRetry, split);
		const uint64_t wait_start = RetryWriterSubmit(retry_tick);
		RetryWriterWait(retry_tick, vaddr, attempt, wait_start);
	}
	if (async_tick != 0 || split_read != nullptr) {
		{
			RdSplitSpan span(trace, RdWait, split);
			if (split_read != nullptr) {
				CompleteSplitRead(*split_read);
			} else {
				AsyncReadWait(async_tick);
			}
		}
		const uint64_t split_sent = split ? FrameBreakdown::NowNs() : 0;
		m_scheduler.Context().GetGpu().SendUrgentCommandSync([this, vaddr, size, split, &trace] {
			const RdSplitLeave split_leave {split ? &trace.left : nullptr};
			trace.entered = split ? FrameBreakdown::NowNs() : 0;
			FinishPendingGuestReads(vaddr, size);
		});
		if (split) {
			trace.ns[RdHop2] += trace.entered - split_sent;
			trace.ns[RdPub] += trace.left - trace.entered;
			trace.ns[RdBack] += FrameBreakdown::NowNs() - trace.left;
		}
	}
	if (split) {
		const uint64_t split_ns = FrameBreakdown::NowNs() - split_start;
		RdSplitCommit(trace, is_write, split_ns);
		if (RdCensusEnabled()) {
			RdCensus(fault_rip, trace.writer, is_write, vaddr, trace.bytes, split_ns);
		}
	}
}

namespace {

// KYTY_READ_WAIT_ESCAPE_MS=<ms>: the writer-tick wait budget of RetryWriterWait (default 25,
// 0 = the v0.30.0 unbounded wait with no escape).
uint64_t ReadWaitEscapeNs() {
	static const uint64_t ns = [] {
		const char* value = std::getenv("KYTY_READ_WAIT_ESCAPE_MS");
		if (value == nullptr || value[0] == '\0') {
			return uint64_t {25} * 1000000u;
		}
		return static_cast<uint64_t>(std::min<unsigned long>(std::strtoul(value, nullptr, 10), 1000ul)) * 1000000u;
	}();
	return ns;
}

// NHL27RDWAIT: guest-thread read waits, always counted (a few relaxed adds per wait, and a
// wait is a blocking call). retry = waits for an unfinished GPU writer (submit = the part spent
// until the writer's command buffer was submitted); escape = the waits that outlived the budget,
// timed from the forced Flush to completion; async = waits for an async read's tick.
struct ReadWaitStats {
	std::atomic<uint64_t> retry_n {0};
	std::atomic<uint64_t> retry_ns {0};
	std::atomic<uint64_t> retry_max {0};
	std::atomic<uint64_t> submit_ns {0};
	std::atomic<uint64_t> escapes {0};
	std::atomic<uint64_t> escape_ns {0};
	std::atomic<uint64_t> escape_max {0};
	std::atomic<uint64_t> async_n {0};
	std::atomic<uint64_t> async_ns {0};
	std::atomic<uint64_t> async_max {0};
};
ReadWaitStats g_read_wait;

void ReadWaitMax(std::atomic<uint64_t>& slot, uint64_t value) {
	uint64_t seen = slot.load(std::memory_order_relaxed);
	while (seen < value && !slot.compare_exchange_weak(seen, value, std::memory_order_relaxed)) {
	}
}

} // namespace

// A guest read gated on an unfinished GPU writer (duy64 e5afd69c). The retry gate flushed the
// writer if it was in the open command buffer, so the tick is submitted or about to be. In a
// low-fps feedback loop the writer wait stretched to ~500 ms while the pipeline sat idle (reads
// wait for ticks, ticks wait for game progress, and the game threads are the ones waiting): the
// ordinary download path force-submits the open command buffer on every read, the direct-read
// path does not. So a wait that outlives the budget sends one Flush on the execution thread,
// through the same urgent-command route and the same call the retry gate makes, then waits as
// before. No locks are held here and the gate only fires for !on_gpu callers, so the waiting
// thread is never the execution thread and the Flush cannot wait on it. The read is never
// skipped; a writer that completes within the budget behaves as before.
//
// ReadMemory calls RetryWriterSubmit and RetryWriterWait where v0.30.0 called WaitSubmitted and
// Wait: two out-of-line calls that may throw, as before, so ReadMemory's control flow (and its PGO
// profile, which hashes the CFG after early inlining) stays the same. Keep both noinline and not
// noexcept for that reason.
[[gnu::noinline]] uint64_t BufferCache::RetryWriterSubmit(uint64_t retry_tick) {
	const uint64_t start = FrameBreakdown::NowNs();
	m_scheduler.WaitSubmitted(retry_tick);
	g_read_wait.submit_ns.fetch_add(FrameBreakdown::NowNs() - start, std::memory_order_relaxed);
	return start;
}

[[gnu::noinline]] void BufferCache::RetryWriterWait(uint64_t retry_tick, uint64_t vaddr, uint32_t attempt,
                                                    uint64_t start) {
	auto&          master    = m_scheduler.GetMasterSemaphore();
	const uint64_t budget    = ReadWaitEscapeNs();
	if (budget == 0) {
		master.Wait(retry_tick);
	} else if (!master.WaitFor(retry_tick, budget)) {
		static std::atomic<uint32_t> escape_lines {0};
		if (escape_lines.fetch_add(1, std::memory_order_relaxed) < 200) {
			std::printf("NHL27RDESCAPE: vaddr=0x%016" PRIx64 " tick=%" PRIu64 " current=%" PRIu64
			            " gpu=%" PRIu64 " attempt=%u budget_ms=%" PRIu64 "\n",
			            vaddr, retry_tick, m_scheduler.CurrentTick(), master.KnownGpuTick(), attempt,
			            budget / 1000000u);
			std::fflush(stdout);
		}
		const uint64_t escape_start = FrameBreakdown::NowNs();
		m_scheduler.Context().GetGpu().SendUrgentCommandSync([this] { m_scheduler.Flush(); });
		m_scheduler.WaitSubmitted(retry_tick);
		master.Wait(retry_tick);
		const uint64_t after = FrameBreakdown::NowNs() - escape_start;
		g_read_wait.escapes.fetch_add(1, std::memory_order_relaxed);
		g_read_wait.escape_ns.fetch_add(after, std::memory_order_relaxed);
		ReadWaitMax(g_read_wait.escape_max, after);
	}
	const uint64_t total = FrameBreakdown::NowNs() - start;
	g_read_wait.retry_n.fetch_add(1, std::memory_order_relaxed);
	g_read_wait.retry_ns.fetch_add(total, std::memory_order_relaxed);
	ReadWaitMax(g_read_wait.retry_max, total);
}

// Out of line for the same reason as RetryWriterWait (it stands where WaitPriorityOperations was).
[[gnu::noinline]] void BufferCache::AsyncReadWait(uint64_t async_tick) {
	const uint64_t start = FrameBreakdown::NowNs();
	m_scheduler.WaitPriorityOperations(async_tick);
	const uint64_t ns = FrameBreakdown::NowNs() - start;
	g_read_wait.async_n.fetch_add(1, std::memory_order_relaxed);
	g_read_wait.async_ns.fetch_add(ns, std::memory_order_relaxed);
	ReadWaitMax(g_read_wait.async_max, ns);
}

void BufferCachePrintReadWaits() {
	auto take_ms = [](std::atomic<uint64_t>& slot) {
		return static_cast<double>(slot.exchange(0, std::memory_order_relaxed)) / 1e6;
	};
	auto take = [](std::atomic<uint64_t>& slot) {
		return static_cast<unsigned long long>(slot.exchange(0, std::memory_order_relaxed));
	};
	auto& s = g_read_wait;
	const auto retry_n   = take(s.retry_n);
	const auto retry_ms  = take_ms(s.retry_ns);
	const auto retry_max = take_ms(s.retry_max);
	const auto submit_ms = take_ms(s.submit_ns);
	const auto escapes   = take(s.escapes);
	const auto escape_ms = take_ms(s.escape_ns);
	const auto escape_mx = take_ms(s.escape_max);
	const auto async_n   = take(s.async_n);
	const auto async_ms  = take_ms(s.async_ns);
	const auto async_max = take_ms(s.async_max);
	std::printf("NHL27RDWAIT: retry_n=%llu retry_ms=%.1f retry_max_ms=%.1f submit_ms=%.1f escapes=%llu "
	            "escape_after_ms=%.1f escape_after_max_ms=%.1f async_n=%llu async_ms=%.1f async_max_ms=%.1f "
	            "budget_ms=%llu split_n=%llu split_draw_ms=%.1f\n",
	            retry_n, retry_ms, retry_max, submit_ms, escapes, escape_ms, escape_mx, async_n, async_ms, async_max,
	            static_cast<unsigned long long>(ReadWaitEscapeNs() / 1000000u), take(g_split_reads),
	            take_ms(g_split_gpu_wait_ns));
	// NHL27EVFLAG rides on this 5 s call (it prints every 30 s), so the per-frame caller stays as it is.
	Libs::LibKernel::EventFlag::PrintEventFlagStats();
}

BufferId BufferCache::FindBuffer(uint64_t vaddr, uint64_t size) {
	if (vaddr == 0) {
		return NULL_BUFFER_ID;
	}
	if (!GuestRange {vaddr, size}.Valid()) {
		EXIT("BufferCache: invalid buffer discovery request\n");
	}
	const auto* owner = m_page_table.Find(vaddr >> PageTable::kPageBits);
	if (owner != nullptr && *owner) {
		auto& buffer = m_slot_buffers[*owner];
		if (buffer.IsInBounds(vaddr, size)) {
			return *owner;
		}
	}
	return CreateBuffer(vaddr, size);
}

// KYTY_KEEP_ADDRESS_READS=0 (test switch): the collector ages these buffers like all others.
[[gnu::noinline]] static bool KeepsAddressReads() {
	static const bool on = [] {
		const char* value = std::getenv("KYTY_KEEP_ADDRESS_READS");
		return value == nullptr || value[0] != '0';
	}();
	return on;
}

// A read by address goes through the page table and touches no buffer. Without this the collector
// removes buffers in constant use, and shaders read zero until the fault handler brings them back.
// Port of yotei-port 03cd14ed and 2434cfd4; AnyKyty (Jan Slegl) found the same fault.
void BufferCache::KeepForAddressReads(uint64_t vaddr, uint64_t size) {
	const auto id = FindBuffer(vaddr, size);
	if (id == NULL_BUFFER_ID || !KeepsAddressReads()) {
		return; // The null buffer has no place in the LRU list.
	}
	auto& buffer           = m_slot_buffers[id];
	buffer.read_by_address = true;
	TouchBuffer(buffer);
}

void BufferCache::ForgetAddressReads(uint64_t vaddr, uint64_t size) {
	for (auto it = m_buffers.lower_bound(vaddr); it != m_buffers.end() && it->first < vaddr + size;
	     ++it) {
		auto& buffer = m_slot_buffers[it->second];
		if (buffer.CpuAddress() + buffer.Size() <= vaddr + size) {
			buffer.read_by_address = false;
		}
	}
}

BufferCache::OverlapResult BufferCache::ResolveOverlaps(uint64_t vaddr, uint64_t size) {
	static constexpr int      StreamLeapThreshold = 16;
	static constexpr uint64_t StreamLeapSize      = CACHING_PAGESIZE * 128;

	auto       begin      = vaddr;
	auto       end        = vaddr + size;
	const auto find_first = [&](uint64_t address) {
		auto first = m_buffers.lower_bound(address);
		if (first != m_buffers.begin()) {
			const auto  previous = std::prev(first);
			const auto& buffer   = m_slot_buffers[previous->second];
			if (buffer.CpuAddress() + buffer.Size() > address) {
				first = previous;
			}
		}
		return first;
	};
	auto first           = find_first(begin);
	auto last            = first;
	int  stream_score    = 0;
	bool has_stream_leap = false;
	for (; last != m_buffers.end() && last->first < end; ++last) {
		const auto& buffer        = m_slot_buffers[last->second];
		const auto  buffer_begin  = buffer.CpuAddress();
		const auto  buffer_end    = buffer_begin + buffer.Size();
		const bool  expands_left  = buffer_begin < begin;
		const bool  expands_right = buffer_end > end;
		begin                     = std::min(begin, buffer_begin);
		end                       = std::max(end, buffer_end);
		if (!has_stream_leap && (stream_score += buffer.StreamScore()) > StreamLeapThreshold) {
			has_stream_leap = true;
			// Reserve space in the incoming stream's direction of growth.
			// The old buffer extending left of the request predicts growth to the right, and vice versa.
			if (expands_left) {
				end += std::min(StreamLeapSize, (vaddr < LOWER_ADDRESS_SIZE ? LOWER_ADDRESS_SIZE
				                                       : LibKernel::Memory::kExtendedMemoryBase +
				                                             LibKernel::Memory::kExtendedMemorySize) - end);
			}
			if (expands_right) {
				const auto minimum = vaddr < LOWER_ADDRESS_SIZE
				                         ? CACHING_PAGESIZE * 2
				                         : LibKernel::Memory::kExtendedMemoryBase;
				if (begin > minimum) {
					begin -= std::min(StreamLeapSize, begin - minimum);
				}
				first = find_first(begin);
				begin = std::min(begin, first->first);
			}
		}
	}
	return {first, last, begin, end, has_stream_leap};
}

void BufferCache::JoinOverlap(BufferId new_id, BufferId overlap_id, bool accumulate_stream_score) {
	auto& new_buffer = m_slot_buffers[new_id];
	auto& overlap    = m_slot_buffers[overlap_id];
	if (accumulate_stream_score) {
		new_buffer.IncreaseStreamScore(overlap.StreamScore() + 1);
	}
	new_buffer.read_by_address |= overlap.read_by_address;
	new_buffer.CopyFrom(m_scheduler.Current(), overlap, 0,
	                    overlap.CpuAddress() - new_buffer.CpuAddress(), overlap.Size());
	if (IsRegionGpuModified(overlap.CpuAddress(), overlap.Size())) {
		// The GPU-written bytes exist in the new buffer only once this copy runs: a download must
		// wait for the current command buffer, not for the old buffer's writers.
		new_buffer.last_write_tick = m_scheduler.CurrentTick();
		RangeTicks::Note(overlap.CpuAddress(), overlap.Size(), m_scheduler.CurrentTick());
	}
	DeleteBuffer(overlap_id);
}

BufferMemoryStats BufferCacheMemoryStats() {
	BufferMemoryStats stats;
	stats.buffers = g_mem_buffers.load(std::memory_order_relaxed);
	stats.bytes   = g_mem_bytes.load(std::memory_order_relaxed);
	stats.largest = g_mem_largest.exchange(0, std::memory_order_relaxed);
	stats.retries = g_mem_retries.load(std::memory_order_relaxed);
	return stats;
}

BufferId BufferCache::CreateBuffer(uint64_t vaddr, uint64_t size) {
	EXIT_IF(m_scheduler.Current().IsInvalid());
	const auto end = Common::AlignUp(vaddr + size, CACHING_PAGESIZE);
	vaddr = Common::AlignDown(vaddr, CACHING_PAGESIZE);
	size               = end - vaddr;
	auto overlap = ResolveOverlaps(vaddr, size);
	PerfCount(PerfEvent::BufferCreate);
	if (PerfStatsEnabled()) {
		g_perf.created_bytes.fetch_add(overlap.end - overlap.begin, std::memory_order_relaxed);
	}
	FrameBreakdown::Add(FrameBreakdown::g_counters.port_buffer_creates);

	const auto insert = [&] {
		Buffer::AllowSoftFailure(true);
		const auto new_id = m_slot_buffers.insert(
		    m_graphics, m_scheduler, MemoryUsage::DeviceLocal, overlap.begin,
		    AllFlags | vk::BufferUsageFlagBits::eShaderDeviceAddress, overlap.end - overlap.begin);
		Buffer::AllowSoftFailure(false);
		return new_id;
	};
	auto id = insert();
	if (m_slot_buffers[id].Failed()) {
		// Out of video memory (RC5 4K crash, 2026-11-10: a 468 MB buffer failed with 10.8 of
		// 15.9 GB used). Buffers merged away in earlier command buffers are still waiting for
		// their deferred erase: wait for the work already submitted (not the current command
		// buffer, whose resources may be bound right now), run the finished deferred operations
		// and try once more. The overlap is resolved again because those operations may have
		// changed the cache.
		m_slot_buffers.erase(id);
		g_mem_retries.fetch_add(1, std::memory_order_relaxed);
		printf("BufferCache: buffer of %" PRIu64 " bytes at 0x%016" PRIx64
		       " failed, freeing finished work and retrying (buffers=%" PRIu64 ", bytes=%" PRIu64
		       ")\n",
		       overlap.end - overlap.begin, overlap.begin,
		       g_mem_buffers.load(std::memory_order_relaxed),
		       g_mem_bytes.load(std::memory_order_relaxed));
		const auto used_before = m_graphics.GetDeviceMemoryUsage();
		if (!CommandScheduler::InDeferredOperation() && m_scheduler.CurrentTick() > 0) {
			m_scheduler.Wait(m_scheduler.CurrentTick() - 1);
			m_scheduler.PopPendingOperations();
		}
		m_graphics.ReleaseRecycledImages();
		overlap = ResolveOverlaps(vaddr, size);
		id      = insert();
		const bool failed = m_slot_buffers[id].Failed();
		printf("BufferCache: retry after freeing finished work %s (vram_used_mb %" PRIu64
		       " -> %" PRIu64 ", size %" PRIu64 ")\n",
		       failed ? "failed" : "succeeded", used_before >> 20u,
		       m_graphics.GetDeviceMemoryUsage() >> 20u, overlap.end - overlap.begin);
		fflush(stdout);
		EXIT_IF(failed);
	}
	const auto& buffer = m_slot_buffers[id];
	NoteBufferCreated(buffer.Size());
	BigBufferLog("create", overlap.begin, buffer.Size(), m_writer_kind);
	SetVulkanObjectNameF(m_graphics.device, buffer.Handle(),
	                     "Kyty.GameBuffer[guest=0x{:016x} size=0x{:x}]", overlap.begin,
	                     overlap.end - overlap.begin);
	for (auto it = overlap.first; it != overlap.last;) {
		const auto old_id = (it++)->second;
		JoinOverlap(id, old_id, !overlap.has_stream_leap);
	}
	Register(id);
	return id;
}

bool BufferCache::SynchronizeBuffer(Buffer& buffer, uint64_t vaddr, uint64_t size, bool is_written,
                                    ImageId image) {
	// KYTY_UPLOAD_DEFER_PROTECT (default on since the v0.55 A0-A3 laps, =0 turns it off; port of pengui07 71a468ac): as for BDA
	// (SynchronizeBuffersInRangesBefore()), the pages this upload watches again are protected by the
	// host copy thread, before the upload's copies, which it makes as well (coherent staging only).
	// Only when no outer scope defers already. pengui07: protect calls 1.9 -> 0.6 % of the
	// execution thread in play.
	static const bool defer_protect = [] {
		const char* value = std::getenv("KYTY_UPLOAD_DEFER_PROTECT");
		return value == nullptr || value[0] != '0';
	}();
	std::optional<PageManager::DeferredProtectionScope> deferred;
	if (defer_protect) {
		if (auto* const host_copies = m_scheduler.HostCopies(); host_copies != nullptr &&
		    !PageManager::DeferringProtection() && m_staging_buffer.IsCoherent() && GuestGpu::IsGpuThread()) {
			deferred.emplace(host_copies);
		}
	}
	std::vector<vk::BufferCopy> copies;
	uint64_t                    total_size = 0;
	vk::Buffer                  source;
	// NHL27BUFFERS2 (KYTY_PERF_STATS): [0] = rebind lookup scope, [1] = PrepareBda scope.
	const bool bon = FrameBreakdown::BufOn();
	const int  bi  = bon ? FrameBreakdown::g_buf_scope - 1 : 0;
	auto&      bs  = FrameBreakdown::g_buf;
	if (bon) {
		bs.sb_calls[bi].fetch_add(1, std::memory_order_relaxed);
	}
	FrameBreakdown::Timer walk_timer(bs.sb_walk_ns[bi], bon);
	m_memory_tracker.ForEachUploadRange(
	    vaddr, size, is_written,
	    [&](uint64_t address, uint64_t bytes) noexcept {
		    copies.emplace_back(total_size, buffer.Offset(address), bytes);
		    total_size += bytes;
		    FrameBreakdown::BdaBatchNoteUpload(address, bytes);
	    },
	    [&]() noexcept {
		    FrameBreakdown::Timer stage_timer(bs.sb_stage_ns[bi], bon);
		    source = UploadCopies(buffer, copies, total_size);
	    });
	walk_timer.Stop();
	if (source) {
		PerfCount(PerfEvent::BufferUpload);
		FrameBreakdown::Add(FrameBreakdown::g_counters.sync_uploads);
		FrameBreakdown::Add(FrameBreakdown::g_counters.sync_bytes, total_size);
		if (bon) {
			bs.sb_uploads[bi].fetch_add(1, std::memory_order_relaxed);
			bs.sb_bytes[bi].fetch_add(total_size, std::memory_order_relaxed);
		}
		if (m_upload_batching) {
			if (!image && AddToUploadBatch(buffer, source, copies, total_size)) {
				return false;
			}
			FlushUploadBatch();
		}
		auto& command = m_scheduler.Current();
		{
			FrameBreakdown::Timer end_timer(bs.sb_end_ns[bi], bon);
			command.EndRendering();
		}
		FrameBreakdown::Timer rec_timer(bs.sb_rec_ns[bi], bon);
		const auto native = command.Handle();
		vk::BufferMemoryBarrier before {};
		before.srcAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite |
		                       vk::AccessFlagBits::eTransferRead |
		                       vk::AccessFlagBits::eTransferWrite;
		before.dstAccessMask       = vk::AccessFlagBits::eTransferWrite;
		before.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		before.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		before.buffer              = buffer.Handle();
		before.offset              = 0;
		before.size                = buffer.Size();
		native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
		                       vk::PipelineStageFlagBits::eTransfer,
		                       vk::DependencyFlagBits::eByRegion, 0, nullptr, 1, &before, 0, nullptr);
		{
			const HostTiming timing(native, "h-sync", buffer.CpuAddress(), total_size);
			native.copyBuffer(source, buffer.Handle(), static_cast<uint32_t>(copies.size()),
			                  copies.data());
		}
		auto after          = before;
		after.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
		after.dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
		native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
		                       vk::PipelineStageFlagBits::eAllCommands,
		                       vk::DependencyFlagBits::eByRegion, 0, nullptr, 1, &after, 0, nullptr);
	}
	if (image) {
		deferred.reset(); // the image path keeps its own (not deferred) protections, as before
		FrameBreakdown::Timer image_timer(bs.sb_image_ns[bi], bon);
		return SynchronizeBufferFromImage(buffer, image);
	}
	return false;
}

bool BufferCache::AddToUploadBatch(const Buffer& buffer, vk::Buffer source,
                                   std::span<const vk::BufferCopy> copies, uint64_t total_size) {
	// The staging ring keeps the bytes of a batch only while the batch is small against the ring.
	constexpr uint64_t MaxBytes = 16u * 1024u * 1024u;
	if (total_size > MaxBytes) {
		return false;
	}
	bool overlap = m_upload_batch_bytes + total_size > MaxBytes;
	for (const auto& item: m_upload_batch) {
		if (overlap) {
			break;
		}
		if (item.target != buffer.Handle()) {
			continue;
		}
		for (const auto& old: std::span(m_upload_batch_copies).subspan(item.first, item.count)) {
			overlap = overlap || std::ranges::any_of(copies, [&](const vk::BufferCopy& copy) {
				return copy.dstOffset < old.dstOffset + old.size && old.dstOffset < copy.dstOffset + copy.size;
			});
		}
	}
	if (overlap) {
		FlushUploadBatch();
	}
	m_upload_batch.push_back({source, buffer.Handle(), static_cast<uint32_t>(m_upload_batch_copies.size()),
	                          static_cast<uint32_t>(copies.size())});
	m_upload_batch_copies.insert(m_upload_batch_copies.end(), copies.begin(), copies.end());
	m_upload_batch_bytes += total_size;
	return true;
}

void BufferCache::FlushUploadBatch() {
	if (m_upload_batch.empty()) {
		return;
	}
	auto& command = m_scheduler.Current();
	command.EndRendering();
	const auto          native = command.Handle();
	vk::MemoryBarrier   before {};
	before.srcAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite |
	                       vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite;
	before.dstAccessMask = vk::AccessFlagBits::eTransferWrite;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer, {}, 1,
	                       &before, 0, nullptr, 0, nullptr);
	{
		const HostTiming timing(native, "h-sync", 0, m_upload_batch_bytes);
		for (const auto& item: m_upload_batch) {
			native.copyBuffer(item.source, item.target, item.count, m_upload_batch_copies.data() + item.first);
		}
	}
	vk::MemoryBarrier after {};
	after.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
	after.dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eAllCommands, {}, 1,
	                       &after, 0, nullptr, 0, nullptr);
	m_upload_batch.clear();
	m_upload_batch_copies.clear();
	m_upload_batch_bytes = 0;
}

namespace {
// KYTY_DBG_UPLOAD_CENSUS=1: every 5 s the uploads of game buffers per 16 MB of guest memory, and how many of their bytes
// did not change since the last upload of the same page (whole pages, and lines of 64 bytes).
struct UploadCensus {
	struct Region {
		uint64_t bytes = 0, same_pages = 0, same_lines = 0, calls = 0;
	};
	static bool Enabled() {
		static const bool enabled = std::getenv("KYTY_DBG_UPLOAD_CENSUS") != nullptr;
		return enabled;
	}
	static void Note(uint64_t address, uint64_t size) {
		static std::unordered_map<uint64_t, std::vector<uint8_t>> pages;
		static std::unordered_map<uint64_t, Region>               regions;
		static auto                                               last = std::chrono::steady_clock::now();
		regions[address >> 24u].calls++;
		for (uint64_t at = address; at < address + size;) {
			const uint64_t end    = std::min(address + size, (at | 0xfffu) + 1u);
			const auto*    source = reinterpret_cast<const uint8_t*>(at);
			auto&          region = regions[at >> 24u];
			auto&          old    = pages[at >> 12u];
			const uint64_t offset = at & 0xfffu;
			region.bytes += end - at;
			if (old.empty()) {
				old.assign(4096, 0);
			} else {
				uint64_t same = 0;
				for (uint64_t i = 0; i < end - at; i += 64) {
					const uint64_t bytes = std::min<uint64_t>(64, end - at - i);
					same += std::memcmp(old.data() + offset + i, source + i, bytes) == 0 ? bytes : 0;
				}
				region.same_lines += same;
				region.same_pages += same == end - at ? same : 0;
			}
			std::memcpy(old.data() + offset, source, end - at);
			at = end;
		}
		const auto now = std::chrono::steady_clock::now();
		if (now - last < std::chrono::seconds(5)) {
			return;
		}
		last = now;
		std::vector<std::pair<uint64_t, Region>> rows(regions.begin(), regions.end());
		std::sort(rows.begin(), rows.end(), [](const auto& x, const auto& y) { return x.second.bytes > y.second.bytes; });
		Region all;
		for (const auto& [key, r]: rows) {
			all.bytes += r.bytes;
			all.same_pages += r.same_pages;
			all.same_lines += r.same_lines;
			all.calls += r.calls;
		}
		const auto print = [](const char* name, uint64_t key, const Region& r) {
			std::printf("NHL27UPLOADS: %s 0x%llx KiB=%llu same_pages=%llu same_lines=%llu calls=%llu\n", name,
			            static_cast<unsigned long long>(key << 24u), static_cast<unsigned long long>(r.bytes >> 10u),
			            static_cast<unsigned long long>(r.same_pages >> 10u),
			            static_cast<unsigned long long>(r.same_lines >> 10u), static_cast<unsigned long long>(r.calls));
		};
		print("all", 0, all);
		for (size_t i = 0; i < rows.size() && i < 12; i++) {
			print("at", rows[i].first, rows[i].second);
		}
		std::fflush(stdout);
		regions.clear();
	}
};
} // namespace

vk::Buffer BufferCache::UploadCopies(Buffer& buffer, std::span<vk::BufferCopy> copies,
                                     uint64_t total_size) {
	if (copies.empty()) {
		return nullptr;
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::BufferUploadBytes, total_size);
	if (UploadCensus::Enabled()) {
		for (const auto& copy: copies) {
			UploadCensus::Note(buffer.CpuAddress() + copy.dstOffset, copy.size);
		}
	}

	auto& ring = m_direct_staging && total_size <= m_direct_staging->Size() / 8 ? *m_direct_staging : m_staging_buffer;
	auto [mapped, base_offset] = ring.Map(total_size, 4);
	if (mapped != nullptr) {
		// The copies into coherent staging memory go to the host copy thread like the stream
		// buffer's (StreamGuestData); the submission waits for them.
		const bool async = ring.IsCoherent();
		for (auto& copy: copies) {
			const auto address = buffer.CpuAddress() + copy.dstOffset;
			if (async) {
				StreamGuestData(mapped + copy.srcOffset, address, copy.size, PageHeat::Enabled());
			} else {
				std::memcpy(mapped + copy.srcOffset, reinterpret_cast<const void*>(address), copy.size);
			}
			copy.srcOffset += base_offset;
		}
		ring.Commit();
		return ring.Handle();
	}

	auto temporary = std::make_unique<Buffer>(m_graphics, m_scheduler, MemoryUsage::Upload, 0,
	                                         vk::BufferUsageFlagBits::eTransferSrc, total_size);
	// Copies made here must come after the protections the host copy thread still applies.
	if (PageManager::DeferringProtection()) {
		m_scheduler.HostCopies()->Drain();
	}
	for (const auto& copy: copies) {
		const auto address = buffer.CpuAddress() + copy.dstOffset;
		std::memcpy(temporary->Mapped().data() + copy.srcOffset,
		            reinterpret_cast<const void*>(address), copy.size);
	}
	temporary->Flush(0, total_size);
	const auto handle = temporary->Handle();
	m_scheduler.DeferHostOperation([owner = std::move(temporary)]() mutable { owner.reset(); });
	return handle;
}

void BufferCache::StreamGuestData(uint8_t* destination, uint64_t vaddr, uint64_t size, bool learn) {
	// The execution thread hands larger copies to the host copy thread. It reads the backing
	// store, which holds the same bytes as the guest range and is never protected, so a copy that
	// runs after a later draw protected the range for GPU writes does not fault.
	constexpr uint64_t MinHostCopy = 256;
	auto*              copies      = m_scheduler.HostCopies();
	// Callers write coherent memory (the stream buffer, coherent staging).
	// While protection is deferred, every copy goes there too (after the protections queued
	// before it), or waits for them.
	const bool deferring = PageManager::DeferringProtection();
	if (copies != nullptr && (size >= MinHostCopy || deferring) && GuestGpu::IsGpuThread()) {
		if (const void* source = Libs::LibKernel::Memory::FindBackingPointer(vaddr, size)) {
			copies->Copy(destination, source, size, learn ? vaddr : 0);
			return;
		}
		// A range no single mapping holds: a page at a time (mappings hold whole pages), so the
		// copies still go to the copy thread instead of waiting for all of its work (in-play A/B:
		// draw 3.572 -> 3.342 us, dispatch 2.304 -> 2.231 us).
		if (deferring) {
			constexpr uint64_t Page = 0x1000;
			bool               all  = true;
			for (uint64_t at = vaddr; at < vaddr + size && all;) {
				const auto chunk = std::min((at & ~(Page - 1)) + Page, vaddr + size) - at;
				all              = Libs::LibKernel::Memory::FindBackingPointer(at, chunk) != nullptr;
				at += chunk;
			}
			if (all) {
				for (uint64_t at = vaddr; at < vaddr + size;) {
					const auto chunk = std::min((at & ~(Page - 1)) + Page, vaddr + size) - at;
					copies->Copy(destination + (at - vaddr), Libs::LibKernel::Memory::FindBackingPointer(at, chunk),
					             chunk, learn ? at : 0);
					at += chunk;
				}
				return;
			}
		}
	}
	if (deferring && copies != nullptr) {
		copies->Drain();
	}
	std::memcpy(destination, reinterpret_cast<const void*>(vaddr), size);
}

std::pair<Buffer*, uint64_t> BufferCache::ObtainBuffer(uint64_t vaddr, uint64_t size,
                                                       bool is_written, bool is_texel_buffer,
                                                       BufferId id) {
	auto& command = m_scheduler.Current();
	if (command.IsInvalid() || !GuestRange {vaddr, size}.Valid()) {
		EXIT("BufferCache: buffer request requires a recording command buffer\n");
	}

	FrameBreakdown::BdaBatchNoteUsed(vaddr, size);
	// NHL27BUFFERS2: counted only inside the RebindBuffers lookup scope.
	const bool bon = FrameBreakdown::BufOn() && FrameBreakdown::g_buf_scope == 1;
	auto&      bs  = FrameBreakdown::g_buf;
	if (bon) {
		bs.ob_calls.fetch_add(1, std::memory_order_relaxed);
		if (is_written) bs.ob_written.fetch_add(1, std::memory_order_relaxed);
	}
	// Draws bind the same read-only ranges over and over. While the range stays in the same
	// buffer and none of its pages became CPU dirty since a lookup found it clean (or uploaded
	// it), the lookup finds the same buffer and has nothing to upload. The epoch is read before
	// the dirty check: a page dirtied after it advances it.
	const bool  plain_read = !is_written && !is_texel_buffer;
	// Texel (formatted) reads too, while no image starts at the address: only such an image is
	// copied into the buffer (SynchronizeBufferFromImage), and they are most of the bindings.
	// The memo keeps the image registration version its answer was found at: asking the texture
	// cache (a lock and a hash lookup) on every bind was 3.6% of the execution thread.
	const bool  texel_candidate = !is_written && is_texel_buffer;
	bool        texel_read      = false;
	uint64_t    image_version   = 0;
	ObtainMemo* memo            = nullptr;
	uint64_t    cpu_epoch       = 0;
	if (plain_read || texel_candidate) {
		const auto hash = (vaddr ^ (size << 40u)) * 0x9e3779b97f4a7c15ull;
		memo            = &MemoEntry((*m_obtain_memo)[(hash >> 32u) % ObtainMemoSlots], vaddr, size);
		if (texel_candidate) {
			// Only registrations of images at addresses sharing the filter bit change the answer (the
			// version of every registration made the memo miss most texel binds).
			image_version = m_texture_cache.AddressBucketVersion(vaddr);
			texel_read    = (memo->vaddr == vaddr && memo->texel && memo->image_version == image_version) ||
			             !m_texture_cache.HasImageAt(vaddr);
		}
	}
	if (plain_read || texel_read) {
		cpu_epoch = CpuDirtyEpoch(vaddr, size);
		// The epochs move whenever the game writes other bytes of the 64 KiB blocks: a range with
		// no CPU-dirty page has nothing to upload either (about 4,000 synchronizations a frame in
		// play found nothing).
		if (memo->vaddr == vaddr && memo->size == size && memo->texel == texel_read &&
		    memo->buffer_epoch == m_buffer_set_epoch &&
		    (memo->cpu_epoch == cpu_epoch || !m_memory_tracker.IsRegionCpuModified(vaddr, size))) {
			memo->cpu_epoch = cpu_epoch;
			if (texel_read) memo->image_version = image_version;
			auto& buffer = m_slot_buffers[memo->id];
			TouchBuffer(buffer);
			return {&buffer, memo->offset};
		}
	}

	// A formatted read that starts at a GPU-written image gets a buffer over the whole image, so
	// SynchronizeBufferFromImage can download every level. A buffer over only the read misses the
	// levels past it: a read smaller than level 0 kept the stale guest bytes, and so did a later
	// read of the rest of the image (upstream PR 2193). The buffer is not grown over bytes past the
	// read that the GPU wrote as buffer data, which the download would overwrite. The image is
	// looked up once here, where SynchronizeBuffer used to look it up again.
	ImageId  image {};
	uint64_t end               = vaddr + size;
	bool     written_past_read = false;
	// texel_read already proved that no image starts at vaddr (HasImageAt, or a memo answer at
	// an unchanged registration version), and only such an image is found: skip the lookup.
	if (texel_candidate && !texel_read) {
		image = m_texture_cache.FindImageFromRange(vaddr, size);
	}
	if (image) {
		const auto image_end = [&] {
			std::scoped_lock lock {m_texture_cache.m_lock};
			const auto&      range = m_texture_cache.m_slot_images[image].info.data;
			// A stencil read resolves to its depth image, which starts elsewhere: no growth.
			return range.address == vaddr ? range.End() : end;
		}();
		if (image_end > end) {
			written_past_read = m_memory_tracker.IsRegionGpuModified(end, image_end - end);
			end               = written_past_read ? end : image_end;
		}
	}
	// The stream buffer copies guest bytes, which are stale under a GPU-written image.
	if (!is_written && size <= CACHING_PAGESIZE &&
	    !m_memory_tracker.IsRegionGpuModified(vaddr, size) &&
	    m_memory_tracker.IsRegionCpuModified(vaddr, size) && (!image || written_past_read)) {
		// Draws stream the same small buffers (frame and pass constants) again and again. Within
		// a draw window the guest cannot have written them since the last copy, so draws share it
		// while it is in the stream buffer and no work wrote cached buffers.
		const auto window = m_scheduler.Context().GetRenderExecutor().DrawWindow();
		auto& stream = (*m_stream_memo)[((vaddr ^ (size << 40u)) * 0x9e3779b97f4a7c15ull >> 32u) %
		                                StreamMemoSlots];
		if (stream.vaddr == vaddr && stream.size == size && stream.window == window &&
		    stream.lap == m_stream_buffer.Lap() &&
		    stream.write_generation == m_gpu_write_generation) {
			return {&m_stream_buffer, stream.offset};
		}
		const auto alignment = std::max<uint64_t>(
		    m_graphics.physical_device_properties.limits.minUniformBufferOffsetAlignment, 1);
		auto [mapped, offset] = m_stream_buffer.Map(size, alignment, false);
		if (mapped != nullptr) {
			if (m_stream_buffer.IsCoherent()) {
				StreamGuestData(mapped, vaddr, size);
			} else {
				std::memcpy(mapped, reinterpret_cast<const void*>(vaddr), size);
			}
			m_stream_buffer.Commit();
			if (bon) bs.ob_stream.fetch_add(1, std::memory_order_relaxed);
			stream = {.vaddr            = vaddr,
			          .size             = size,
			          .window           = window,
			          .lap              = m_stream_buffer.Lap(),
			          .write_generation = m_gpu_write_generation,
			          .offset           = offset};
			return {&m_stream_buffer, offset};
		}
	}

	if (IsBufferInvalid(id) || !m_slot_buffers[id].IsInBounds(vaddr, end - vaddr)) {
		FrameBreakdown::Timer find_timer(bs.ob_find_ns, bon);
		if (bon) bs.ob_find_calls.fetch_add(1, std::memory_order_relaxed);
		id = FindBuffer(vaddr, end - vaddr);
	}
	auto& buffer = m_slot_buffers[id];
	{
		FrameBreakdown::Timer touch_timer(bs.ob_touch_ns, bon);
		TouchBuffer(buffer);
	}
	bool synced_from_image = false;
	{
		FrameBreakdown::Timer sync_timer(bs.ob_sync_ns, bon);
		if (bon) bs.ob_syncs.fetch_add(1, std::memory_order_relaxed);
		synced_from_image = SynchronizeBuffer(buffer, vaddr, end - vaddr, is_written, image);
	}
	FrameBreakdown::Timer book_timer(bs.ob_book_ns, bon);
	if (plain_read || (texel_read && !synced_from_image)) {
		*memo = {.vaddr        = vaddr,
		         .size         = size,
		         .buffer_epoch = m_buffer_set_epoch,
		         .cpu_epoch    = cpu_epoch,
		         .offset       = buffer.Offset(vaddr),
		         .id           = id,
		         .texel        = texel_read,
		         .image_version = image_version};
	}
	if (is_written || is_texel_buffer) {
		// An image download writes the buffer up to the image end, past a grown read.
		DropGpuFills(vaddr, synced_from_image ? end - vaddr : size);
	}
	if (is_written) {
		buffer.last_write_tick = m_scheduler.CurrentTick();
		RangeTicks::Note(vaddr, size, buffer.last_write_tick);
		if (PerfStatsEnabled()) {
			LogGpuWrite(vaddr, size);
			RdSplitNoteWrite(buffer.last_write_tick, vaddr, size, false);
		}
		if (FrameDump::TraceEnabled()) {
			FrameDump::TraceWrite("buffer-write", vaddr, vaddr + size, m_writer_kind, m_writer_hash);
		}
		m_gpu_write_generation++;
		{
			std::unique_lock ranges_lock(m_gpu_ranges_mutex);
			m_gpu_modified_ranges.Add(vaddr, size);
			PublishGpuRangesVersion();
			PageWriteSeq::RaiseCurrent(vaddr, size);
		}
		if (m_split_count != 0) {
			CompleteSplitReadsBeforeWrite(vaddr, size);
		}
		++m_gpu_dirty_generation;
		if (!m_watched_writes.empty() && !m_submit_requested &&
		    Common::Experiments::Enabled(Common::Experiments::EarlySubmitWriters)) {
			for (const auto& [address, bytes]: m_watched_writes) {
				if (address < vaddr + size && vaddr < address + bytes) {
					m_submit_requested = true;
					break;
				}
			}
		}
		ForgetColorMetadataChecks(vaddr, size);
	}
	return {&buffer, buffer.Offset(vaddr)};
}

uint32_t BufferCache::MemoWaysUsed() noexcept {
	static const uint32_t ways = [] {
		const char* value = std::getenv("KYTY_OBTAIN_WAYS");
		return value != nullptr && value[0] == '1' ? 1u : static_cast<uint32_t>(MemoWays);
	}();
	return ways;
}

std::pair<Buffer*, uint64_t> BufferCache::ObtainBufferCached(uint64_t vaddr, uint64_t size,
                                                             bool is_written, bool is_texel_buffer,
                                                             BufferId id) {
	if (is_written || is_texel_buffer || !Common::RuntimeFlags::CurrentBit(Common::RuntimeFlags::kBitBufferFast)) {
		return ObtainBuffer(vaddr, size, is_written, is_texel_buffer, id);
	}
	// The slot comes from the high bits of the product: its low bits only depend on the low bits of
	// the address, and with 256-byte aligned ranges the old index (the low bits, 512 slots) used
	// one slot in sixteen.
	const auto slot =
	    static_cast<size_t>(((vaddr ^ (size << 40u)) * 0x9E3779B97F4A7C15ull) >> 32u) % kObtainCacheSize;
	auto&      entry = MemoEntry(m_obtain_cache[slot], vaddr, size);
	const auto cpu   = m_memory_tracker.CpuModificationGeneration();
	if (entry.vaddr == vaddr && entry.size == size && entry.registration == m_registration_generation &&
	    !IsBufferInvalid(entry.id) && m_slot_buffers[entry.id].IsInBounds(vaddr, size) &&
	    (entry.cpu_generation == cpu || !m_memory_tracker.IsRegionCpuModified(vaddr, size))) {
		// Registration unchanged: the buffer set, page table and offsets are the same. The range was
		// CPU-clean when stored and is still CPU-clean, so SynchronizeBuffer would upload nothing.
		entry.cpu_generation = cpu;
		FrameBreakdown::BdaBatchNoteUsed(vaddr, size);
		auto& buffer         = m_slot_buffers[entry.id];
		TouchBuffer(buffer);
		FrameBreakdown::VAdd(FrameBreakdown::g_counters.obtain_cache_hits);
		return {&buffer, entry.offset};
	}
	FrameBreakdown::VAdd(FrameBreakdown::g_counters.obtain_cache_misses);
	if (FrameBreakdown::Verbose()) {
		auto& c = FrameBreakdown::g_counters;
		FrameBreakdown::VAdd(entry.vaddr != vaddr || entry.size != size         ? c.obtain_miss_slot
		                     : entry.registration != m_registration_generation ? c.obtain_miss_registration
		                     : IsBufferInvalid(entry.id) || !m_slot_buffers[entry.id].IsInBounds(vaddr, size)
		                         ? c.obtain_miss_buffer
		                         : c.obtain_miss_cpu);
	}
	// Stamp before the lookup so a CPU write racing with it forces a recheck on the next hit.
	const auto registration = m_registration_generation;
	const auto result       = ObtainBuffer(vaddr, size, false, false, id);
	if (result.first != &m_stream_buffer && registration == m_registration_generation &&
	    !m_memory_tracker.IsRegionCpuModified(vaddr, size)) {
		const auto found = FindBuffer(vaddr, size);
		if (!IsBufferInvalid(found) && &m_slot_buffers[found] == result.first) {
			entry = {vaddr, size, registration, cpu, found, result.second};
		}
	} else if (FrameBreakdown::Verbose()) {
		auto& c = FrameBreakdown::g_counters;
		FrameBreakdown::VAdd(result.first == &m_stream_buffer             ? c.obtain_nostore_stream
		                     : registration != m_registration_generation ? c.obtain_nostore_registration
		                                                                 : c.obtain_nostore_cpu);
	}
	return result;
}

bool BufferCache::PlainReadHolds(Buffer& buffer, uint64_t vaddr, uint64_t size, uint64_t& cpu_generation,
                                 uint64_t registration) {
	if (&buffer == &m_stream_buffer || registration != m_registration_generation) {
		return false;
	}
	const auto cpu = m_memory_tracker.CpuModificationGeneration();
	if (cpu != cpu_generation && m_memory_tracker.IsRegionCpuModified(vaddr, size)) {
		return false;
	}
	cpu_generation = cpu;
	FrameBreakdown::BdaBatchNoteUsed(vaddr, size);
	TouchBuffer(buffer);
	return true;
}

bool BufferCache::WrittenBindHolds(Buffer& buffer, uint64_t vaddr, uint64_t size, uint64_t& ranges_version,
                                   uint64_t registration) {
	if (registration != m_registration_generation) {
		return false;
	}
	if (const auto version = GpuRangesVersion(); version != ranges_version) {
		// Other ranges change all the time (new written ranges, downloads): the range still holds
		// while it is wholly GPU-written, as its pages are then GPU-owned with nothing to upload.
		std::shared_lock ranges_lock(m_gpu_ranges_mutex);
		if (!m_gpu_modified_ranges.Contains(vaddr, size) || m_pending_read_ranges.Intersects(vaddr, size)) {
			return false;
		}
		ranges_version = version;
	}
	FrameBreakdown::BdaBatchNoteUsed(vaddr, size);
	TouchBuffer(buffer);
	// As ObtainBuffer for a written binding, after SynchronizeBuffer (which found the pages GPU-owned).
	DropGpuFills(vaddr, size);
	buffer.last_write_tick = m_scheduler.CurrentTick();
	if (PerfStatsEnabled()) {
		LogGpuWrite(vaddr, size);
	}
	if (FrameDump::TraceEnabled()) {
		FrameDump::TraceWrite("buffer-write", vaddr, vaddr + size, m_writer_kind, m_writer_hash);
	}
	m_gpu_write_generation++;
	PageWriteSeq::RaiseCurrent(vaddr, size);
	++m_gpu_dirty_generation;
	if (!m_watched_writes.empty() && !m_submit_requested &&
	    Common::Experiments::Enabled(Common::Experiments::EarlySubmitWriters)) {
		for (const auto& [address, bytes]: m_watched_writes) {
			if (address < vaddr + size && vaddr < address + bytes) {
				m_submit_requested = true;
				break;
			}
		}
	}
	return true;
}

bool BufferCache::TexelReadHolds(Buffer& buffer, uint64_t vaddr, uint64_t size, uint64_t& cpu_generation,
                                 uint64_t registration, uint64_t image_version) {
	return image_version == m_texture_cache.AddressBucketVersion(vaddr) &&
	       PlainReadHolds(buffer, vaddr, size, cpu_generation, registration);
}

bool BufferCache::TexelReadKeepable(uint64_t vaddr) {
	return !m_texture_cache.HasImageAt(vaddr);
}

uint64_t BufferCache::TexelImageVersion(uint64_t vaddr) const {
	return m_texture_cache.AddressBucketVersion(vaddr);
}

std::pair<Buffer*, uint64_t> BufferCache::ObtainBufferForImage(uint64_t vaddr, uint64_t size) {
	if (!GuestRange {vaddr, size}.Valid()) {
		EXIT("BufferCache: invalid image source\n");
	}
	const auto* owner = m_page_table.Find(vaddr >> PageTable::kPageBits);
	if (owner != nullptr && *owner) {
		auto& buffer = m_slot_buffers[*owner];
		if (buffer.IsInBounds(vaddr, size)) {
			TouchBuffer(buffer);
			(void)SynchronizeBuffer(buffer, vaddr, size, false, {});
			return {&buffer, buffer.Offset(vaddr)};
		}
	}
	if (IsRegionGpuModified(vaddr, size)) {
		return ObtainBuffer(vaddr, size, false, false);
	}

	return UploadMemory(m_graphics, m_scheduler, m_staging_buffer, size, 16,
	    vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eStorageBuffer,
	    [&](uint8_t* mapped, uint64_t) {
		if (!ReadImageBacking(vaddr, mapped, size)) {
			EXIT("BufferCache: failed to read mapped guest image backing\n");
		}
	});
}

void BufferCache::FillBuffer(uint64_t vaddr, uint64_t size, uint32_t value, bool is_gds) {
	m_gpu_write_generation++;
	if ((vaddr & 3u) != 0 || size == 0 || (size & 3u) != 0 || size > UINT64_MAX - vaddr) {
		EXIT("BufferCache: fill range must be dword aligned\n");
	}
	if (is_gds) {
		if (vaddr > m_gds_buffer.Size() || size > m_gds_buffer.Size() - vaddr) {
			EXIT("BufferCache: GDS fill range is out of bounds\n");
		}
		m_gds_buffer.Fill(vaddr, size, value);
		return;
	}
	if (vaddr == 0) {
		EXIT("BufferCache: invalid fill memory address\n");
	}
	ClearFillMeta(vaddr, size);
	if (!IsRegionGpuModified(vaddr, size)) {
		// Invalidate cached buffers and images for the whole range up front, as the write
		// faults would page by page, so the fill below does not fault on every tracked page.
		WriteTagScope tag(WriteTag::Fill);
		InvalidateMemory(vaddr, size);
		m_texture_cache.InvalidateMemory(vaddr, size);
		auto* destination = reinterpret_cast<uint32_t*>(vaddr);
		std::fill(destination, destination + size / sizeof(uint32_t), value);
		return;
	}

	m_texture_cache.PrepareBufferWrite(vaddr, size);
	SetWriterTag("fill", 0);
	auto [dst, dst_offset] = ObtainBuffer(vaddr, size, true, true);
	dst->Fill(dst_offset, size, value);
	// The GPU now holds one repeated dword here; color-clear decoding can use it without a download.
	RecordGpuFill(vaddr, size, value);
}

void BufferCache::CopyBuffer(uint64_t dst_vaddr, uint64_t src_vaddr, uint64_t size, bool dst_gds,
                             bool src_gds) {
	m_gpu_write_generation++;
	if (!dst_gds) {
		Libs::LibKernel::Memory::NoteHostWrite(dst_vaddr, size,
		                                       Libs::LibKernel::Memory::HostWriteSource::DmaCopy, nullptr);
	}
	const bool dst_memory = !dst_gds;
	const bool src_memory = !src_gds;
	if ((dst_memory && dst_vaddr == 0) || (src_memory && src_vaddr == 0) || size == 0 ||
	    ((dst_gds || src_gds) && ((dst_vaddr | src_vaddr | size) & 3u) != 0) ||
	    size > UINT64_MAX - dst_vaddr || size > UINT64_MAX - src_vaddr || (dst_gds && src_gds) ||
	    (dst_gds && (dst_vaddr > m_gds_buffer.Size() || size > m_gds_buffer.Size() - dst_vaddr)) ||
	    (src_gds && (src_vaddr > m_gds_buffer.Size() || size > m_gds_buffer.Size() - src_vaddr))) {
		EXIT("BufferCache: invalid copy range, src=0x%016" PRIx64 " dst=0x%016" PRIx64
		     " size=0x%016" PRIx64 " src_gds=%d dst_gds=%d\n",
		     src_vaddr, dst_vaddr, size, static_cast<int>(src_gds), static_cast<int>(dst_gds));
	}
	if (src_memory && dst_memory && !IsRegionGpuModified(dst_vaddr, size) &&
	    !IsRegionGpuModified(src_vaddr, size) && !m_texture_cache.FindImageFromRange(src_vaddr, size)) {
		std::memcpy(reinterpret_cast<void*>(dst_vaddr), reinterpret_cast<const void*>(src_vaddr),
		            size);
		return;
	}

	auto& command = m_scheduler.Current();
	SetWriterTag("copy", 0);
	if (dst_memory) {
		m_texture_cache.PrepareBufferWrite(dst_vaddr, size);
	}
	const auto src_id      = src_memory ? FindBuffer(src_vaddr, size) : BufferId {};
	const auto dst_id      = dst_memory ? FindBuffer(dst_vaddr, size) : BufferId {};
	auto [src, src_offset] = src_memory ? ObtainBuffer(src_vaddr, size, false, true, src_id)
	                                    : std::pair {&m_gds_buffer, src_vaddr};
	auto [dst, dst_offset] = dst_memory ? ObtainBuffer(dst_vaddr, size, true, true, dst_id)
	                                    : std::pair {&m_gds_buffer, dst_vaddr};
	dst->CopyFrom(command, *src, src_offset, dst_offset, size);
}

bool BufferCache::IsRegionRegistered(uint64_t vaddr, uint64_t size) {
	if (!GuestRange {vaddr, size}.Valid()) {
		EXIT("BufferCache: invalid registered-region query\n");
	}
	// Cached buffers are ordered and non-overlapping. The last buffer beginning before the query
	// end is therefore the only possible intersection.
	const auto candidate = m_buffers.lower_bound(vaddr + size);
	if (candidate == m_buffers.begin()) {
		return false;
	}
	const auto& [address, id] = *std::prev(candidate);
	return address + m_slot_buffers[id].Size() > vaddr;
}

void BufferCache::MarkColorMetadataChecked(uint64_t vaddr, uint64_t size, uint32_t keys) {
	for (uint32_t slot = 0; slot < m_checked_color_metadata.size(); slot++) {
		if ((keys & (1u << slot)) != 0) {
			m_checked_color_metadata[slot].Add(vaddr, size);
		}
	}
}

bool BufferCache::IsColorMetadataChecked(uint64_t vaddr, uint64_t size, uint32_t keys) const {
	for (uint32_t slot = 0; slot < m_checked_color_metadata.size(); slot++) {
		if ((keys & (1u << slot)) != 0 && !m_checked_color_metadata[slot].Contains(vaddr, size)) {
			return false;
		}
	}
	return true;
}

void BufferCache::ForgetColorMetadataChecks(uint64_t vaddr, uint64_t size) {
	for (auto& checked: m_checked_color_metadata) {
		checked.Subtract(vaddr, size);
	}
}

bool BufferCache::IsRegionGpuModified(uint64_t vaddr, uint64_t size) {
	return m_memory_tracker.IsRegionGpuModified(vaddr, size);
}

bool BufferCache::HasGpuDirtyBytes(uint64_t vaddr, uint64_t size) {
	// A pending guest read makes only the bytes it carries dirty: the execution thread's resource
	// checks on the other bytes of its pages read the backing instead of faulting and waiting for
	// that download (2.7% of the thread in a match).
	if (m_gpu_modified_ranges.Intersects(vaddr, size)) {
		return true;
	}
	if (m_pending_guest_reads.empty()) {
		return false;
	}
	return OverlapsPendingGuestBytes(vaddr, size);
}

bool BufferCache::HasGpuDirtyBytesShared(uint64_t vaddr, uint64_t size) const {
	// The resolve thread asks per page for each read log: while neither set changed, a page's
	// answer holds (written buffers are added again on every bind, which changes nothing).
	struct PageAnswer {
		uint64_t page    = ~uint64_t {0};
		uint64_t version = 0;
		bool     dirty   = false;
	};
	static thread_local std::array<PageAnswer, 64> answers {};
	const bool page_query = (vaddr & 0xfffu) == 0 && size == 0x1000 &&
	                        !Common::Experiments::Enabled(Common::Experiments::AbLegacy);
	if (page_query) {
		const auto& answer = answers[(vaddr >> 12u) & 63u];
		if (answer.page == vaddr && answer.version == m_gpu_ranges_version.load(std::memory_order_acquire)) {
			return answer.dirty;
		}
	}
	std::shared_lock ranges_lock(m_gpu_ranges_mutex);
	if (page_query) {
		auto& answer   = answers[(vaddr >> 12u) & 63u];
		answer.page    = vaddr;
		answer.version = m_gpu_modified_ranges.Version() + m_pending_read_ranges.Version();
		answer.dirty   = m_pending_read_ranges.Intersects(vaddr, size) || m_gpu_modified_ranges.Intersects(vaddr, size);
		return answer.dirty;
	}
	// Pending records are owned by the execution thread. Other threads see the pages of pending
	// asynchronous downloads as dirty until their bytes are in guest memory (AbLegacy: every range
	// while any download is pending).
	if (Common::Experiments::Enabled(Common::Experiments::AbLegacy)) {
		return m_pending_guest_read_count.load(std::memory_order_acquire) != 0 ||
		       m_gpu_modified_ranges.Intersects(vaddr, size);
	}
	return m_pending_read_ranges.Intersects(vaddr, size) || m_gpu_modified_ranges.Intersects(vaddr, size);
}

uint64_t BufferCache::GpuDirtyByteCount(uint64_t vaddr, uint64_t size) const {
	std::shared_lock ranges_lock(m_gpu_ranges_mutex);
	uint64_t         dirty = 0;
	m_gpu_modified_ranges.ForEachInRange(vaddr, size, [&](uint64_t start, uint64_t end) { dirty += end - start; });
	return dirty;
}

namespace {

// Experiment SpeculateDirtyReads bookkeeping, keyed by read address and size. Counts are totals
// since start.
struct SpecReadEntry {
	uint64_t vaddr       = 0;
	uint64_t size        = 0;
	uint32_t stable      = 0; // consecutive downloads that found the bytes unchanged
	uint64_t downloads   = 0;
	uint64_t changed     = 0;
	uint64_t speculated  = 0;
	uint64_t confirmed   = 0;
	uint64_t mispredicts = 0;
	uint64_t wait_ns     = 0;
	uint64_t context     = 0; // shader being materialized
	uint64_t exec_op     = 0;
	uint8_t  value[16] {};
	uint64_t stack[10] {};
	int      depth = 0;
};
std::mutex                                  g_spec_mutex;
std::unordered_map<uint64_t, SpecReadEntry> g_spec_reads;
std::chrono::steady_clock::time_point       g_spec_last_print {};
uint64_t                                    g_spec_miss_lines = 0;
constexpr uint32_t                          SpecStableNeeded  = 4;
constexpr uint64_t                          SpecMaxBytes      = 16;

uint64_t SpecKey(uint64_t vaddr, uint64_t size) {
	return vaddr ^ (size << 56u);
}

std::string SpecHex(const uint8_t* bytes, uint64_t size) {
	std::string text;
	char        digits[3] {};
	for (uint64_t i = 0; i < size; ++i) {
		std::snprintf(digits, sizeof(digits), "%02x", bytes[i]);
		text += digits;
	}
	return text;
}

// Caller holds g_spec_mutex. KYTY_PERF_STATS: the most-read addresses every 5 s (NHL27SPECREAD).
void SpecMaybePrint() {
	if (!PerfStatsEnabled()) {
		return;
	}
	const auto now = std::chrono::steady_clock::now();
	if (now - g_spec_last_print < std::chrono::seconds(5)) {
		return;
	}
	g_spec_last_print = now;
	std::vector<const SpecReadEntry*> top;
	top.reserve(g_spec_reads.size());
	for (const auto& entry: g_spec_reads) {
		top.push_back(&entry.second);
	}
	std::sort(top.begin(), top.end(), [](const SpecReadEntry* a, const SpecReadEntry* b) {
		return a->downloads + a->speculated > b->downloads + b->speculated;
	});
	for (size_t i = 0; i < top.size() && i < 6; ++i) {
		const auto& e = *top[i];
		std::string stack;
		for (int f = 0; f < e.depth; ++f) {
			char frame[24] {};
			std::snprintf(frame, sizeof(frame), "%s0x%" PRIx64, f == 0 ? "" : ",", e.stack[f]);
			stack += frame;
		}
		std::printf("NHL27SPECREAD: vaddr=0x%" PRIx64 " size=%" PRIu64 " value=%s downloads=%" PRIu64
		            " changed=%" PRIu64 " speculated=%" PRIu64 " confirmed=%" PRIu64 " mispredicts=%" PRIu64
		            " stable=%u wait_ms=%.1f shader=0x%016" PRIx64 " op=0x%" PRIx64 " stack=%s\n",
		            e.vaddr, e.size, SpecHex(e.value, e.size).c_str(), e.downloads, e.changed, e.speculated,
		            e.confirmed, e.mispredicts, e.stable, static_cast<double>(e.wait_ns) / 1e6, e.context,
		            e.exec_op, stack.c_str());
	}
	std::fflush(stdout);
}

} // namespace

void BufferCache::NoteDirtyRead(uint64_t vaddr, uint64_t size, bool changed, const void* value,
                                uint64_t wait_ns) {
	if (size == 0 || size > SpecMaxBytes || value == nullptr) {
		return;
	}
	std::scoped_lock lock(g_spec_mutex);
	auto&            e = g_spec_reads[SpecKey(vaddr, size)];
	if (e.downloads == 0 && e.speculated == 0) {
		e.vaddr = vaddr;
		e.size  = size;
		e.depth = Libs::LibKernel::Memory::CaptureHostStack(e.stack, 10);
	}
	e.downloads++;
	e.wait_ns += wait_ns;
	e.changed += changed ? 1 : 0;
	e.stable = changed ? 0 : e.stable + 1;
	std::memcpy(e.value, value, size);
	e.context = Libs::LibKernel::Memory::ReadContext();
	e.exec_op = GuestGpu::CurrentExecOp();
	SpecMaybePrint();
}

bool BufferCache::IsStrictRefused(uint64_t vaddr, uint64_t size) {
	if (size == 0 || size > SpecMaxBytes || !Common::Experiments::Enabled(Common::Experiments::SpeculateStrict)) {
		return false;
	}
	std::scoped_lock lock(g_spec_mutex);
	const auto       it = g_spec_reads.find(SpecKey(vaddr, size));
	return it != g_spec_reads.end() && (it->second.changed >= 2 || it->second.mispredicts > 0);
}

// KYTY_SPECULATE_NO_GUESS: keep the dirty-read bookkeeping (changes, strict refusals, which
// KYTY_SRT_UNION_DIRTY relies on) but return no guess, so those reads download. "1" = for every
// shader; otherwise a comma-separated list of shader hashes (hex), e.g. 45066550b711ac4b, whose
// lighting tables are the suspected cause of dark/brown players. Other shaders keep guessing.
static bool SpeculateNoGuess(uint64_t shader) {
	struct Config {
		bool                  all = false;
		std::vector<uint64_t> shaders;
	};
	static const Config config = [] {
		Config      c;
		const char* value = std::getenv("KYTY_SPECULATE_NO_GUESS");
		if (value == nullptr || value[0] == '\0' || value[0] == '0') return c;
		if (value[0] == '1' && value[1] == '\0') {
			c.all = true;
			return c;
		}
		for (const char* p = value; *p != '\0';) {
			char*      end  = nullptr;
			const auto hash = std::strtoull(p, &end, 16);
			if (end == p) break;
			c.shaders.push_back(hash);
			p = (*end == ',') ? end + 1 : end;
		}
		return c;
	}();
	if (config.all) return true;
	return !config.shaders.empty() &&
	       std::find(config.shaders.begin(), config.shaders.end(), shader) != config.shaders.end();
}

bool BufferCache::TrySpeculativeRead(uint64_t vaddr, void* data, uint64_t size) {
	if (size == 0 || size > SpecMaxBytes || data == nullptr || !GuestGpu::IsGpuThread() ||
	    SpeculateNoGuess(Libs::LibKernel::Memory::ReadContext())) {
		return false;
	}
	const auto key = SpecKey(vaddr, size);
	{
		std::scoped_lock lock(g_spec_mutex);
		const auto       it = g_spec_reads.find(key);
		if (it == g_spec_reads.end() || it->second.stable < SpecStableNeeded) {
			return false;
		}
		// Experiment SpeculateStrict: bytes the GPU really changes (seen changing twice, or a
		// wrong guess) are always downloaded. A wrong guess is only found after the frame used
		// it, so NHL 27's lighting tables that change now and then must not be guessed.
		if (Common::Experiments::Enabled(Common::Experiments::SpeculateStrict) &&
		    (it->second.changed >= 2 || it->second.mispredicts > 0)) {
			return false;
		}
	}
	auto& command = m_scheduler.Current();
	if (command.IsInvalid() || !Libs::LibKernel::Memory::TryReadBacking(vaddr, data, size)) {
		return false;
	}
	auto [mapped, offset] = m_download_buffer.Map(SpecMaxBytes, 64);
	if (mapped == nullptr) {
		return false;
	}
	m_download_buffer.Commit();
	// Copy the GPU's bytes back after the work recorded so far, without changing what is tracked
	// as GPU-dirty: later reads and faults still download as before.
	auto& buffer = m_slot_buffers[FindBuffer(vaddr, size)];
	command.EndRendering();
	const auto              native = command.Handle();
	vk::BufferMemoryBarrier before {};
	before.srcAccessMask       = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
	before.dstAccessMask       = vk::AccessFlagBits::eTransferRead;
	before.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	before.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	before.buffer              = buffer.Handle();
	before.offset              = 0;
	before.size                = buffer.Size();
	native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer, {}, 0,
	                       nullptr, 1, &before, 0, nullptr);
	const vk::BufferCopy copy {buffer.Offset(vaddr), offset, size};
	native.copyBuffer(buffer.Handle(), m_download_buffer.Handle(), 1, &copy);
	auto after          = before;
	after.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
	after.dstAccessMask = vk::AccessFlagBits::eHostRead;
	after.buffer        = m_download_buffer.Handle();
	after.offset        = offset;
	after.size          = size;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                       vk::PipelineStageFlagBits::eAllCommands | vk::PipelineStageFlagBits::eHost, {}, 0,
	                       nullptr, 1, &after, 0, nullptr);
	std::array<uint8_t, SpecMaxBytes> expected {};
	std::memcpy(expected.data(), data, size);
	m_scheduler.DeferHostOperation([this, mapped, offset, size, key, expected] {
		m_download_buffer.Invalidate(offset, size);
		const bool       same = std::memcmp(mapped, expected.data(), size) == 0;
		std::scoped_lock lock(g_spec_mutex);
		auto&            e = g_spec_reads[key];
		if (same) {
			e.confirmed++;
			return;
		}
		e.mispredicts++;
		e.stable = 0;
		if (g_spec_miss_lines++ < 64) {
			std::printf("NHL27SPECMISS: vaddr=0x%" PRIx64 " size=%" PRIu64 " guessed=%s gpu=%s shader=0x%016" PRIx64 "\n",
			            e.vaddr, size, SpecHex(expected.data(), size).c_str(), SpecHex(mapped, size).c_str(),
			            e.context);
			std::fflush(stdout);
		}
	});
	std::scoped_lock lock(g_spec_mutex);
	g_spec_reads[key].speculated++;
	SpecMaybePrint();
	return true;
}

bool BufferCache::IsRegionCpuModified(uint64_t vaddr, uint64_t size) {
	return m_memory_tracker.IsRegionCpuModified(vaddr, size);
}

void BufferCache::RunGarbageCollector() {
	PerfMaybePrint();
	const auto tick = m_gc_tick++;
	if (m_graphics.CanReportMemoryUsage()) {
		m_total_used_memory = m_graphics.GetDeviceMemoryUsage();
		(void)m_graphics.FollowBudget(m_start_trigger, m_start_critical, m_trigger_gc_memory, m_critical_gc_memory);
	}
	PerfSetMemoryUsage(m_total_used_memory, 0, m_trigger_gc_memory);
	// KYTY_MEM_REPORT=1 (diagnostic): the game buffers on the card and how long they were not used.
	static const bool report = std::getenv("KYTY_MEM_REPORT") != nullptr;
	if (report && (tick & 8191u) == 0) {
		uint64_t count = 0, bytes = 0, big = 0, big_bytes = 0, idle_n[3] {}, idle_bytes[3] {}, dirty = 0;
		for (const auto& [vaddr, id]: m_buffers) {
			(void)vaddr;
			const auto size = m_slot_buffers[id].Size();
			count++;
			bytes += size;
			if (size >= 4 * MiB) {
				big++;
				big_bytes += size;
			}
			if (m_memory_tracker.IsRegionGpuModified(m_slot_buffers[id].CpuAddress(), size)) {
				dirty += size;
			}
		}
		const uint64_t ages[3] = {256, 1600, 8000};
		for (int i = 0; i < 3; i++) {
			m_lru_cache.ForEachItemBelow(tick - std::min<uint64_t>(ages[i], tick), [&](BufferId id) {
				idle_n[i]++;
				idle_bytes[i] += m_slot_buffers[id].Size();
				return false;
			});
		}
		std::printf("NHL27ADDRKEPT: %llu\n", static_cast<unsigned long long>(m_address_reads_kept));
		std::printf("NHL27BUFREP: buffers %llu = %llu MB (4 MB and more: %llu = %llu MB), written by the card %llu MB; not used for 256 "
		            "ticks %llu = %llu MB, 1600 ticks %llu = %llu MB, 8000 ticks %llu = %llu MB; limits %llu / %llu MB, used %llu MB\n",
		            static_cast<unsigned long long>(count), static_cast<unsigned long long>(bytes >> 20u),
		            static_cast<unsigned long long>(big), static_cast<unsigned long long>(big_bytes >> 20u),
		            static_cast<unsigned long long>(dirty >> 20u), static_cast<unsigned long long>(idle_n[0]),
		            static_cast<unsigned long long>(idle_bytes[0] >> 20u), static_cast<unsigned long long>(idle_n[1]),
		            static_cast<unsigned long long>(idle_bytes[1] >> 20u), static_cast<unsigned long long>(idle_n[2]),
		            static_cast<unsigned long long>(idle_bytes[2] >> 20u), static_cast<unsigned long long>(m_trigger_gc_memory >> 20u),
		            static_cast<unsigned long long>(m_critical_gc_memory >> 20u),
		            static_cast<unsigned long long>(m_total_used_memory >> 20u));
	}
	if (m_total_used_memory < m_trigger_gc_memory) {
		return;
	}

	const bool     aggressive = m_total_used_memory >= m_critical_gc_memory;
	// The scan revisits every idle GPU-modified buffer, which it cannot collect, after each guest
	// submission. KYTY_SPARSE_BUFFER_GC scans every 16th one unless memory is critical.
	if (!aggressive && (tick & 15u) != 0 && Common::RuntimeFlags::Current().sparse_buffer_gc) {
		FrameBreakdown::Add(FrameBreakdown::g_counters.port_gc_sparse_skips);
		return;
	}
	FrameBreakdown::Add(FrameBreakdown::g_counters.port_gc_scans);
	// The collector runs after every guest submission, so 160 ticks is only a few frames: buffers for
	// transient data revisited every few frames are deleted and recreated each frame. KYTY_LONG_BUFFER_GC_AGE
	// keeps idle buffers 10x longer, except under critical memory pressure (the aggressive age is unchanged).
	const uint64_t normal_age = Common::RuntimeFlags::Current().long_buffer_gc_age ? 1600 : 160;
	const uint64_t age        = std::min<uint64_t>(aggressive ? 80 : normal_age, tick);
	const size_t   limit      = aggressive ? 64 : 32;

	std::vector<BufferId> dirty_buffers;
	size_t                retire_count = 0;
	const bool            evict_dirty  = GcEvictsDirty(aggressive);
	GcPassTimes           gc_times;
	gc_times.start = std::chrono::steady_clock::now();
	uint64_t address_read_bytes = 0; // Of the buffers old enough to go.
	m_lru_cache.ForEachItemBelow(tick - age, [&](BufferId id) {
		const auto& buffer  = m_slot_buffers[id];
		address_read_bytes += buffer.read_by_address ? buffer.Size() : 0;
		return false;
	});
	m_lru_cache.ForEachItemBelow(tick - age, [&](BufferId id) {
		auto& buffer = m_slot_buffers[id];
		EXIT_IF(buffer.is_deleted);
		if (buffer.read_by_address && address_read_bytes <= m_max_address_read_bytes) {
			m_address_reads_kept++;
			return false;
		}
		m_memory_tracker.ValidateGpuDirtyOwnership(m_gpu_modified_ranges, buffer.CpuAddress(),
		                                           buffer.Size(), "garbage collection");
		const bool dirty = m_memory_tracker.IsRegionGpuModified(buffer.CpuAddress(), buffer.Size());
		if (dirty && !GcDirtyOldEnough(evict_dirty, tick, m_lru_cache.TickOf(buffer.lru_id), buffer.Size())) {
			return false;
		}
		address_read_bytes -= buffer.read_by_address ? buffer.Size() : 0;
		if (dirty) {
			EXIT_NOT_IMPLEMENTED(!DownloadBufferMemory<true>(buffer, buffer.CpuAddress(), buffer.Size()));
			dirty_buffers.push_back(id);
		} else {
			m_memory_tracker.UntrackMemory(buffer.CpuAddress(), buffer.Size());
			PerfCount(PerfEvent::BufferGcDelete);
			FrameBreakdown::Add(FrameBreakdown::g_counters.port_buffer_gc_deletes);
			if (m_record_released) {
				m_released_ranges.Add(buffer.CpuAddress(), buffer.Size());
			}
			DeleteBuffer(id);
			Common::DebugCounters::Add(Common::DebugCounters::Counter::BufferEvictions);
		}
		return ++retire_count == limit;
	});
	if (dirty_buffers.empty()) {
		return;
	}

	// Publish all queued downloads before releasing their tracked pages and owners.
	gc_times.scanned           = std::chrono::steady_clock::now();
	const auto completion_tick = m_scheduler.CurrentTick();
	m_scheduler.Wait(completion_tick);
	gc_times.card_done = std::chrono::steady_clock::now();
	m_scheduler.WaitPriorityOperations(completion_tick);
	gc_times.published = std::chrono::steady_clock::now();
	uint64_t gc_bytes   = 0;
	uint64_t gc_biggest = 0;
	for (const auto id: dirty_buffers) {
		auto& buffer = m_slot_buffers[id];
		gc_bytes   += buffer.Size();
		gc_biggest  = std::max<uint64_t>(gc_biggest, buffer.Size());
		m_memory_tracker.UnmarkRegionAsGpuModified(buffer.CpuAddress(), buffer.Size());
		if (m_memory_tracker.IsRegionGpuModified(buffer.CpuAddress(), buffer.Size()) ||
		    m_gpu_modified_ranges.Intersects(buffer.CpuAddress(), buffer.Size())) {
			EXIT("BufferCache: garbage collection retained GPU ownership\n");
		}
		m_memory_tracker.UntrackMemory(buffer.CpuAddress(), buffer.Size());
		if (m_record_released) {
			m_released_ranges.Add(buffer.CpuAddress(), buffer.Size());
		}
		NoteBufferDeleted(buffer.Size());
		Unregister(id);
		m_slot_buffers.erase(id);
	}
	GcDownloadLog(dirty_buffers.size(), gc_bytes, gc_biggest, m_total_used_memory, gc_times);
}

void BufferCache::ProcessFaultBuffer() {
	m_fault_manager.ProcessFaultBuffer();
}

void BufferCache::NoteGpuWrites(uint64_t vaddr, uint64_t size) {
	m_gpu_write_generation++;
	if (!GuestRange {vaddr, size}.Valid()) {
		EXIT("BufferCache: invalid GPU write range\n");
	}
	const auto end = vaddr + size;
	auto       it  = m_buffers.upper_bound(vaddr);
	if (it != m_buffers.begin()) {
		--it;
	}
	for (; it != m_buffers.end() && it->first < end; ++it) {
		const auto& buffer = m_slot_buffers[it->second];
		const auto  start  = std::max(buffer.CpuAddress(), vaddr);
		const auto  finish = std::min(buffer.CpuAddress() + buffer.Size(), end);
		if (start >= finish) {
			continue;
		}
		TouchBuffer(buffer);
		m_memory_tracker.MarkRegionAsGpuModifiedUnlessCpuDirty(
		    start, finish - start, [&](uint64_t page, uint64_t bytes) {
			    const auto first = std::max(page, start);
			    const auto last  = std::min(page + bytes, finish);
			    RangeTicks::Note(first, last - first, m_scheduler.CurrentTick());
			    if (PerfStatsEnabled()) {
				    RdSplitNoteWrite(m_scheduler.CurrentTick(), first, last - first, true);
			    }
			    {
				    std::unique_lock ranges_lock(m_gpu_ranges_mutex);
				    m_gpu_modified_ranges.Add(first, last - first);
				    PublishGpuRangesVersion();
				    PageWriteSeq::RaiseCurrent(first, last - first);
			    }
			    if (m_split_count != 0) {
				    CompleteSplitReadsBeforeWrite(first, last - first);
			    }
		    });
	}
}

void BufferCache::SynchronizeBuffersInRange(uint64_t vaddr, uint64_t size) {
	// Only tracking regions with pending CPU writes can have anything to upload.
	m_memory_tracker.ForEachCpuDirtySpan(vaddr, size, [&](uint64_t span, uint64_t span_size) {
		const auto end = span + span_size;
		auto       it  = m_buffers.upper_bound(span);
		if (it != m_buffers.begin()) {
			--it;
		}
		for (; it != m_buffers.end() && it->first < end; ++it) {
			auto&      buffer = m_slot_buffers[it->second];
			const auto start  = std::max(buffer.CpuAddress(), span);
			const auto finish = std::min(buffer.CpuAddress() + buffer.Size(), end);
			if (start < finish) {
				(void)SynchronizeBuffer(buffer, start, finish - start, false, {});
			}
		}
	});
}

uint64_t BufferCache::SynchronizeBuffersInRanges(const RangeSet& ranges, bool full) {
	// Drain before a full scan so a CPU write during that scan remains queued.
	const auto visited = m_memory_tracker.DrainCpuDirtyRegions([&](uint64_t address, uint64_t size) {
		if (!full) {
			ranges.ForEachInRange(address, size, [&](uint64_t begin, uint64_t end) {
				SynchronizeBuffersInRange(begin, end - begin);
			});
		}
	});
	if (full) {
		ranges.ForEach([&](uint64_t begin, uint64_t end) {
			SynchronizeBuffersInRange(begin, end - begin);
		});
	}
	return visited;
}

bool BufferCache::SynchronizeBuffersInRangesBefore(const RangeSet& ranges, const RangeSet* full_ranges,
                                                   uint32_t limit, uint32_t& first_left) {
	// Pages uploaded here are protected again by the host copy thread, before the uploads' copies
	// (which it makes as well: the staging memory is coherent).
	auto* const host_copies = m_scheduler.HostCopies();
	const bool  defer       = host_copies != nullptr && m_staging_buffer.IsCoherent() && GuestGpu::IsGpuThread();
	const PageManager::DeferredProtectionScope deferred(defer ? host_copies : nullptr);
	// KYTY_UPLOAD_BATCH: 0 = each buffer on its own, else (default) together.
	static const bool batching = [] {
		const char* value = std::getenv("KYTY_UPLOAD_BATCH");
		return value == nullptr || value[0] != '0';
	}();
	m_upload_batching = batching;
	bool       left = false;
	const auto sync = [&](uint64_t vaddr, uint64_t size) {
		left |= m_memory_tracker.ForEachCpuDirtySpanBefore(
		    vaddr, size, limit, first_left, [&](uint64_t span, uint64_t span_size) {
			    const auto end = span + span_size;
			    auto       it  = m_buffers.upper_bound(span);
			    if (it != m_buffers.begin()) {
				    --it;
			    }
			    for (; it != m_buffers.end() && it->first < end; ++it) {
				    auto&      buffer = m_slot_buffers[it->second];
				    const auto start  = std::max(buffer.CpuAddress(), span);
				    const auto finish = std::min(buffer.CpuAddress() + buffer.Size(), end);
				    if (start < finish) {
					    (void)SynchronizeBuffer(buffer, start, finish - start, false, {});
				    }
			    }
		    });
	};
	// Drain before a full scan so a CPU write during that scan remains queued.
	const bool all = full_ranges == &ranges;
	m_memory_tracker.DrainCpuDirtyRegions([&](uint64_t address, uint64_t size) {
		if (!all) {
			ranges.ForEachInRange(address, size, [&](uint64_t begin, uint64_t end) { sync(begin, end - begin); });
		}
	});
	if (full_ranges != nullptr) {
		full_ranges->ForEach([&](uint64_t begin, uint64_t end) { sync(begin, end - begin); });
	}
	FlushUploadBatch();
	m_upload_batching = false;
	return left;
}

void BufferCache::SynchronizeDirtyRegionsInRanges(const RangeSet& ranges, bool all) {
	// Read each region's epoch before scanning it: pages dirtied during or after the scan advance
	// it again, and the next call visits the region again.
	m_sync_regions.clear();
	ranges.ForEach([&](uint64_t start, uint64_t end) {
		for (auto index = start / TRACKER_REGION_SIZE; index * TRACKER_REGION_SIZE < end; index++) {
			if (!m_sync_regions.empty() && m_sync_regions.back().first == index) {
				continue;
			}
			const auto epoch = m_memory_tracker.RegionCpuDirtyEpoch(index);
			if (!all) {
				// Synchronizing a buffer tracks its pages, so an untracked region holds no buffer
				// since the last full pass.
				if (epoch == 0) {
					continue;
				}
				const auto synced = m_synced_region_epochs.find(index);
				if (synced != m_synced_region_epochs.end() && synced->second == epoch) {
					continue;
				}
			}
			m_sync_regions.emplace_back(index, epoch);
		}
	});
	if (all) {
		m_synced_region_epochs.clear();
		ranges.ForEach([this](uint64_t start, uint64_t end) {
			SynchronizeBuffersInRange(start, end - start);
		});
	} else {
		for (const auto& [index, epoch]: m_sync_regions) {
			ranges.ForEachInRange(index * TRACKER_REGION_SIZE, TRACKER_REGION_SIZE,
			                      [this](uint64_t start, uint64_t end) {
				                      SynchronizeBuffersInRange(start, end - start);
			                      });
		}
	}
	for (const auto& [index, epoch]: m_sync_regions) {
		m_synced_region_epochs[index] = epoch;
	}
}

} // namespace Libs::Graphics
