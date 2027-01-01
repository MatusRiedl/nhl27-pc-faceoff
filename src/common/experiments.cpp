#include "common/experiments.h"

#include "common/emulatorConfig.h"
#include "common/hopTrace.h"
#include "common/threads.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#endif

#include <algorithm>
#include <atomic>
#include <memory>
#include <vector>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <array>
#include <cinttypes>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#if !defined(_WIN32)
extern char** environ; // POSIX; macOS has no header for it
#endif

namespace Common::Experiments {

namespace {

// "1" enables, "0" disables, anything else (including unset) keeps the default.
bool EnvSwitch(const char* name, bool on_by_default) {
	const char* value = std::getenv(name);
	if (value != nullptr && (value[0] == '0' || value[0] == '1') && value[1] == '\0') {
		return value[0] == '1';
	}
	return on_by_default;
}

uint64_t EnvironmentMask() {
	uint64_t mask = 0;
	const auto set = [&mask](const char* name, Bit bit, bool on_by_default) {
		if (EnvSwitch(name, on_by_default)) mask |= bit;
	};
	// The NHL 27 recommended set is on unless its variable is set to 0.
	// Off now: building its key cost the execution thread more than the pushes it saved (the
	// recording thread has room for them); two boots, draw cost -2..-5%.
	set("KYTY_SKIP_REDUNDANT_BINDS", SkipRedundantBinds, false);
	set("KYTY_SRT_BATCH_READS", SrtBatchReads, true);
	set("KYTY_DIRECT_SRT_READS", DirectSrtReads, true);
	set("KYTY_NATIVE_MINMAX", NativeMinMax, true);
	set("KYTY_IMAGE_LOOKUP_HINT", ImageLookupHint, true);
	set("KYTY_WIDE_FAULT_WINDOWS", WideFaultWindows, true);
	set("KYTY_CLEAN_FROM_DIRECT", CleanFromDirect, true);
	set("KYTY_LDS_LANE_SLOTS", LdsLaneSlots, true);
	// Not part of the recommended set: opt in with 1.
	set("KYTY_CPU_COPY_FORWARD", CpuCopyForward, false);
	set("KYTY_WIDE_WRITE_DOWNLOADS", WideWriteDownloads, true);
	set("KYTY_ASYNC_SUBMIT", AsyncSubmit, false);
	set("KYTY_LAZY_SHARED_WRITES", LazySharedWrites, true);
	set("KYTY_NATIVE_FP16", NativeFp16, true);
	set("KYTY_FAULT_PAGE_READS", FaultPageReads, true);
	set("KYTY_EXEC_SELECTS", ExecSelects, false);
	set("KYTY_EXEC_BRANCHES", ExecBranches, true);
	set("KYTY_EXEC_BRANCH_MEMORY", ExecBranchMemory, true);
	set("KYTY_EXEC_BRANCH_CONTINUE", ExecBranchContinue, true);
	set("KYTY_F16_LANE_VIEWS", F16LaneViews, true);
	set("KYTY_BDA_LOAD_GROUPS", BdaLoadGroups, false);
	// On since 2026-10-22: with the stage cores kept for the stages, the resolve thread limited the
	// heavier scenes; sharing its core with the game, the second resolver took 60 Hz play 57.4 ->
	// 59.4 fps (paired rounds 413 / 447). Measured on 16 logical CPUs (its default CPU is 14).
	// Its CPU is fast core 7. Since v0.80 also on with 6 fast cores and 12 logical CPUs, where it has no core
	// of its own (no pin): on 6 of 8 cores (off / on / on / off) play 77.2 / 82.3 / 81.2 / 76.5 fps,
	// 1 % low 56.6 / 59.5 / 60.4 / 57.0.
	const auto&    topology   = Common::Thread::GetCpuTopology();
	const unsigned cpus       = topology.valid ? topology.logical : std::thread::hardware_concurrency();
	const bool     fast_cores = !topology.valid || topology.fast_cores >= 8;
	const bool     six_cores  = !topology.valid || topology.fast_cores >= 6;
	set("KYTY_DRAW_RESOLVER", DrawResolver, cpus >= 12 && six_cores);
	set("KYTY_GPU_COLOR_CLEAR", GpuColorClear, true);
	set("KYTY_POOLED_BDA_BUFFERS", PooledBdaBuffers, false);
	set("KYTY_ASYNC_GUEST_READS", AsyncGuestReads, true);
	// On: with perf stats off, the game threads no longer wait behind the whole main queue for finished
	// data (chain 28, A B B A: median 94.2/87.4 against 72.3/76.6 fps, 1 % low 59.4/55.3 against
	// 44.8/49.4, scene stops of 40 ms or more 1/1 against 107/95). The draw thread pays the copy.
	// Cards of 8 GB or less: off again at start-up (SetReadDoneSyncForBudget).
	set("KYTY_ASYNC_READ_DONE_SYNC", AsyncReadDoneSync, true);
	set("KYTY_BDA_DIRTY_REGIONS", BdaDirtyRegions, true);
	// On again: the match-start hang it was suspected of was the label readback race
	// (WriteDataBuffer), and it cuts the execution thread's readback waits to ~20 ms/s.
	set("KYTY_CP_BACKING_READS", CpBackingReads, true);
	set("KYTY_EARLY_SUBMIT_WRITERS", EarlySubmitWriters, false);
	set("KYTY_READBACK_COMPUTE", ReadbackCompute, true);
	set("KYTY_ROBUST_LOADS", RobustLoads, true);
	set("KYTY_FUSED_MAD", FusedMad, false);
	set("KYTY_FAULT_PAGE_DIRECT", FaultPageDirect, true);
	set("KYTY_BACKING_READ_MRU", BackingReadMru, true);
	set("KYTY_DISPATCH_AHEAD", DispatchAhead, true);
	set("KYTY_DISPATCH_RESOLVER", DispatchResolver, false);
	set("KYTY_GPU_CONDITIONS_BOTH_PATHS", GpuConditionsBothPaths, true);
	set("KYTY_COMPUTE_UNLOCKED", ComputeUnlocked, true);
	set("KYTY_AHEAD_UNLOCKED", AheadUnlocked, true);
	set("KYTY_BACKING_LOOKUP_CACHE", BackingLookupCache, true);
	set("KYTY_PROTECT_SHARED_LOCK", ProtectSharedLock, false);
	set("KYTY_CLOCK_WAIT_PREDICT", ClockWaitPredict, false);
	// On: the command processor's and guest threads' reads of bytes the GPU never wrote, on pages
	// protected for other GPU-written bytes, use the backing (exact, no speculation): the execution
	// thread's readback waits for them 65 -> 24 ms/s in play.
	set("KYTY_FALSE_SHARE_ANY_THREAD", FalseShareAnyThread, true);
	set("KYTY_SPECULATE_DIRTY_READS", SpeculateDirtyReads, false);
	set("KYTY_CP_CLEAN_REG_READS", CpCleanRegReads, false);
	set("KYTY_CP_SKIP_IDLE_SPIN", CpSkipIdleSpin, false);
	// Two boots: execution-thread cost per draw -4..-7%, per dispatch -18..-20% (8 cores, 16 logical
	// CPUs). With fewer than 12 logical CPUs the game would keep too few. Since 2026-11-19 it
	// also needs 8 fast cores: on 6 cores / 12 threads it would keep the game off 2 of 6 cores
	// (another PS5 emulator measured ~30 vs ~50 fps on 6-core Ryzens with a similar rule).
	set("KYTY_GUEST_OFF_STAGE_CORES", GuestOffStageCores, cpus >= 12 && fast_cores);
	set("KYTY_GUEST_OFF_COPY_CORE", GuestOffCopyCore, false);
	set("KYTY_GUEST_OFF_CP_CORES", GuestOffCpCores, false);
	set("KYTY_SPECULATE_STRICT", SpeculateStrict, false);
	set("KYTY_ASYNC_READBACK", AsyncReadback, true);
	set("KYTY_DIRECT_GPU_READS", DirectGpuReads, false);
	set("KYTY_PROGRAM_LOCK_SPLIT", ProgramLockSplit, false);
	set("KYTY_UNMAP_BUFFER_WAIT", UnmapBufferWait, false);
	set("KYTY_FILL_PATTERNS", FillPatterns, false);
	return mask;
}

// Bits GuestOffStageCores / GuestOffCopyCore / GuestOffCpCores: the process default CPU sets, which every thread
// without its own CPU selection follows; the pinned GPU stage threads keep their affinity.
void ApplyCpuSets(uint64_t mask) {
#if defined(_WIN32)
	const int wanted = (mask & GuestOffStageCores) != 0 ? 2 : 0;
	uint64_t  excluded = 0;
	const auto exclude = [&](Config::GpuStageThread stage) {
		const int cpu = Config::GpuStageCpu(stage);
		if (wanted == 0 || cpu < 0 || cpu >= 64) {
			return;
		}
		// The whole physical core: its SMT siblings as Windows reports them (adjacent logical CPUs
		// when the topology is unknown).
		const auto& topology = Common::Thread::GetCpuTopology();
		const auto  core     = topology.core_mask[cpu];
		if (topology.valid && core != 0) {
			excluded |= core;
		} else {
			excluded |= uint64_t {1} << static_cast<uint32_t>(cpu ^ 1);
		}
		if (wanted == 2) {
			excluded |= uint64_t {1} << static_cast<uint32_t>(cpu);
		}
	};
	exclude(Config::GpuStageThread::Execution);
	exclude(Config::GpuStageThread::Resolve);
	if ((mask & GuestOffCopyCore) != 0) {
		exclude(Config::GpuStageThread::HostCopy);
	}
	if ((mask & GuestOffCpCores) != 0) {
		exclude(Config::GpuStageThread::CommandProcessor);
		exclude(Config::GpuStageThread::Recording);
	}
	// The extra resolvers (bits 41 and 43) share their cores: keeping the game off them as well
	// (one core fewer for it) or putting them on the stages' siblings measured slower.
	static uint64_t applied = 0;
	if (excluded == applied) {
		return;
	}
	applied = excluded;
	if (excluded == 0) {
		(void)::SetProcessDefaultCpuSets(::GetCurrentProcess(), nullptr, 0);
		std::printf("Experiments: default CPU sets cleared\n");
		std::fflush(stdout);
		return;
	}
	ULONG length = 0;
	(void)::GetSystemCpuSetInformation(nullptr, 0, &length, ::GetCurrentProcess(), 0);
	std::vector<uint8_t> buffer(length);
	if (length == 0 || !::GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data()),
	                                                 length, &length, ::GetCurrentProcess(), 0)) {
		return;
	}
	std::vector<ULONG> ids;
	for (ULONG at = 0; at < length;) {
		const auto* info = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buffer.data() + at);
		if (info->Size == 0) {
			break;
		}
		if (info->Type == CpuSetInformation && info->CpuSet.Group == 0 &&
		    info->CpuSet.LogicalProcessorIndex < 64 &&
		    ((excluded >> info->CpuSet.LogicalProcessorIndex) & 1u) == 0) {
			ids.push_back(info->CpuSet.Id);
		}
		at += info->Size;
	}
	const bool ok = !ids.empty() &&
	                ::SetProcessDefaultCpuSets(::GetCurrentProcess(), ids.data(), static_cast<ULONG>(ids.size())) != 0;
	std::printf("Experiments: threads without a CPU of their own avoid CPUs 0x%llx (%zu CPU sets, %s)\n",
	            static_cast<unsigned long long>(excluded), ids.size(), ok ? "ok" : "failed");
	std::fflush(stdout);
