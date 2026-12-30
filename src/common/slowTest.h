#ifndef EMULATOR_SRC_COMMON_SLOWTEST_H_
#define EMULATOR_SRC_COMMON_SLOWTEST_H_

#include "common/hitchWhy.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <utility>

// KYTY_DBG_SLOW_TEST=1: which thread's work decides the frame time? Within one game, blocks of 40 frames
// make one kind of work a little longer (or none), in changing order. "NHL27SLOWTEST" lines give the frame
// time of each block and the time that was added; tools/loop/slow_test.py turns them into "of 1 ms more
// on this thread, so much reaches the frame", which is what 1 ms less on it can give at most.
namespace Common::SlowTest {

enum class Kind : uint32_t { None, Draw, Command, Fault, Count };

inline constexpr uint32_t Kinds       = static_cast<uint32_t>(Kind::Count);
inline constexpr uint32_t BlockFrames = 40;
inline constexpr uint32_t SkipFrames  = 6; // work queued before the change
inline std::atomic<uint32_t>                    g_active {0};
inline std::array<std::atomic<uint64_t>, Kinds> g_added_ns {};

[[nodiscard]] inline bool Enabled() noexcept {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_DBG_SLOW_TEST");
		return value != nullptr && value[0] == '1';
	}();
	return enabled;
}

[[nodiscard]] inline int64_t NowNs() noexcept {
	return std::chrono::duration_cast<std::chrono::nanoseconds>(
	           std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}

inline void Spin(Kind kind, int64_t ns) noexcept {
	if (!Enabled() || g_active.load(std::memory_order_relaxed) != static_cast<uint32_t>(kind)) {
		return;
	}
	const auto start = NowNs();
	auto       now   = start;
	while (now - start < ns) {
		now = NowNs();
	}
	g_added_ns[static_cast<uint32_t>(kind)].fetch_add(static_cast<uint64_t>(now - start), std::memory_order_relaxed);
}

// Execution thread, once a guest flip.
inline void OnFlip() noexcept {
	if (!Enabled()) {
		return;
	}
	static uint32_t                    frame = 0, position = 0, random = 0x2545f491u;
	static int64_t                     start = 0;
	static uint64_t                    added = 0;
	static std::array<uint32_t, Kinds> order {0, 1, 2, 3};
	const auto                         kind = g_active.load(std::memory_order_relaxed);
	if (!HitchWhy::InPlay()) {
		g_active.store(0, std::memory_order_relaxed);
		frame = 0;
		return;
	}
	frame++;
	if (frame == SkipFrames) {
		start = NowNs();
		added = g_added_ns[kind].load(std::memory_order_relaxed);
	} else if (frame == BlockFrames) {
		constexpr double frames = BlockFrames - SkipFrames;
		std::printf("NHL27SLOWTEST kind=%u frame_ms=%.4f added_ms=%.4f\n", kind,
		            static_cast<double>(NowNs() - start) / 1e6 / frames,
		            static_cast<double>(g_added_ns[kind].load(std::memory_order_relaxed) - added) / 1e6 / frames);
		frame = 0;
		if (++position >= Kinds) {
			position = 0;
			for (uint32_t i = Kinds - 1; i > 0; i--) {
				random ^= random << 13u;
				random ^= random >> 17u;
				random ^= random << 5u;
				std::swap(order[i], order[random % (i + 1)]);
			}
		}
		g_active.store(order[position], std::memory_order_relaxed);
	}
}

} // namespace Common::SlowTest

#endif // EMULATOR_SRC_COMMON_SLOWTEST_H_
