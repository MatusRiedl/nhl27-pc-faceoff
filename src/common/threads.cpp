#include "common/threads.h"

#include "common/assert.h"
#include "common/hitchWhy.h"
#include "common/spscQueue.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>             // IWYU pragma: keep
#include <condition_variable> // IWYU pragma: keep
#include <mutex>

// macOS has no clock_nanosleep.
#if KYTY_PLATFORM != KYTY_PLATFORM_WINDOWS && !defined(__APPLE__)
#define KYTY_POSIX_HIGH_RES_SLEEP
#include <ctime>
#endif

#include <sstream>
#include <string>
#include <thread>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#include <windows.h> // IWYU pragma: keep
// IWYU pragma: no_include <winbase.h>
constexpr DWORD KYTY_CS_SPIN_COUNT = 4000;

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

static void SleepHighResolution100ns(uint64_t units_100ns) {
	if (units_100ns == 0) {
		return;
	}

	thread_local HANDLE timer = CreateWaitableTimerExW(
	    nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
	if (timer == nullptr) {
		thread_local HANDLE fallback_timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
		timer                              = fallback_timer;
	}

	if (timer != nullptr) {
		LARGE_INTEGER due_time {};
		due_time.QuadPart = -static_cast<LONGLONG>(units_100ns);
		if (SetWaitableTimerEx(timer, &due_time, 0, nullptr, nullptr, nullptr, 0) != 0) {
			WaitForSingleObject(timer, INFINITE);
			return;
		}
	}

	std::this_thread::sleep_for(std::chrono::nanoseconds(units_100ns * 100));
}

// IWYU pragma: no_include <minwindef.h>
// IWYU pragma: no_include <synchapi.h>
// IWYU pragma: no_include <minwinbase.h>
// IWYU pragma: no_include <__mutex_base>
// IWYU pragma: no_include <__threading_support>
// IWYU pragma: no_include <errhandlingapi.h>
// IWYU pragma: no_include <winerror.h>

using InitializeConditionVariable_func_t = /*WINBASEAPI*/ VOID WINAPI (*)(PCONDITION_VARIABLE);
using WakeConditionVariable_func_t    = /*WINBASEAPI*/ VOID       WINAPI (*)(PCONDITION_VARIABLE);
using WakeAllConditionVariable_func_t = /*WINBASEAPI*/ VOID    WINAPI (*)(PCONDITION_VARIABLE);
using SleepConditionVariableCS_func_t = /*WINBASEAPI*/ BOOL    WINAPI (*)(PCONDITION_VARIABLE,
                                                                          PCRITICAL_SECTION, DWORD);

static InitializeConditionVariable_func_t ResolveInitializeConditionVariable() {
	if (HMODULE h = GetModuleHandle("KernelBase"); h != nullptr) // @suppress("Invalid arguments")
	{
		return reinterpret_cast<InitializeConditionVariable_func_t>(
		    GetProcAddress(h, "InitializeConditionVariable"));
	}
	return nullptr;
}
static WakeConditionVariable_func_t ResolveWakeConditionVariable() {
	if (HMODULE h = GetModuleHandle("KernelBase"); h != nullptr) // @suppress("Invalid arguments")
	{
		return reinterpret_cast<WakeConditionVariable_func_t>(
		    GetProcAddress(h, "WakeConditionVariable"));
	}
	return nullptr;
}
static WakeAllConditionVariable_func_t ResolveWakeAllConditionVariable() {
	if (HMODULE h = GetModuleHandle("KernelBase"); h != nullptr) // @suppress("Invalid arguments")
	{
		return reinterpret_cast<WakeAllConditionVariable_func_t>(
		    GetProcAddress(h, "WakeAllConditionVariable"));
	}
	return nullptr;
}
static SleepConditionVariableCS_func_t ResolveSleepConditionVariableCS() {
	if (HMODULE h = GetModuleHandle("KernelBase"); h != nullptr) // @suppress("Invalid arguments")
	{
		return reinterpret_cast<SleepConditionVariableCS_func_t>(
		    GetProcAddress(h, "SleepConditionVariableCS"));
	}
	return nullptr;
}

#endif

#ifdef KYTY_POSIX_HIGH_RES_SLEEP
// An absolute deadline preserves the requested sleep across signal interruptions.
static void SleepHighResolutionNanos(uint64_t nanos) {
	if (nanos == 0) {
		return;
	}

	constexpr uint64_t NANOS_PER_SEC = 1000000000;

	timespec deadline {};
	if (clock_gettime(CLOCK_MONOTONIC, &deadline) != 0) {
		std::this_thread::sleep_for(std::chrono::nanoseconds(nanos));
		return;
	}

	auto target_nsec = static_cast<uint64_t>(deadline.tv_nsec) + nanos;
	deadline.tv_sec += static_cast<time_t>(target_nsec / NANOS_PER_SEC);
	deadline.tv_nsec = static_cast<long>(target_nsec % NANOS_PER_SEC);

	while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, nullptr) == EINTR) {
	}
}
#endif