#else
	(void)mask;
#endif
}

// Logs every KYTY_* / NHL27* variable the process started with (Faceoff passes cfgGlobal.json "env" this way) and the
// resulting experiment mask, so a shared play_log.txt says which switches ran. Values that may name a person, a path
// or an address are logged as <set>.
void PrintEnvironment(uint64_t mask) {
	std::vector<std::string> vars;
#if defined(_WIN32)
	if (char* block = ::GetEnvironmentStringsA(); block != nullptr) {
		for (const char* entry = block; *entry != '\0'; entry += std::strlen(entry) + 1) {
			vars.emplace_back(entry);
		}
		::FreeEnvironmentStringsA(block);
	}
#else
	for (char** entry = ::environ; entry != nullptr && *entry != nullptr; ++entry) {
		vars.emplace_back(*entry);
	}
#endif
	std::sort(vars.begin(), vars.end());
	// No real switch has a word from the last two rows; they cover names a player might set by hand.
	static constexpr std::array<const char*, 23> Private = {
	    "ID",    "ACCOUNT", "REDIRECT", "PATH",   "DIR",  "FILE",     "TOKEN",  "KEY",
	    "HOST",  "USER",    "USERNAME", "NAME",   "PASS", "PASSWORD", "SECRET", "MAIL",
	    "EMAIL", "URL",     "IP",       "SERVER", "HOME", "ROOT",     "ADDRESS"};
	for (const auto& var: vars) {
		if (!var.starts_with("KYTY_") && !var.starts_with("NHL27")) {
			continue;
		}
		const auto eq   = var.find('=');
		const auto name = var.substr(0, eq);
		// Whole '_'-separated words only (WIDE must not match ID).
		bool hide = false;
		for (size_t begin = 0; begin <= name.size() && !hide;) {
			const auto end  = std::min(name.find('_', begin), name.size());
			const auto word = name.substr(begin, end - begin);
			hide = std::any_of(Private.begin(), Private.end(), [&word](const char* p) { return word == p; });
			begin = end + 1;
		}
		std::printf("NHL27ENV %s=%s\n", name.c_str(),
		            eq == std::string::npos ? "" : (hide ? "<set>" : var.c_str() + eq + 1));
	}
	std::printf("NHL27ENV mask=0x%016" PRIx64 " cpus=%u\n", mask, std::thread::hardware_concurrency());
	std::fflush(stdout);
}

