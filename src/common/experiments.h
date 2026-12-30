#ifndef EMULATOR_SRC_COMMON_EXPERIMENTS_H_
#define EMULATOR_SRC_COMMON_EXPERIMENTS_H_

#include <atomic>
#include <cstdint>

namespace Common::Experiments {

// Startup switches that can also be changed while the emulator runs, so A/B comparisons can
// alternate inside one match instead of comparing noisy separate runs.
// Each bit starts from its KYTY_* environment variable: "1" = on, "0" = off, unset = the default
// noted below (the NHL 27 recommended set is on by default). When KYTY_EXPERIMENT_FILE names a file,
// a background thread reads a decimal mask from it every 500 ms; while the file exists its mask
// replaces the environment defaults.
//
// Features that also have a live runtime flag (common/runtimeFlags.h, flags.ctl) are NOT here:
// KYTY_GUEST_SYNC, KYTY_LONG_BUFFER_GC_AGE, KYTY_RENDER_TARGET_MEMO (flag KYTY_RT_DECODE_MEMO),
// KYTY_FAULT_COALESCE, KYTY_SPARSE_BUFFER_GC, KYTY_DIRECT_EOP_INTERRUPTS, KYTY_READBACK_QUEUE.
// Their bit numbers are reused: 13 ClockWaitAhead (now env-only KYTY_CLOCK_WAIT_AHEAD, bit 13 is GpuConditionsBothPaths), 14 ComputeUnlocked, 16 AheadUnlocked, 17 BackingReadMru, 19
// DispatchAhead, 20 BackingLookupCache. Bit 4 (once SrtJit, now env-only KYTY_SRT_JIT) is CpBackingReads,
// bit 6 (once FalseShareReads, now env-only KYTY_FALSE_SHARE_READS) is WideWriteDownloads. Bit 0 (once GuestSync) is
// EarlySubmitWriters, bit 8 (once GpuThreadPriority, then ReadbackTransfer) is RobustLoads and bit 9 (once
// ImageRecycle, unconditional since the GTA port, then ReadbackSpin) is FusedMad.
// KYTY_RESOURCE_MULTI_CACHE (16-state resource memo) is read only by the resource memo itself.
enum Bit : uint64_t {
	EarlySubmitWriters = 1u << 0u, // KYTY_EARLY_SUBMIT_WRITERS (default off; a draw/dispatch writing bytes resource reads waited for is submitted at once)
	SkipRedundantBinds = 1u << 1u, // KYTY_SKIP_REDUNDANT_BINDS (default off)
	ReadbackCompute    = 1u << 2u, // KYTY_READBACK_COMPUTE (default on; second-queue readbacks on a compute-only queue family)
	CpuCopyForward     = 1u << 3u, // KYTY_CPU_COPY_FORWARD (default off)
	RobustLoads        = 1u << 8u, // KYTY_ROBUST_LOADS (default on; storage-buffer loads without per-load exec and bounds branches, relying on robustBufferAccess2; part of shader keys; was ReadbackTransfer)
	FusedMad           = 1u << 9u, // KYTY_FUSED_MAD (default off; V_MAD/V_MAC_F32 as one fused multiply-add, part of shader keys; was ReadbackSpin)
	CpBackingReads     = 1u << 4u, // KYTY_CP_BACKING_READS (default on; command-processor reads of read-protected pages go through the execution thread and the backing store instead of faulting; was SrtJit, now env-only KYTY_SRT_JIT)
	FaultPageDirect    = 1u << 5u, // KYTY_FAULT_PAGE_DIRECT (default on; direct SRT reads and read-ahead checks of pages that faulted before use the backing)
	WideWriteDownloads = 1u << 6u, // KYTY_WIDE_WRITE_DOWNLOADS (default on; a guest store into a GPU-written page downloads the GPU-written bytes of its 64 KiB window at once; was FalseShareReads, now env-only KYTY_FALSE_SHARE_READS)
	ProgramLockSplit   = uint64_t {1} << 38u, // KYTY_PROGRAM_LOCK_SPLIT (default off; the resolve thread walks shader tables without holding the program lock; was aliased to AbPending on this bit before the 2026-10-27 fix)
	FillPatterns       = uint64_t {1} << 39u, // KYTY_FILL_PATTERNS (default off; a proven compute fill of a repeating 2-4 word pattern is remembered like a uniform fill, so color-clear decoding needs no readback; was aliased to ExecBranches on this bit before the 2026-10-27 fix, so it ran in every default build despite this comment)
	UnmapBufferWait    = uint64_t {1} << 40u, // KYTY_UNMAP_BUFFER_WAIT (default off; an unmap of GPU-written buffer bytes waits only for their writers, not for the whole GPU; was aliased to ExecBranchMemory on this bit before the 2026-10-27 fix, so it ran in every default build despite this comment)
	SrtBatchReads      = 1u << 7u, // KYTY_SRT_BATCH_READS (default on; also read by the program cache)
	DirectSrtReads     = 1u << 10u, // KYTY_DIRECT_SRT_READS (default on; SRT reads without the IR walk)
	GpuConditionsBothPaths = 1u << 13u, // KYTY_GPU_CONDITIONS_BOTH_PATHS (default on; a resource walk takes both paths of a branch on GPU-written bytes instead of waiting for them; was ClockWaitAhead, now env-only)
	ComputeUnlocked    = 1u << 14u, // KYTY_COMPUTE_UNLOCKED (default on; the execution thread materializes compute resources without the program lock)
	AheadUnlocked      = 1u << 16u, // KYTY_AHEAD_UNLOCKED (default on; the resolve thread materializes resources ahead without the program lock)
	BackingLookupCache = 1u << 20u, // KYTY_BACKING_LOOKUP_CACHE (default on; backing reads of another mapping use a per-64 KiB lookup cache)
	DispatchAhead      = 1u << 19u, // KYTY_DISPATCH_AHEAD (default on; the resolve thread resolves direct dispatches' programs ahead, as for draws)
	BackingReadMru     = 1u << 17u, // KYTY_BACKING_READ_MRU (default on; backing reads remember the thread's last two mappings, not one)
	NativeMinMax       = 1u << 11u, // KYTY_NATIVE_MINMAX (default on; f32 min/max as GLSL NMin/NMax, part of shader keys; was TextureDescCache)
	ImageLookupHint    = 1u << 12u, // KYTY_IMAGE_LOOKUP_HINT (default on; skip the region scan for known images)
	WideFaultWindows     = 1u << 15u, // KYTY_WIDE_FAULT_WINDOWS (default on; a CPU write fault releases KYTY_FAULT_COALESCE_PAGES pages, else 4; was AdaptiveResourceMemo)
	CleanFromDirect      = 1u << 18u, // KYTY_CLEAN_FROM_DIRECT (default on; strict evaluator reuses direct SRT words)
	AsyncSubmit          = 1u << 21u, // KYTY_ASYNC_SUBMIT (default off; SubmitSplitRefresh in graphicsRun.cpp reads it to pick the submit-split thresholds; the recording thread still submits)
	LazySharedWrites     = 1u << 22u, // KYTY_LAZY_SHARED_WRITES (default on; CPU stores next to few GPU-written bytes do not wait)
	NativeFp16           = 1u << 23u, // KYTY_NATIVE_FP16 (default off; f16vec2 math for packed f16 ops, needs shaderFloat16)
	FaultPageReads       = 1u << 24u, // KYTY_FAULT_PAGE_READS (default on; SRT reads of pages that faulted before use the backing)
	GpuColorClear        = 1u << 26u, // KYTY_GPU_COLOR_CLEAR (default on; fast-clear checks of GPU-written metadata on the GPU)
	ExecSelects          = 1u << 25u, // KYTY_EXEC_SELECTS (default off; drop EXEC-mask selects nobody observes, part of shader keys)
	PooledBdaBuffers     = 1u << 27u, // KYTY_POOLED_BDA_BUFFERS (default off; small device-address buffers share VMA blocks)
	AsyncGuestReads      = 1u << 28u, // KYTY_ASYNC_GUEST_READS (default on; a guest thread waits for its own readback)
	BdaDirtyRegions      = 1u << 29u, // KYTY_BDA_DIRTY_REGIONS (default on; BDA preparation syncs only CPU-written regions)
	LdsLaneSlots         = 1u << 30u, // KYTY_LDS_LANE_SLOTS (default on; per-lane LDS slots of non-compute stages as a small array, part of shader keys)
	ProtectSharedLock    = uint64_t {1} << 32u, // KYTY_PROTECT_SHARED_LOCK (default off; page-tracking protections of different pages run in parallel)
	ClockWaitPredict     = uint64_t {1} << 33u, // KYTY_CLOCK_WAIT_PREDICT (default off; WAIT_REG_MEM on a pending clock write need not wait for it)
	FalseShareAnyThread  = uint64_t {1} << 34u, // KYTY_FALSE_SHARE_ANY_THREAD (default on; CP and guest reads of clean bytes on GPU-dirty pages use the backing)
	CpCleanRegReads      = uint64_t {1} << 35u, // KYTY_CP_CLEAN_REG_READS (default off; the command processor reads clean indirect register tables from the backing)
	CpSkipIdleSpin       = uint64_t {1} << 36u, // KYTY_CP_SKIP_IDLE_SPIN (default off; work queued while the command processor waited for the execution thread starts at once, not after a 2 ms spin)
	ExecBranches         = uint64_t {1} << 53u, // KYTY_EXEC_BRANCHES (default on; runs of lane-wise instructions under one partial EXEC run in a divergent branch instead of selecting each written VGPR per lane; part of shader keys; moved from bit 39 in the 2026-10-27 collision fix, was aliased to FillPatterns)
	ExecBranchMemory     = uint64_t {1} << 54u, // KYTY_EXEC_BRANCH_MEMORY (default on; ExecBranches runs also take memory operations under their EXEC; part of shader keys; moved from bit 40 in the 2026-10-27 collision fix, was aliased to UnmapBufferWait)
	DispatchResolver     = uint64_t {1} << 41u, // KYTY_DISPATCH_RESOLVER (default off; a second resolve thread resolves dispatches ahead while the first resolves draws; was aliased to DirectGpuReads on this bit before the 2026-10-27 fix)
	BdaLoadGroups        = uint64_t {1} << 42u, // KYTY_BDA_LOAD_GROUPS (default off; consecutive DWORD loads through an address share one page lookup; part of shader keys; was aliased to AsyncReadback on this bit before the 2026-10-27 fix)
	DrawResolver         = uint64_t {1} << 43u, // KYTY_DRAW_RESOLVER (default on since 2026-10-22; earlier off for 2 guest job-thread crashes in 8 boots, since fixed causes; a second resolve thread resolves about half of the draws ahead, by shader addresses; was aliased to SpeculateStrict on this bit before the 2026-10-27 fix)
	SpeculateDirtyReads  = uint64_t {1} << 37u, // KYTY_SPECULATE_DIRTY_READS (default off; shader-table reads of GPU-written bytes the GPU keeps rewriting unchanged use the backing, checked later)
	DirectGpuReads       = uint64_t {1} << 55u, // KYTY_DIRECT_GPU_READS (default off; downloads of bytes whose GPU writer already finished read the mapped game buffer, needs the same variable at startup; moved from bit 41 in the 2026-10-27 collision fix, was aliased to DispatchResolver)
	AsyncReadback        = uint64_t {1} << 56u, // KYTY_ASYNC_READBACK (default off; a guest read whose writer has finished waits for its copy on the guest thread, not the execution thread; rewritten for v0.80; moved from bit 42 in the 2026-10-27 collision fix, was aliased to BdaLoadGroups)
	SpeculateStrict      = uint64_t {1} << 57u, // KYTY_SPECULATE_STRICT (default off; with SpeculateDirtyReads, never guess bytes that changed twice or were guessed wrong once; moved from bit 43 in the 2026-10-27 collision fix, was aliased to DrawResolver)
	AsyncReadDoneSync    = uint64_t {1} << 58u, // KYTY_ASYNC_READ_DONE_SYNC (default on since v0.6 for budgets of 8 GiB or more; with AsyncGuestReads, a guest read whose writer finished is copied on the second queue, not after the whole main queue)
	// A/B only (no environment variable): selects the code a pending change replaces.
	AbLegacy = 1u << 31u,
	// A/B only, like AbLegacy, for the changes made after it was taken (AbLegacy also turns off
	// the earlier changes it still selects).
	// Moved from bit 38 in the 2026-10-27 collision fix (was aliased to ProgramLockSplit).
	AbPending = uint64_t {1} << 52u,
	// More A/B-only bits, so that one boot can compare several pending changes (KytyPS5-toolsbmulti.sh).
	AbPending2 = uint64_t {1} << 44u,
	AbPending3 = uint64_t {1} << 45u,
	AbPending4 = uint64_t {1} << 49u,
	// KYTY_GUEST_OFF_STAGE_CORES (default on): threads without a CPU of their own (guest, driver
	// and helper threads) keep off both logical CPUs of the execution and resolve threads' cores.
	GuestOffStageCores = uint64_t {1} << 46u,
	// KYTY_GUEST_OFF_COPY_CORE (default off; with GuestOffStageCores): the host copy thread's
	// core too. Bit 47 was GuestOffStageSiblings (only the two siblings: no gain).
	GuestOffCopyCore = uint64_t {1} << 47u,
	// KYTY_GUEST_OFF_CP_CORES (default off; with GuestOffStageCores): the command processor's and
	// the recording thread's cores too.
	GuestOffCpCores = uint64_t {1} << 48u,
	// KYTY_EXEC_BRANCH_CONTINUE (default on; with ExecBranches): runs in loop continue targets
	// (loop bodies that branch back) too; part of shader keys.
	ExecBranchContinue = uint64_t {1} << 50u,
	// KYTY_F16_LANE_VIEWS (default on; with NativeFp16): scalar f16 ops read and write their
	// 16-bit lanes as halves of an f16vec2 instead of masking them out of U32s; part of shader keys.
	F16LaneViews = uint64_t {1} << 51u,
};

// Every Bit value must be unique. Six names shared bits 38-43 with other names
// (ProgramLockSplit/AbPending, FillPatterns/ExecBranches, UnmapBufferWait/
// ExecBranchMemory, DispatchResolver/DirectGpuReads, BdaLoadGroups/AsyncReadback,
// DrawResolver/SpeculateStrict), so setting one silently flipped the other —
// FillPatterns and UnmapBufferWait ran in every default build although their
// comments said "default off". The second name of each pair moved to bits 52-57
// in the 2026-10-27 fix. Add every new bit to kAllBits as well as to the enum:
// the static_assert below fails the build if two names share a bit again, and
// tests/ExperimentsTests.cpp checks the same list (including its size) at
// runtime, so adding a bit without updating the list fails the test.
inline constexpr Bit kAllBits[] = {
	EarlySubmitWriters, SkipRedundantBinds, ReadbackCompute, CpuCopyForward,
	RobustLoads, FusedMad, CpBackingReads, FaultPageDirect, WideWriteDownloads,
	ProgramLockSplit, FillPatterns, UnmapBufferWait, SrtBatchReads, DirectSrtReads,
	GpuConditionsBothPaths, ComputeUnlocked, AheadUnlocked, BackingLookupCache,
	DispatchAhead, BackingReadMru, NativeMinMax, ImageLookupHint, WideFaultWindows,
	CleanFromDirect, AsyncSubmit, LazySharedWrites, NativeFp16, FaultPageReads,
	GpuColorClear, ExecSelects, PooledBdaBuffers, AsyncGuestReads, BdaDirtyRegions,
	LdsLaneSlots, ProtectSharedLock, ClockWaitPredict, FalseShareAnyThread,
	CpCleanRegReads, CpSkipIdleSpin, ExecBranches, ExecBranchMemory,
	DispatchResolver, BdaLoadGroups, DrawResolver, SpeculateDirtyReads,
	DirectGpuReads, AsyncReadback, SpeculateStrict, AbLegacy, AbPending,
	AbPending2, AbPending3, AbPending4, GuestOffStageCores, GuestOffCopyCore,
	GuestOffCpCores, ExecBranchContinue, F16LaneViews, AsyncReadDoneSync,
};
inline constexpr bool AllBitValuesUnique() {
	for (size_t i = 0; i < sizeof(kAllBits) / sizeof(*kAllBits); ++i) {
		for (size_t j = i + 1; j < sizeof(kAllBits) / sizeof(*kAllBits); ++j) {
			if (kAllBits[i] == kAllBits[j]) return false;
		}
	}
	return true;
}
static_assert(AllBitValuesUnique(), "experiment Bit values must be unique: two names share a bit");

namespace Detail {
// The live mask; bit 63 stays set until the first use reads the environment. Enabled() runs
// millions of times per second on the GPU thread, so its fast path is inline.
inline constexpr uint64_t Uninitialized = uint64_t {1} << 63u;
extern std::atomic<uint64_t> g_mask;
[[nodiscard]] uint64_t InitMask() noexcept;
} // namespace Detail

[[nodiscard]] inline uint64_t Mask() noexcept {
	uint64_t mask = Detail::g_mask.load(std::memory_order_relaxed);
	if ((mask & Detail::Uninitialized) != 0) [[unlikely]] {
		mask = Detail::InitMask();
	}
	return mask;
}

[[nodiscard]] inline bool Enabled(Bit bit) noexcept {
	return (Mask() & bit) != 0;
}

// Called once by the buffer cache at start-up with GraphicContext::GetTotalMemoryBudget(). Under 8 GiB (cards of
// 8 GB or less) AsyncReadDoneSync goes off: v0.55's path. KYTY_ASYNC_READ_DONE_SYNC=0/1 wins. Prints NHL27READSYNC.
void SetReadDoneSyncForBudget(uint64_t budget_bytes) noexcept;

// KYTY_FALSE_SHARE_READS=1 (env only; was experiment bit 6): the old single-GPU-thread design's
// reads of clean bytes on GPU-written pages through the backing.
[[nodiscard]] bool FalseShareReads() noexcept;

// KYTY_DIRECT_GPU_READS=1 at startup: game buffers are allocated CPU-visible (Resizable BAR) and every
// submission makes its writes visible to the CPU. Fixed for the whole run; the DirectGpuReads bit
// only decides whether downloads use it.
[[nodiscard]] bool DirectGpuReadsMemory() noexcept;

// KYTY_SRT_UNION_DIRTY=1 at startup (default off): when a shader-table branch condition would need
// GPU-written bytes that are not downloaded yet, the walker does not wait for them. It treats the
// branch as "could go either way" and keeps the resources of both sides (RefreshDirectControlFlow).
[[nodiscard]] bool SrtUnionDirty() noexcept;
// Set by the walker while it evaluates such a condition: strict reads of GPU-dirty bytes then fail
// instead of downloading (TryReadBufferBacking).
inline thread_local bool g_no_wait_dirty_reads = false;

} // namespace Common::Experiments

