#ifndef KYTY_COMMON_HOP_TRACE_H_
#define KYTY_COMMON_HOP_TRACE_H_

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>

// What the pipeline threads and the Vulkan queue do right now, always on: a few relaxed stores, no
// output of its own. Two readers:
//
//   NHL27HITCHWHY pres= acq= qlock= qsub=   the longest vkQueuePresentKHR, vkAcquireNextImageKHR, wait
//                 for the queue lock before a submit, and vkQueueSubmit that ended in the frame (ms).
//   NHL27HOP      a game thread waited KYTY_HOP_TRACE_MS (20) or longer for a command on the draw
//                 thread (GuestGpu::SendUrgentCommandSync): where the command was, and who did what.
//
// Written for a player's report of 50 ms frames (2026-11): in each, a game thread waited 49.8 ms for
// its command while the draw thread had nothing to do. The log did not say where the command was.
namespace Common::HopTrace {

// The functions below that callers use in measured code are calls of their own: the callers keep their
// control flow, and with it their PGO profiles.
[[nodiscard]] [[gnu::noinline]] inline uint64_t NowNs() noexcept {
	return static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
	        .count());
}

// The draw thread has waited for an operation since then (0 = it runs one).
inline std::atomic<uint64_t> g_exec_idle_since {0};
// The command processor: its state (StageStats::CpState) and since when. It writes both.
inline std::atomic<uint32_t> g_cp_state {0};
inline std::atomic<uint64_t> g_cp_state_since {0};
// The last host command the command processor is about to pass on (its operation number), and when.
inline std::atomic<uint64_t> g_cp_taken_seq {0};
inline std::atomic<uint64_t> g_cp_taken_ns {0};
// The operation the resolve thread took last, and the one it resolved last (before the push).
inline std::atomic<uint64_t> g_resolve_in {0};
inline std::atomic<uint64_t> g_resolve_out {0};

// The last slow frame (NHL27HITCHWHY): when it ended and how long it was. For the sampler (KYTY_PERF_SAMPLE_HITCH).
inline std::atomic<uint64_t> g_slow_frame_ns {0};
inline std::atomic<uint64_t> g_slow_frame_end {0};

// The Vulkan call that holds the queue lock.
enum class QueueOp : uint32_t { None, Submit, Present, Readback };
inline std::atomic<uint32_t> g_queue_op {0};
inline std::atomic<uint64_t> g_queue_op_since {0};
inline std::atomic<uint64_t> g_acquire_since {0}; // 0 = no vkAcquireNextImageKHR runs.

// Longest since the last presented frame, in ns. HitchWhy::Frame takes them.
inline std::atomic<uint64_t> g_present_max {0};
inline std::atomic<uint64_t> g_acquire_max {0};
inline std::atomic<uint64_t> g_lock_max {0};
inline std::atomic<uint64_t> g_submit_max {0};

[[gnu::noinline]] inline void RaiseMax(std::atomic<uint64_t>& slot, uint64_t value) noexcept {
	uint64_t seen = slot.load(std::memory_order_relaxed);
	while (seen < value && !slot.compare_exchange_weak(seen, value, std::memory_order_relaxed)) {
	}
}

// The command processor is about to pass a command on as this operation.
[[gnu::noinline]] inline void NoteTaken(uint64_t sequence) noexcept {
	g_cp_taken_seq.store(sequence, std::memory_order_relaxed);
	g_cp_taken_ns.store(NowNs(), std::memory_order_relaxed);
}
[[gnu::noinline]] inline void NoteResolveIn(uint64_t sequence) noexcept { g_resolve_in.store(sequence, std::memory_order_relaxed); }
[[gnu::noinline]] inline void NoteResolveOut(uint64_t sequence) noexcept { g_resolve_out.store(sequence, std::memory_order_relaxed); }
// Sets the command processor's state and returns the one before.
[[gnu::noinline]] inline uint32_t SetCpState(uint32_t state) noexcept {
	g_cp_state_since.store(NowNs(), std::memory_order_relaxed);
	return g_cp_state.exchange(state, std::memory_order_relaxed);
}

// Around one vkQueueSubmit or vkQueuePresentKHR, with the queue lock held. asked_ns = when the thread
// asked for the lock (0 = not measured).
class QueueOpScope final {
public:
	[[gnu::noinline]] explicit QueueOpScope(QueueOp op, uint64_t asked_ns = 0) noexcept: m_start(NowNs()), m_op(op) {
		RaiseMax(g_lock_max, asked_ns != 0 ? m_start - asked_ns : 0);
		g_queue_op_since.store(m_start, std::memory_order_relaxed);
		g_queue_op.store(static_cast<uint32_t>(op), std::memory_order_relaxed);
	}
	[[gnu::noinline]] ~QueueOpScope() {
		RaiseMax(m_op == QueueOp::Present ? g_present_max : g_submit_max, NowNs() - m_start);
		g_queue_op.store(0, std::memory_order_relaxed);
	}
	QueueOpScope(const QueueOpScope&)            = delete;
	QueueOpScope& operator=(const QueueOpScope&) = delete;

private:
	uint64_t m_start;
	QueueOp  m_op;
};

// Around vkAcquireNextImageKHR.
class AcquireScope final {
public:
	AcquireScope() noexcept: m_start(NowNs()) { g_acquire_since.store(m_start, std::memory_order_relaxed); }
	~AcquireScope() {
		RaiseMax(g_acquire_max, NowNs() - m_start);
		g_acquire_since.store(0, std::memory_order_relaxed);
	}
	AcquireScope(const AcquireScope&)            = delete;
	AcquireScope& operator=(const AcquireScope&) = delete;

private:
	uint64_t m_start;
};

// KYTY_HOP_TRACE_MS=<ms>: print a hop that takes this long or longer (default 20, 0 = off).
[[nodiscard]] inline uint64_t LimitMs() noexcept {
	static const uint64_t ms = [] {
		const char* value = std::getenv("KYTY_HOP_TRACE_MS");
		return value == nullptr || value[0] == '\0' ? uint64_t {20} : static_cast<uint64_t>(std::strtoul(value, nullptr, 10));
	}();
	return ms;
}

// KYTY_URGENT_DIRECT: 1 = a game thread wakes an idle draw thread for its command itself; 0 (default) =
// through the command processor and the resolve thread, as before; ab = changes every 30 s.
enum class Direct : uint8_t { Off, On, Ab };
[[nodiscard]] inline Direct DirectMode() noexcept {
	static const Direct mode = [] {
		const char* value = std::getenv("KYTY_URGENT_DIRECT");
		if (value == nullptr) {
			return Direct::Off;
		}
		return value[0] == 'a' ? Direct::Ab : (value[0] == '1' ? Direct::On : Direct::Off);
	}();
	return mode;
}
[[nodiscard]] inline bool DirectNow(uint64_t now_ns) noexcept {
	const auto mode = DirectMode();
	return mode == Direct::On || (mode == Direct::Ab && ((now_ns / 30000000000ull) & 1u) != 0);
}

} // namespace Common::HopTrace

#endif /* KYTY_COMMON_HOP_TRACE_H_ */