struct State {
	std::atomic<uint64_t>& mask = Detail::g_mask;

	State() {
		const uint64_t defaults = EnvironmentMask();
		mask.store(defaults, std::memory_order_relaxed);
		ApplyCpuSets(defaults);
		PrintEnvironment(defaults);
		const char* path_env = std::getenv("KYTY_EXPERIMENT_FILE");
		if (path_env == nullptr || path_env[0] == '\0') {
			return;
		}
		std::thread([this, path = std::string(path_env), defaults] {
			uint64_t last = defaults;
			for (;;) {
				std::this_thread::sleep_for(std::chrono::milliseconds(500));
				uint64_t value = defaults;
				if (std::FILE* f = std::fopen(path.c_str(), "rb"); f != nullptr) {
					uint64_t parsed = 0;
					if (std::fscanf(f, "%" SCNu64, &parsed) == 1) {
						value = parsed;
					}
					std::fclose(f);
				}
				if (value != last) {
					mask.store(value, std::memory_order_relaxed);
					ApplyCpuSets(value);
					std::printf("Experiments: mask %" PRIu64 " -> %" PRIu64 "\n", last, value);
					std::fflush(stdout);
					last = value;
				}
			}
		}).detach();
	}
};

State& GetState() {
	static State state;
	return state;
}

} // namespace

bool FalseShareReads() noexcept {
	static const bool enabled = EnvSwitch("KYTY_FALSE_SHARE_READS", false);
	return enabled;
}

bool DirectGpuReadsMemory() noexcept {
	static const bool enabled = EnvSwitch("KYTY_DIRECT_GPU_READS", false);
	return enabled;
}

bool SrtUnionDirty() noexcept {
	static const bool enabled = EnvSwitch("KYTY_SRT_UNION_DIRTY", false);
	return enabled;
}

// The read fix (AsyncReadDoneSync) follows the card budget: on 8 GB imitation laps (budget 6.3 GB) stop clusters came
// with it on and off alike (chain 32, 2 of 3 on laps, 1 of 3 off laps; both big ones with the card memory over
// budget), so cards of 8 GB or less keep v0.55's path until a real small card shows otherwise.
void SetReadDoneSyncForBudget(uint64_t budget_bytes) noexcept {
	(void)Mask();
	constexpr uint64_t threshold = 8192ull * 1024 * 1024;
	const char*        value     = std::getenv("KYTY_ASYNC_READ_DONE_SYNC");
	const bool         forced    = value != nullptr && (value[0] == '0' || value[0] == '1') && value[1] == '\0';
	if (!forced && budget_bytes < threshold) {
		Detail::g_mask.fetch_and(~static_cast<uint64_t>(AsyncReadDoneSync), std::memory_order_relaxed);
	}
	std::printf("NHL27READSYNC budget_mb=%llu threshold_mb=%llu on=%d%s\n",
	            static_cast<unsigned long long>(budget_bytes >> 20u), static_cast<unsigned long long>(threshold >> 20u),
	            Enabled(AsyncReadDoneSync) ? 1 : 0, forced ? " (env)" : "");
	std::fflush(stdout);
}