namespace Common {

using thread_id_t = std::thread::id;

struct MutexPrivate {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	MutexPrivate() { InitializeCriticalSectionAndSpinCount(&m_cs, KYTY_CS_SPIN_COUNT); }
	~MutexPrivate() { DeleteCriticalSection(&m_cs); }
	KYTY_CLASS_NO_COPY(MutexPrivate);
	CRITICAL_SECTION m_cs {};
#else
	std::recursive_mutex m_mutex;
#endif
};

struct CondVarPrivate {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	CondVarPrivate() {
		static auto func = ResolveInitializeConditionVariable();
		EXIT_NOT_IMPLEMENTED(func == nullptr);
		func(&m_cv);
	}
	~CondVarPrivate() = default;
	KYTY_CLASS_NO_COPY(CondVarPrivate);
	CONDITION_VARIABLE m_cv {};
#else
	std::condition_variable_any m_cv;
#endif
};

static wait_poll_func_t g_cond_wait_poll_callback = nullptr;

struct ThreadPrivate {
	ThreadPrivate(thread_func_t f, void* a): func(f), arg(a), m_thread(&Run, this) {}

	static void Run(ThreadPrivate* t) {
		t->unique_id = Thread::GetThreadIdUnique();
		t->started   = true;
		t->func(t->arg);
	}

	thread_func_t    func;
	void*            arg;
	std::atomic_bool finished    = false;
	std::atomic_bool auto_delete = false;
	std::atomic_bool started     = false;
	int              unique_id   = 0;
	std::thread      m_thread;
};

static thread_id_t      g_main_thread;
static int              g_main_thread_int;
static std::atomic<int> g_thread_counter = 0;

void InitializeThreads() {
	g_main_thread     = std::this_thread::get_id();
	g_main_thread_int = Thread::GetThreadIdUnique();
}

Thread::Thread(thread_func_t func, void* arg)
    : m_thread(std::make_unique<ThreadPrivate>(func, arg)) {
	while (!m_thread->started) {
		Common::Thread::SleepMicro(1000);
	}
}

Thread::~Thread() {
	EXIT_IF(!m_thread->finished && !m_thread->auto_delete);

	m_thread.reset();
}

void Thread::Join() {
	EXIT_IF(m_thread->finished || m_thread->auto_delete);

	m_thread->m_thread.join();

	m_thread->finished = true;
}

void Thread::Detach() {
	EXIT_IF(m_thread->finished || m_thread->auto_delete);

	m_thread->auto_delete = true;
	m_thread->m_thread.detach();
}

void Thread::RaiseCurrentPriority() {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
#endif
}

void Thread::RaiseProcessPriority() {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	::SetPriorityClass(::GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
#endif
}

const Thread::CpuTopology& Thread::GetCpuTopology() {
	static const CpuTopology topology = [] {
		CpuTopology result;
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		DWORD length = 0;
		(void)::GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &length);
		if (length == 0) {
			return result;
		}
		std::unique_ptr<uint8_t[]> buffer(new uint8_t[length]);
		auto* const first = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.get());
		if (::GetLogicalProcessorInformationEx(RelationProcessorCore, first, &length) == 0) {
			return result;
		}
		// Only the CPUs this process may use count: with a limit (Task Manager, a CPU tool, a test) the rules for small
		// CPUs must see a small CPU. 0 (no answer, or threads in more than one processor group) is no limit.
		DWORD_PTR process_cpus = 0;
		DWORD_PTR system_cpus  = 0;
		if (::GetProcessAffinityMask(::GetCurrentProcess(), &process_cpus, &system_cpus) == 0 || process_cpus == 0) {
			process_cpus = ~DWORD_PTR {0};
		}
		struct Core {
			uint64_t mask;
			BYTE     efficiency;
		};
		Core     cores[64] {};
		uint32_t count       = 0;
		BYTE     fastest     = 0;
		BYTE     slowest     = 0xff;
		for (DWORD at = 0; at < length;) {
			const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.get() + at);
			if (info->Size == 0) {
				break;
			}
			at += info->Size;
			if (info->Relationship != RelationProcessorCore || info->Processor.GroupCount == 0 ||
			    info->Processor.GroupMask[0].Group != 0 || info->Processor.GroupMask[0].Mask == 0 || count == 64) {
				continue;
			}
			const auto mask = static_cast<uint64_t>(info->Processor.GroupMask[0].Mask & process_cpus);
			if (mask == 0) {
				continue;
			}
			cores[count++]  = {mask, info->Processor.EfficiencyClass};
			fastest         = std::max(fastest, info->Processor.EfficiencyClass);
			slowest         = std::min(slowest, info->Processor.EfficiencyClass);
			result.logical += static_cast<uint32_t>(std::popcount(mask));
			for (auto bits = mask; bits != 0; bits &= bits - 1) {
				result.core_mask[std::countr_zero(bits)] = mask;
			}
		}
		if (count == 0) {
			return result;
		}
		std::sort(cores, cores + count, [](const Core& a, const Core& b) {
			return std::countr_zero(a.mask) < std::countr_zero(b.mask);
		});
		for (uint32_t index = 0; index < count; index++) {
			if (cores[index].efficiency == fastest) {
				result.fast_core_first[result.fast_cores++] = std::countr_zero(cores[index].mask);
			}
		}
		result.cores  = count;
		result.hybrid = fastest != slowest;
		result.valid  = true;
#endif
		return result;
	}();
	return topology;
}