namespace Common::Timeline {

// Debugging: KYTY_DBG_TIMELINE=<seconds> records marks from every thread for 1.5 s
// (KYTY_DBG_TIMELINE_MS) after that delay, then prints them once in time order (NHL27TL lines):
// who waits on whom in a frame.
[[nodiscard]] bool Enabled() noexcept;
void Mark(const char* what, uint64_t value = 0) noexcept;
// While recording: one "ra" mark per return address of the calling stack (up to 10 frames, the
// caller first), so a wait can be traced to its call site (symbolize with the image base).
void MarkStack() noexcept;

} // namespace Common::Timeline

namespace Common::Sampler {

// Diagnostics: KYTY_PERF_SAMPLE=1 samples the registered threads about 1000 times a second
// (suspend, read the instruction pointer, unwind) and every 10 s prints the functions they were
// in (NHL27SAMPLE self = innermost function, incl = anywhere on the stack). Addresses are
// absolute; for the exe (fixed base 0x140000000) resolve them with the linker map.
void RegisterCurrentThread(const char* name) noexcept;

// Diagnostics: KYTY_HOP_STACKS=1 also registers the threads above (without sampling them), and a long
// wait for the draw thread (NHL27HOP) prints where each of them stands and what CPU time it got.
[[nodiscard]] bool HopStacksEnabled() noexcept;

// Where the registered threads stand now. The caller must not be one of them.
struct StageStack {
	static constexpr int MaxDepth = 10;
	const char*          name     = nullptr;
	uint64_t             cycles   = 0; // QueryThreadCycleTime
	int                  priority = 0;
	int                  depth    = 0;
	uint64_t             functions[MaxDepth] {};
};
constexpr int MaxStageStacks = 12;
// The number of stacks taken (0 when off).
int  TakeStageStacks(StageStack* out) noexcept;
// The kernel's state of each registered thread now, and who else in the system runs or is ready with
// priority 10 or higher (that is what can keep a pipeline thread off its CPU), as text. Takes a few ms.
// 0 = off or failed.
int  TakeThreadStates(char* text, size_t size) noexcept;
// NHL27HOPSTACK lines: `second` was taken `ms` after `first`; both hold `count` entries.
void PrintStageStacks(const StageStack* first, const StageStack* second, int count, double ms) noexcept;

} // namespace Common::Sampler

#endif // EMULATOR_SRC_COMMON_EXPERIMENTS_H_