namespace Detail {
constinit std::atomic<uint64_t> g_mask {Uninitialized};

uint64_t InitMask() noexcept {
	(void)GetState();
	return g_mask.load(std::memory_order_relaxed);
}
} // namespace Detail

} // namespace Common::Experiments

namespace Common::Timeline {

namespace {

struct Event {
	int64_t     ns    = 0;
	uint32_t    tid   = 0;
	const char* what  = nullptr;
	uint64_t    value = 0;
};

struct Recorder {
	static constexpr size_t Capacity = 1u << 19u;
	std::unique_ptr<Event[]> events = std::make_unique<Event[]>(Capacity);
	std::atomic<size_t>      next {0};
	std::atomic<bool>        recording {false};
	bool                     enabled = false;
	std::chrono::steady_clock::time_point origin = std::chrono::steady_clock::now();

	Recorder() {
		const char* value = std::getenv("KYTY_DBG_TIMELINE");
		if (value == nullptr || value[0] == '\0') return;
		enabled = true;
		// A number is a delay in seconds; anything else names a file whose appearance starts it.
		const bool        by_file = value[0] < '0' || value[0] > '9';
		const auto        delay   = by_file ? 0 : std::atoi(value);
		const std::string trigger = by_file ? value : "";
		std::thread([this, delay, trigger] {
			if (trigger.empty()) {
				std::this_thread::sleep_for(std::chrono::seconds(delay));
			} else {
				for (;;) {
					if (std::FILE* f = std::fopen(trigger.c_str(), "rb"); f != nullptr) {
						std::fclose(f);
						break;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(200));
				}
			}
			origin = std::chrono::steady_clock::now();
			recording.store(true, std::memory_order_release);
			// KYTY_DBG_TIMELINE_MS: capture length (default 1500 ms).
			const char* length = std::getenv("KYTY_DBG_TIMELINE_MS");
			std::this_thread::sleep_for(std::chrono::milliseconds(length != nullptr ? std::atoi(length) : 1500));
			recording.store(false, std::memory_order_release);
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
			const auto count = std::min(next.load(), Capacity);
#if defined(_WIN32)
			// Return addresses in marks are absolute; this base turns them into image offsets.
			std::printf("NHL27TL: image base 0x%llx\n",
			            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr))));
#endif
			std::vector<Event> sorted(events.get(), events.get() + count);
			std::sort(sorted.begin(), sorted.end(),
			          [](const Event& a, const Event& b) { return a.ns < b.ns; });
			for (const auto& e: sorted) {
				std::printf("NHL27TL: %9.3f ms tid=%u %s %llu\n", static_cast<double>(e.ns) / 1e6, e.tid,
				            e.what, static_cast<unsigned long long>(e.value));
			}
			std::fflush(stdout);
		}).detach();
	}
};

Recorder& GetRecorder() {
	static Recorder recorder;
	return recorder;
}

uint32_t ThreadTag() {
	static std::atomic<uint32_t> counter {0};
	thread_local const uint32_t tag = counter.fetch_add(1) + 1;
	return tag;
}

} // namespace

bool Enabled() noexcept {
	return GetRecorder().enabled;
}

void MarkStack() noexcept {
	auto& recorder = GetRecorder();
	if (!recorder.enabled || !recorder.recording.load(std::memory_order_acquire)) return;
#if defined(_WIN32)
	void*      frames[10] {};
	const auto count = RtlCaptureStackBackTrace(1, 10, frames, nullptr);
	for (USHORT i = 0; i < count; i++) {
		Mark("ra", reinterpret_cast<uint64_t>(frames[i]));
	}
#endif
}

void Mark(const char* what, uint64_t value) noexcept {
	auto& recorder = GetRecorder();
	if (!recorder.enabled || !recorder.recording.load(std::memory_order_acquire)) return;
	const auto index = recorder.next.fetch_add(1, std::memory_order_relaxed);
	if (index >= Recorder::Capacity) return;
	recorder.events[index] = {
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() -
	                                                         recorder.origin).count(),
	    ThreadTag(), what, value};
}

} // namespace Common::Timeline

namespace Common::Sampler {

#if defined(_WIN32) && defined(_M_X64) || defined(_WIN32) && defined(__x86_64__)
namespace {

constexpr int MaxThreads = MaxStageStacks;
constexpr int MaxFrames  = 24;

struct Target {
	HANDLE      handle     = nullptr;
	const char* name       = nullptr;
	uint64_t    stack_high = 0;  // top of the thread's stack (GetCurrentThreadStackLimits)
};

struct SamplerState {
	std::mutex                  lock;
	std::array<Target, MaxThreads> targets {};
	int                         count   = 0;
	bool                        started = false;
};

SamplerState& GetSampler() {
	static SamplerState state;
	return state;
}

bool SamplingEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_PERF_SAMPLE");
		return value != nullptr && value[0] == '1';
	}();
	return enabled;
}