// 2026-12-22, 3 cores / 6 threads, 60 fps limit, in the order A F S S F A, all with a free card: 2 ms 47.7 and 48.0 fps
// (1 % low 23.5 and 24.3), 20 us 60.0 and 60.0 (56.1 and 54.1).
uint32_t DefaultSpinMicros() noexcept {
	const auto& topology = Thread::GetCpuTopology();
	// 2026-12-30, changed inside one game (tools/spin_ab.py, two games each), 2 ms against the shorter time: 6 cores /
	// 12 threads, 20 us: 88.3 -> 94.6 and 85.3 -> 91.2 fps, 1.8 cores less work; 8 cores / 16 threads, 100 us: 92.6 ->
	// 97.6 and 86.8 -> 87.7 fps, 1.2 cores less work, fewer slow frames.
	return topology.valid && topology.logical <= 12 ? 20 : 100;
}

uint32_t Thread::CompileWorkerCount(const CpuTopology& topology, const char* env, const char** rule) {
	const auto name = [&](const char* text) {
		if (rule != nullptr) {
			*rule = text;
		}
	};
	const auto digit = [](char c) { return c >= '0' && c <= '9'; };
	if (env != nullptr && digit(env[0]) && (env[1] == '\0' || (digit(env[1]) && env[2] == '\0'))) {
		const auto value = static_cast<uint32_t>(env[1] == '\0' ? env[0] - '0' : (env[0] - '0') * 10 + (env[1] - '0'));
		if (value >= 1 && value <= 16) {
			name("env");
			return value;
		}
		// "0": the fixed number of every build before 2026-11-19.
		if (value == 0) {
			name("fixed");
			return 6;
		}
	}
	if (!topology.valid || topology.cores == 0) {
		name("unknown");
		return 6;
	}
	name("cores");
	const uint32_t spare = topology.cores > 2 ? topology.cores - 2 : 0;
	return std::clamp<uint32_t>(spare, 6, 10);
}

void Thread::PinCurrent(int logical_cpu, uint64_t allowed_cpus) {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	if (logical_cpu >= 0 && logical_cpu < 64) {
		DWORD_PTR process_cpus = 0;
		DWORD_PTR system_cpus  = 0;
		if (::GetProcessAffinityMask(::GetCurrentProcess(), &process_cpus, &system_cpus) != 0 &&
		    (process_cpus & (DWORD_PTR {1} << static_cast<uint32_t>(logical_cpu))) != 0 && (allowed_cpus & process_cpus) != 0) {
			::SetThreadAffinityMask(::GetCurrentThread(), static_cast<DWORD_PTR>(allowed_cpus & process_cpus));
		}
		::SetThreadIdealProcessor(::GetCurrentThread(), static_cast<DWORD>(logical_cpu));
	}
#else
	(void)logical_cpu;
	(void)allowed_cpus;
#endif
}

