#pragma once

// How the game's mutexes wait, and how often the game's threads go to sleep. Only read or written on slow paths.
#include <atomic>
#include <cstdint>

namespace Common::LockTest {

enum Counter : uint32_t { MutexBusy, MutexSpinWon, MutexSleep, MutexHandOver, SemaSleep, SemaExtraWake, CondSleep, AddressSleep, CounterCount };

struct State {
	// Nanoseconds a thread looks at a busy mutex before it sleeps. 1: hand the mutex to the oldest waiter, as before.
	alignas(64) std::atomic<int64_t> mutex_spin_ns {1};
	alignas(64) std::atomic<uint64_t> counters[CounterCount] {};
};
static_assert(sizeof(State) == 128);

inline State g_state;

inline void Count(Counter counter) {
	g_state.counters[counter].fetch_add(1, std::memory_order_relaxed);
}

} // namespace Common::LockTest