// Walks the suspended thread's stack with the x64 unwind tables. Nothing here may allocate or
// take a lock the target could hold (heap, CRT): the target is suspended meanwhile.
// A fault here ends the process (the vectored handler treats it as fatal), so every stack read
// must stay in [sampled rsp, stack top): that range is committed. A frame that would leave it
// (a wrong return address after the leaf guess, a frame register that is not a stack address)
// ends the walk.
// Bytes from a frame's base up to its return address: the pushes and allocations in the unwind codes
// of `entry` and of the entries it chains to. -1 = an op this parser does not know (the walk stops).
// Slot counts as in the x64 unwind format (version 2 adds the 2-slot epilog op 6).
int64_t FrameBytes(uint64_t image_base, const RUNTIME_FUNCTION* entry) {
	int64_t bytes = 0;
	for (int chain = 0; chain < 8; chain++) {
		const auto*    info    = reinterpret_cast<const uint8_t*>(image_base + entry->UnwindData);
		const uint32_t version = info[0] & 7u;
		const uint32_t flags   = info[0] >> 3u;
		const uint32_t count   = info[2];
		if (version != 1 && version != 2) return -1;
		const auto* codes = reinterpret_cast<const uint16_t*>(info + 4);
		for (uint32_t c = 0; c < count;) {
			const uint32_t op     = (codes[c] >> 8u) & 0x0fu;
			const uint32_t opinfo = codes[c] >> 12u;
			switch (op) {
				case 0: bytes += 8; c += 1; break;  // UWOP_PUSH_NONVOL
				case 1:                             // UWOP_ALLOC_LARGE
					if (opinfo == 0) {
						if (c + 1 >= count) return -1;
						bytes += static_cast<int64_t>(codes[c + 1]) * 8;
						c += 2;
					} else {
						if (c + 2 >= count) return -1;
						bytes += static_cast<int64_t>(codes[c + 1] | (static_cast<uint32_t>(codes[c + 2]) << 16u));
						c += 3;
					}
					break;
				case 2: bytes += static_cast<int64_t>(opinfo) * 8 + 8; c += 1; break;  // UWOP_ALLOC_SMALL
				case 3: c += 1; break;                                                // UWOP_SET_FPREG
				case 4:                                                               // UWOP_SAVE_NONVOL
				case 6:                                                               // UWOP_EPILOG (v2)
				case 8: c += 2; break;                                                // UWOP_SAVE_XMM128
				case 5:                                                               // UWOP_SAVE_NONVOL_FAR
				case 9: c += 3; break;                                                // UWOP_SAVE_XMM128_FAR
				case 10: bytes += opinfo != 0 ? 48 : 40; c += 1; break;               // UWOP_PUSH_MACHFRAME
				default: return -1;
			}
		}
		if ((flags & UNW_FLAG_CHAININFO) == 0) return bytes;
		entry = reinterpret_cast<const RUNTIME_FUNCTION*>(codes + ((count + 1u) & ~1u));
	}
	return -1;
}

int Unwind(CONTEXT context, uint64_t stack_high, uint64_t* functions) {
	const uint64_t floor    = context.Rsp;
	const auto     in_stack = [&](uint64_t a) { return a >= floor && a < stack_high && stack_high - a >= 8; };
	int            depth    = 0;
	for (int i = 0; i < MaxFrames && context.Rip != 0; i++) {
		if (stack_high == 0 || !in_stack(context.Rsp)) break;
		DWORD64 image_base = 0;
		auto*   entry      = RtlLookupFunctionEntry(context.Rip, &image_base, nullptr);
		if (entry == nullptr) {
			// Leaf function or code without unwind data (guest or generated code).
			functions[depth++] = context.Rip | 1u;  // odd = raw address, not a function start
			if (i != 0) break;
			context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp);
			context.Rsp += 8;
			continue;
		}
		functions[depth++] = image_base + entry->BeginAddress;
		if ((entry->UnwindData & 1u) != 0) break;  // indirect entry: not followed
		// UNWIND_INFO byte 3, low nibble: frame register (0 = none; 1..15 = rcx..r15 in CONTEXT order).
		const uint8_t  frame_byte = reinterpret_cast<const uint8_t*>(image_base + entry->UnwindData)[3];
		const auto     frame_reg  = static_cast<uint32_t>(frame_byte & 0x0fu);
		const DWORD64* regs       = &context.Rax;
		if (frame_reg != 0 && !in_stack(regs[frame_reg])) break;
		// The unwind reads up to the return address at base + frame bytes; base is RSP, or the frame
		// register minus 16 x its offset once the prologue set it. Both must leave that read in the stack.
		const int64_t frame_bytes = FrameBytes(image_base, entry);
		if (frame_bytes < 0 || frame_bytes > static_cast<int64_t>(stack_high - floor)) break;
		uint64_t base = context.Rsp;
		if (frame_reg != 0) {
			const uint64_t fp_base = regs[frame_reg] - 16u * static_cast<uint64_t>(frame_byte >> 4u);
			base                   = std::max(base, fp_base);
		}
		if (base < floor || stack_high - base < static_cast<uint64_t>(frame_bytes) + 8u) break;
		const uint64_t rsp_before   = context.Rsp;
		void*          handler_data = nullptr;
		DWORD64        establisher  = 0;
		RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, context.Rip, entry, &context, &handler_data,
		                 &establisher, nullptr);
		if (context.Rsp <= rsp_before) break;
	}
	return depth;
}