void Thread::SleepMicro(uint32_t micros) {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	SleepHighResolution100ns(static_cast<uint64_t>(micros) * 10);
#elif defined(KYTY_POSIX_HIGH_RES_SLEEP)
	SleepHighResolutionNanos(static_cast<uint64_t>(micros) * 1000);
#else
	std::this_thread::sleep_for(std::chrono::microseconds(micros));
#endif
}

void Thread::SleepNano(uint64_t nanos) {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	SleepHighResolution100ns((nanos + 99) / 100);
#elif defined(KYTY_POSIX_HIGH_RES_SLEEP)
	SleepHighResolutionNanos(nanos);
#else
	std::this_thread::sleep_for(std::chrono::nanoseconds(nanos));
#endif
}

bool Thread::IsMainThread() {
	return g_main_thread == std::this_thread::get_id();
}

std::string Thread::GetId() const {
	std::stringstream ss;
	ss << m_thread->m_thread.get_id();
	return ss.str();
}

int Thread::GetUniqueId() const {
	return m_thread->unique_id;
}

std::string Thread::GetThreadId() {
	std::stringstream ss;
	ss << std::this_thread::get_id();
	return ss.str();
}

Mutex::Mutex(): m_mutex(std::make_unique<MutexPrivate>()) {}

Mutex::~Mutex() {
	m_mutex.reset();
}

void Mutex::Lock() {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	EnterCriticalSection(&m_mutex->m_cs);
#else
	m_mutex->m_mutex.lock();
#endif
}

void Mutex::Unlock() {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	LeaveCriticalSection(&m_mutex->m_cs);
#else
	m_mutex->m_mutex.unlock();
#endif
}

bool Mutex::TryLock() {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	return (TryEnterCriticalSection(&m_mutex->m_cs) != 0);
#else
	return m_mutex->m_mutex.try_lock();
#endif
}

CondVar::CondVar(): m_cond_var(std::make_unique<CondVarPrivate>()) {}

CondVar::~CondVar() {
	m_cond_var.reset();
}

void CondVar::Wait(Mutex* mutex) {
#if KYTY_PLATFORM != KYTY_PLATFORM_WINDOWS
	std::unique_lock<std::recursive_mutex> cpp_lock(mutex->m_mutex->m_mutex, std::adopt_lock_t());
#endif
	auto poll_callback = [&] {
		auto* callback = g_cond_wait_poll_callback;
		if (callback == nullptr) {
			return;
		}
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		LeaveCriticalSection(&mutex->m_mutex->m_cs);
		callback();
		EnterCriticalSection(&mutex->m_mutex->m_cs);
#else
		cpp_lock.unlock();
		callback();
		cpp_lock.lock();
#endif
	};
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	static auto func = ResolveSleepConditionVariableCS();
	EXIT_NOT_IMPLEMENTED(func == nullptr);
	if (g_cond_wait_poll_callback == nullptr) {
		func(&m_cond_var->m_cv, &mutex->m_mutex->m_cs, INFINITE);
	} else {
		if (func(&m_cond_var->m_cv, &mutex->m_mutex->m_cs, 10) == 0 &&
		    GetLastError() == ERROR_TIMEOUT) {
			poll_callback();
		}
	}
#else
	if (g_cond_wait_poll_callback == nullptr) {
		m_cond_var->m_cv.wait(cpp_lock);
	} else {
		if (m_cond_var->m_cv.wait_for(cpp_lock, std::chrono::microseconds(10000)) ==
		    std::cv_status::timeout) {
			poll_callback();
		}
	}
	cpp_lock.release();
#endif
}

void CondVar::SetWaitPollCallback(wait_poll_func_t callback) {
	g_cond_wait_poll_callback = callback;
}

bool CondVar::WaitFor(Mutex* mutex, uint32_t micros) {
	bool ok = false;
#if KYTY_PLATFORM != KYTY_PLATFORM_WINDOWS
	std::unique_lock<std::recursive_mutex> cpp_lock(mutex->m_mutex->m_mutex, std::adopt_lock_t());
#endif
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	static auto func = ResolveSleepConditionVariableCS();
	EXIT_NOT_IMPLEMENTED(func == nullptr);
	ok = !(func(&m_cond_var->m_cv, &mutex->m_mutex->m_cs, (micros < 1000 ? 1 : micros / 1000)) ==
	           0 &&
	       GetLastError() == ERROR_TIMEOUT);
#else
	ok = (m_cond_var->m_cv.wait_for(cpp_lock, std::chrono::microseconds(micros)) ==
	      std::cv_status::no_timeout);
	cpp_lock.release();
#endif
	return ok;
}

