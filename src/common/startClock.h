#ifndef COMMON_STARTCLOCK_H_
#define COMMON_STARTCLOCK_H_

#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>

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

// What the start is doing before the game's first picture, for the window title (nullptr: nothing to say).
inline std::atomic<const char*>& StartStage() {
	static std::atomic<const char*> stage {nullptr};
	return stage;
}

// The wait for the shader start-up (the pipeline cache sets it; empty when there is none).
// Emulator::Run calls it after the game's load, before the game runs: the game then starts with
// its shaders ready, as in every build before 2026-12-13, and no thread of the game waits later.
inline std::function<void(const char*)>& ShaderStartupWait() {
	static std::function<void(const char*)> wait;
	return wait;
}

} // namespace Common

#endif /* COMMON_STARTCLOCK_H_ */