// Seconds since this process was created. The game's NHL27FPS t (SDL ticks) starts a fraction of a second later.
double UptimeSeconds() {
	static const uint64_t created = [] {
		FILETIME c {};
		FILETIME e {};
		FILETIME k {};
		FILETIME u {};
		GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
		return (static_cast<uint64_t>(c.dwHighDateTime) << 32u) | c.dwLowDateTime;
	}();
	FILETIME now {};
	GetSystemTimePreciseAsFileTime(&now);
	const uint64_t n = (static_cast<uint64_t>(now.dwHighDateTime) << 32u) | now.dwLowDateTime;
	return n > created ? static_cast<double>(n - created) / 1e7 : 0.0;
}

struct SampleWindow {
	double from = 0.0;
	double to   = 0.0;
};

// KYTY_PERF_SAMPLE_AT="130-143,184-191": sample only inside these uptime windows (seconds). Unset: always.
std::vector<SampleWindow> SampleWindows() {
	std::vector<SampleWindow> windows;
	const char*               p = std::getenv("KYTY_PERF_SAMPLE_AT");
	while (p != nullptr && *p != '\0') {
		char*        end  = nullptr;
		const double from = std::strtod(p, &end);
		if (end == p || *end != '-') break;
		p               = end + 1;
		const double to = std::strtod(p, &end);
		if (end == p) break;
		if (to > from) windows.push_back({from, to});
		p = end;
		if (*p == ',') p++;
	}
	return windows;
}

void Run() {
	// KYTY_PERF_SAMPLE_MS: print interval (default 10000 ms). A block is also printed when a window ends.
	int64_t interval_ms = 10000;
	if (const char* value = std::getenv("KYTY_PERF_SAMPLE_MS"); value != nullptr && std::atoll(value) >= 100) {
		interval_ms = std::atoll(value);
	}
	const auto windows = SampleWindows();
	std::printf("NHL27SAMPLE: interval_ms=%lld windows=%zu\n", static_cast<long long>(interval_ms), windows.size());
	const auto in_window = [&](double up) {
		if (windows.empty()) return true;
		for (const auto& w: windows) {
			if (up >= w.from && up < w.to) return true;
		}
		return false;
	};
	// KYTY_PERF_SAMPLE_HITCH="33-120": count only the samples inside slow frames of that length (ms). The
	// samples of the last second wait in a ring until the frame they belong to has ended.
	double hitch_from = 0.0;
	double hitch_to   = 0.0;
	if (const char* value = std::getenv("KYTY_PERF_SAMPLE_HITCH"); value != nullptr) {
		char* end  = nullptr;
		hitch_from = std::strtod(value, &end);
		hitch_to   = *end == '-' ? std::strtod(end + 1, nullptr) : 1e9;
	}
	struct Kept {
		uint64_t                             ns     = 0;
		int                                  target = 0;
		int                                  depth  = 0;
		std::array<uint64_t, MaxFrames>      functions {};
	};
	std::vector<Kept> ring(hitch_from > 0.0 ? 8192 : 0);
	size_t            ring_next  = 0;
	uint64_t          hitch_seen = 0;
	uint64_t          hitches    = 0;
	bool was_active = false;
	struct Counts {
		std::unordered_map<uint64_t, uint64_t> self;
		std::unordered_map<uint64_t, uint64_t> incl;
		// Caller -> callee pairs on the sampled stacks (each pair once per sample), so a function's
		// time can be split by who called it.
		struct Edge {
			uint64_t from  = 0;
			uint64_t to    = 0;
			uint64_t count = 0;
		};
		std::unordered_map<uint64_t, Edge>     edges;
		uint64_t                               samples = 0;
	};
	std::array<Counts, MaxThreads> counts {};
	const auto add = [](Counts& c, const uint64_t* functions, int depth) {
		c.samples++;
		c.self[functions[0]]++;
		std::unordered_set<uint64_t> seen;
		for (int i = 0; i < depth; i++) {
			if (seen.insert(functions[i]).second) c.incl[functions[i]]++;
		}
		std::unordered_set<uint64_t> seen_edges;
		for (int i = 0; i + 1 < depth; i++) {
			const uint64_t key = functions[i + 1] ^ (functions[i] * 0x9E3779B97F4A7C15ull);
			if (!seen_edges.insert(key).second) continue;
			auto& e = c.edges[key];
			e.from  = functions[i + 1];
			e.to    = functions[i];
			e.count++;
		}
	};
	auto last = std::chrono::steady_clock::now();
	for (;;) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
		std::array<Target, MaxThreads> targets {};
		int                            n = 0;
		{
			auto&            s = GetSampler();
			std::scoped_lock guard(s.lock);
			targets = s.targets;
			n       = s.count;
		}
		const double up     = UptimeSeconds();
		const bool   active = in_window(up);
		for (int t = 0; t < n && active; t++) {
			uint64_t functions[MaxFrames] {};
			int      depth = 0;
			if (SuspendThread(targets[t].handle) == static_cast<DWORD>(-1)) continue;
			CONTEXT context {};
			context.ContextFlags = CONTEXT_FULL;
			if (GetThreadContext(targets[t].handle, &context) != 0) {
				depth = Unwind(context, targets[t].stack_high, functions);
			}
			ResumeThread(targets[t].handle);
			if (depth == 0) continue;
			if (!ring.empty()) {
				auto& kept  = ring[ring_next++ % ring.size()];
				kept.ns     = HopTrace::NowNs();
				kept.target = t;
				kept.depth  = depth;
				std::copy(functions, functions + MaxFrames, kept.functions.begin());
				continue;
			}
			add(counts[t], functions, depth);
		}
		if (!ring.empty()) {
			if (const auto end = HopTrace::g_slow_frame_end.load(std::memory_order_acquire); end != hitch_seen) {
				hitch_seen        = end;
				const auto length = HopTrace::g_slow_frame_ns.load(std::memory_order_relaxed);
				const auto ms     = static_cast<double>(length) / 1e6;
				if (ms >= hitch_from && ms <= hitch_to) {
					hitches++;
					for (const auto& kept: ring) {
						if (kept.depth != 0 && kept.ns >= end - length && kept.ns < end) {
							add(counts[kept.target], kept.functions.data(), kept.depth);
						}
					}
				}
			}
		}
		const auto now      = std::chrono::steady_clock::now();
		const bool window_end = was_active && !active;
		was_active            = active;
		if (!window_end && (!active || now - last < std::chrono::milliseconds(interval_ms))) {
			if (!active) last = now;
			continue;
		}
		last = now;
		for (int t = 0; t < n; t++) {
			auto& c = counts[t];
			if (c.samples == 0) continue;
			const auto print = [&](const char* kind, const std::unordered_map<uint64_t, uint64_t>& map, size_t top) {
				std::vector<std::pair<uint64_t, uint64_t>> sorted(map.begin(), map.end());
				std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
				for (size_t i = 0; i < sorted.size() && i < top; i++) {
					std::printf("NHL27SAMPLE: thread=%s %s %.1f%% addr=0x%" PRIx64 "\n", targets[t].name, kind,
					            100.0 * static_cast<double>(sorted[i].second) / static_cast<double>(c.samples),
					            sorted[i].first);
				}
			};
			std::printf("NHL27SAMPLE: thread=%s samples=%" PRIu64 " up=%.2f hitches=%" PRIu64 "\n", targets[t].name, c.samples, up, hitches);
			print("self", c.self, 30);
			print("incl", c.incl, 80);
			{
				std::vector<const Counts::Edge*> sorted;
				sorted.reserve(c.edges.size());
				for (const auto& [key, e]: c.edges) sorted.push_back(&e);
				std::sort(sorted.begin(), sorted.end(), [](const auto* a, const auto* b) { return a->count > b->count; });
				for (size_t i = 0; i < sorted.size() && i < 150; i++) {
					std::printf("NHL27SAMPLE: thread=%s edge %.1f%% from=0x%" PRIx64 " to=0x%" PRIx64 "\n", targets[t].name,
					            100.0 * static_cast<double>(sorted[i]->count) / static_cast<double>(c.samples),
					            sorted[i]->from, sorted[i]->to);
				}
			}
			c = Counts {};
		}
		std::fflush(stdout);
	}
}

} // namespace