void CondVar::Signal() {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	static auto func = ResolveWakeConditionVariable();
	EXIT_NOT_IMPLEMENTED(func == nullptr);
	func(&m_cond_var->m_cv);
#else
	m_cond_var->m_cv.notify_one();
#endif
}

void CondVar::SignalAll() {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	static auto func = ResolveWakeAllConditionVariable();
	EXIT_NOT_IMPLEMENTED(func == nullptr);
	func(&m_cond_var->m_cv);
#else
	m_cond_var->m_cv.notify_all();
#endif
}

int Thread::GetThreadIdUnique() {
	static thread_local int tid = ++g_thread_counter;
	return tid;
}

} // namespace Common

// NHL27HITCHWHY d_cpu / c_cpu (KYTY_HITCH_CPU=1, common/hitchWhy.h). Here because this file already has
// the Windows thread calls and is linked into every target.
namespace Common::HitchWhy {

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
namespace {
// 0 the draw thread, 1 the command thread. Set by that thread, read by the presenting thread. A handle
// that is replaced stays open: the reader may still hold it.
std::atomic<HANDLE> g_cpu_thread[2] {};
} // namespace

void CpuRegisterCurrent(Role role) noexcept {
	const int index = role == Role::Draw ? 0 : (role == Role::Cp ? 1 : -1);
	if (index < 0 || !CpuEnabled()) {
		return;
	}
	HANDLE handle = nullptr;
	if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &handle,
	                    THREAD_QUERY_LIMITED_INFORMATION, FALSE, 0) == 0) {
		return;
	}
	g_cpu_thread[index].store(handle, std::memory_order_release);
}

bool CpuTake(double* draw_ms, double* cp_ms, double* cycles_per_us) noexcept {
	struct Seen {
		HANDLE   handle;
		uint64_t first_cycles, first_time; // at first sight (time: 100 ns units of kernel + user)
		uint64_t last_cycles;
	};
	static Seen seen[2] {};
	uint64_t    delta[2] {};
	bool        valid[2] {};
	uint64_t    run_cycles = 0;
	uint64_t    run_time   = 0;
	for (int i = 0; i < 2; i++) {
		HANDLE handle = g_cpu_thread[i].load(std::memory_order_acquire);
		ULONG64 cycles = 0;
		FILETIME created {}, exited {}, kernel {}, user {};
		if (handle == nullptr || QueryThreadCycleTime(handle, &cycles) == 0 ||
		    GetThreadTimes(handle, &created, &exited, &kernel, &user) == 0) {
			continue;
		}
		const auto as_u64 = [](const FILETIME& t) {
			return (static_cast<uint64_t>(t.dwHighDateTime) << 32u) | t.dwLowDateTime;
		};
		const uint64_t time = as_u64(kernel) + as_u64(user);
		auto&          s    = seen[i];
		if (s.handle != handle) {
			s = {handle, cycles, time, cycles};
			continue;
		}
		delta[i] = cycles - s.last_cycles;
		s.last_cycles = cycles;
		valid[i]      = true;
		run_cycles += cycles - s.first_cycles;
		run_time += time - s.first_time;
	}
	// 1 s of CPU together before the first result: the thread times advance in clock ticks.
	if (!valid[0] || run_time < 10000000ull || run_cycles == 0) {
		return false;
	}
	const double per_100ns = static_cast<double>(run_cycles) / static_cast<double>(run_time);
	*draw_ms               = static_cast<double>(delta[0]) / per_100ns / 1e4;
	*cp_ms                 = valid[1] ? static_cast<double>(delta[1]) / per_100ns / 1e4 : -1.0;
	*cycles_per_us         = per_100ns * 10.0;
	return true;
}
#else
void CpuRegisterCurrent(Role /*role*/) noexcept {}
bool CpuTake(double* /*draw_ms*/, double* /*cp_ms*/, double* /*cycles_per_us*/) noexcept {
	return false;
}
#endif

} // namespace Common::HitchWhy
