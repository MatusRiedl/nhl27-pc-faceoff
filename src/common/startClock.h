#ifndef COMMON_STARTCLOCK_H_
#define COMMON_STARTCLOCK_H_

#include <chrono>
#include <cstdio>

namespace Common {

// Milliseconds since the first call (Emulator::Run calls it before anything else).
inline double StartClockMs() {
	static const auto start = std::chrono::steady_clock::now();
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

// NHL27STARTTIME: where a start spends its time (one line per step; a few lines per session).
inline void StartMark(const char* what) {
	std::printf("NHL27STARTTIME %s t=%.0f ms\n", what, StartClockMs());
	std::fflush(stdout);
}

} // namespace Common

#endif /* COMMON_STARTCLOCK_H_ */