bool HopStacksEnabled() noexcept {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_HOP_STACKS");
		return value != nullptr && value[0] == '1';
	}();
	return enabled;
}

int TakeStageStacks(StageStack* out) noexcept {
	if (!HopStacksEnabled()) return 0;
	std::array<Target, MaxThreads> targets {};
	int                            count = 0;
	{
		auto&            s = GetSampler();
		std::scoped_lock guard(s.lock);
		targets = s.targets;
		count   = s.count;
	}
	for (int t = 0; t < count; t++) {
		auto& stack    = out[t];
		stack          = {.name = targets[static_cast<size_t>(t)].name};
		HANDLE  handle = targets[static_cast<size_t>(t)].handle;
		ULONG64 cycles = 0;
		(void)QueryThreadCycleTime(handle, &cycles);
		stack.cycles   = cycles;
		stack.priority = GetThreadPriority(handle);
		uint64_t functions[MaxFrames] {};
		int      depth = 0;
		if (SuspendThread(handle) == static_cast<DWORD>(-1)) continue;
		CONTEXT context {};
		context.ContextFlags = CONTEXT_FULL;
		if (GetThreadContext(handle, &context) != 0) {
			depth = Unwind(context, targets[static_cast<size_t>(t)].stack_high, functions);
		}
		ResumeThread(handle);
		for (; stack.depth < depth && stack.depth < StageStack::MaxDepth; stack.depth++) {
			stack.functions[stack.depth] = functions[stack.depth];
		}
	}
	return count;
}

int TakeThreadStates(char* text, size_t size) noexcept {
	if (!HopStacksEnabled() || size == 0) return 0;
	text[0] = '\0';
	using Query              = LONG(WINAPI*)(ULONG, PVOID, ULONG, PULONG);
	static const auto query  = reinterpret_cast<Query>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQuerySystemInformation")));
	static std::mutex             lock;
	static std::vector<std::byte> buffer;
	if (query == nullptr) return 0;
	const std::unique_lock guard(lock, std::try_to_lock);
	if (!guard.owns_lock()) return 0;
	if (buffer.empty()) buffer.resize(4u << 20u);
	ULONG      needed = 0;
	const auto status = query(SystemProcessInformation, buffer.data(), static_cast<ULONG>(buffer.size()), &needed);
	if (status != 0) {
		if (needed > buffer.size()) buffer.resize(needed + (1u << 20u));
		return 0;
	}
	static constexpr const char* state_names[] = {"init", "ready", "running", "standby", "ended", "waiting", "transition", "deferred", "gate", "wswap"};
	const auto                   state_name    = [](ULONG state) { return state < std::size(state_names) ? state_names[state] : "?"; };
	struct Stage {
		const char* name = nullptr;
		DWORD       id   = 0;
	};
	std::array<Stage, MaxThreads> stages {};
	int                           count = 0;
	{
		auto&            s = GetSampler();
		std::scoped_lock sampler(s.lock);
		count = s.count;
		for (int t = 0; t < count; t++) {
			stages[static_cast<size_t>(t)] = {s.targets[static_cast<size_t>(t)].name, GetThreadId(s.targets[static_cast<size_t>(t)].handle)};
		}
	}
	char       others[1024];
	int        others_used = 0;
	int        others_seen = 0;
	int        used        = 0;
	const auto self        = GetCurrentProcessId();
	const auto room        = [](int at, size_t total) { return at < static_cast<int>(total) - 80; };
	others[0]              = '\0';
	for (const std::byte* at = buffer.data();;) {
		const auto* process = reinterpret_cast<const SYSTEM_PROCESS_INFORMATION*>(at);
		const auto* threads = reinterpret_cast<const SYSTEM_THREAD_INFORMATION*>(process + 1);
		const auto  id      = static_cast<DWORD>(reinterpret_cast<uintptr_t>(process->UniqueProcessId));
		for (ULONG i = 0; id != 0 && i < process->NumberOfThreads; i++) {
			const auto& thread    = threads[i];
			const auto  thread_id = static_cast<DWORD>(reinterpret_cast<uintptr_t>(thread.ClientId.UniqueThread));
			const char* stage     = nullptr;
			for (int t = 0; id == self && t < count; t++) {
				if (stages[static_cast<size_t>(t)].id == thread_id) stage = stages[static_cast<size_t>(t)].name;
			}
			if (stage != nullptr) {
				if (room(used, size)) {
					used += std::snprintf(text + used, size - static_cast<size_t>(used), " %s=%s/%lu/p%ld", stage,
					                      state_name(thread.ThreadState), thread.WaitReason, thread.Priority);
				}
				continue;
			}
			if (thread.ThreadState == 5 || thread.ThreadState == 4 || thread.ThreadState == 0 || thread.Priority < 10) continue;
			others_seen++;
			if (!room(others_used, sizeof(others))) continue;
			char       name[29] = "System";
			const auto letters  = std::min<size_t>(process->ImageName.Length / sizeof(wchar_t), sizeof(name) - 1);
			for (size_t n = 0; process->ImageName.Buffer != nullptr && n < letters; n++) {
				const auto letter = process->ImageName.Buffer[n];
				name[n]           = letter > 32 && letter < 127 ? static_cast<char>(letter) : '_';
				name[n + 1]       = 0;
			}
			others_used += std::snprintf(others + others_used, sizeof(others) - static_cast<size_t>(others_used), " %s=%s/p%ld", name,
			                             state_name(thread.ThreadState), thread.Priority);
		}
		if (process->NextEntryOffset == 0) break;
		at += process->NextEntryOffset;
	}
	if (room(used, size)) {
		used += std::snprintf(text + used, size - static_cast<size_t>(used), " | others %d:%.*s", others_seen,
		                      static_cast<int>(size) - used - 40, others);
	}
	return used;
}

void PrintStageStacks(const StageStack* first, const StageStack* second, int count, double ms) noexcept {
	for (int t = 0; t < count; t++) {
		for (int pass = 0; pass < 2; pass++) {
			const auto& stack = pass == 0 ? first[t] : second[t];
			char        line[1024];
			int used = std::snprintf(line, sizeof(line), "NHL27HOPSTACK %s %s prio=%d", stack.name,
			                         pass == 0 ? "first" : "second", stack.priority);
			if (pass == 1) {
				used += std::snprintf(line + used, sizeof(line) - static_cast<size_t>(used), " mcycles=%.2f in %.1f ms",
				                      static_cast<double>(second[t].cycles - first[t].cycles) / 1e6, ms);
			}
			for (int i = 0; i < stack.depth && used < static_cast<int>(sizeof(line)) - 96; i++) {
				const auto  address = stack.functions[i];
				HMODULE     module  = nullptr;
				char        path[MAX_PATH] {};
				const char* file = "?";
				if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				                       reinterpret_cast<LPCSTR>(address), &module) != 0 &&
				    GetModuleFileNameA(module, path, MAX_PATH) != 0) {
					const char* slash = std::strrchr(path, '\\');
					file              = slash != nullptr ? slash + 1 : path;
				}
				used += std::snprintf(line + used, sizeof(line) - static_cast<size_t>(used), " %.40s+0x%" PRIx64, file,
				                      address - reinterpret_cast<uint64_t>(module));
			}
			std::printf("%s\n", line);
		}
	}
	std::fflush(stdout);
}

void RegisterCurrentThread(const char* name) noexcept {
	if (!SamplingEnabled() && !HopStacksEnabled()) return;
	HANDLE handle = nullptr;
	if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &handle,
	                    THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0) == 0) {
		return;
	}
	ULONG_PTR stack_low  = 0;
	ULONG_PTR stack_high = 0;
	GetCurrentThreadStackLimits(&stack_low, &stack_high);
	auto&            s = GetSampler();
	std::scoped_lock guard(s.lock);
	if (s.count == MaxThreads) {
		CloseHandle(handle);
		return;
	}
	s.targets[static_cast<size_t>(s.count++)] = {handle, name, static_cast<uint64_t>(stack_high)};
	if (!s.started && SamplingEnabled()) {
		s.started = true;
		std::thread(Run).detach();
	}
}
#else
void RegisterCurrentThread(const char*) noexcept {}
bool HopStacksEnabled() noexcept {
	return false;
}
int TakeStageStacks(StageStack*) noexcept {
	return 0;
}
void PrintStageStacks(const StageStack*, const StageStack*, int, double) noexcept {}
int  TakeThreadStates(char*, size_t) noexcept {
	return 0;
}
#endif

} // namespace Common::Sampler
