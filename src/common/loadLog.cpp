#include "common/loadLog.h"

#include "common/config.h"

#include <atomic>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h> // IWYU pragma: keep
// clang-format off
#include <pdh.h>
#include <pdhmsg.h>
// clang-format on

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#endif

namespace Common::LoadLog {

namespace {

std::atomic<int>      g_card {-1};
std::atomic<int>      g_other {-1};
std::atomic<int>      g_cpu {-1};
std::atomic<int>      g_pc {-1};
std::atomic<uint32_t> g_cap {0};

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS

constexpr DWORD PERIOD_MS = 5000;

// Looked up at run time: without pdh.dll or the counter (old drivers) the card numbers stay -1.
struct Pdh {
	decltype(&PdhOpenQueryW)                OpenQuery        = nullptr;
	decltype(&PdhAddEnglishCounterW)        AddCounter       = nullptr;
	decltype(&PdhCollectQueryData)          Collect          = nullptr;
	decltype(&PdhGetFormattedCounterArrayW) GetArray         = nullptr;
	decltype(&PdhCloseQuery)                CloseQuery       = nullptr;
	bool                                    ok               = false;

	Pdh() {
		const HMODULE module = LoadLibraryExW(L"pdh.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
		if (module == nullptr) {
			return;
		}
		const auto get = [module](auto& target, const char* name) {
			target = reinterpret_cast<std::remove_reference_t<decltype(target)>>(
			    reinterpret_cast<void*>(GetProcAddress(module, name)));
			return target != nullptr;
		};
		ok = get(OpenQuery, "PdhOpenQueryW") && get(AddCounter, "PdhAddEnglishCounterW") &&
		     get(Collect, "PdhCollectQueryData") && get(GetArray, "PdhGetFormattedCounterArrayW") &&
		     get(CloseQuery, "PdhCloseQuery");
	}
};

bool IsDesktop(DWORD pid) {
	const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (process == nullptr) {
		return true; // Windows' own protected processes (dwm, csrss).
	}
	wchar_t    path[MAX_PATH * 2] {};
	DWORD      size = MAX_PATH * 2;
	const bool ok   = QueryFullProcessImageNameW(process, 0, path, &size) != FALSE;
	CloseHandle(process);
	const std::wstring name(path);
	return !ok || name.ends_with(L"\\dwm.exe") || name.ends_with(L"\\csrss.exe");
}

// The instance name is "pid_123_luid_0x..._0x..._phys_0_eng_0_engtype_3D": one per program and engine.
void ReadCard(const Pdh& pdh, PDH_HCOUNTER counter) {
	DWORD bytes = 0;
	DWORD count = 0;
	if (pdh.GetArray(counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &bytes, &count, nullptr) != PDH_MORE_DATA) {
		return;
	}
	std::vector<std::byte> buffer(bytes);
	auto*                  items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());
	if (pdh.GetArray(counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &bytes, &count, items) != ERROR_SUCCESS) {
		return;
	}
	std::unordered_map<DWORD, double> busiest;
	for (DWORD i = 0; i < count; i++) {
		if (items[i].szName == nullptr || std::wcsncmp(items[i].szName, L"pid_", 4) != 0 ||
		    items[i].FmtValue.CStatus != ERROR_SUCCESS || items[i].FmtValue.doubleValue < 0.5) {
			continue;
		}
		auto& value = busiest[std::wcstoul(items[i].szName + 4, nullptr, 10)];
		value       = std::max(value, items[i].FmtValue.doubleValue);
	}
	double own   = 0.0;
	double other = 0.0;
	for (const auto& [pid, value]: busiest) {
		if (pid == GetCurrentProcessId()) {
			own = value;
		} else if (value >= 2.0 && !IsDesktop(pid)) {
			other += value;
		}
	}
	g_card.store(static_cast<int>(std::min(own, 100.0) + 0.5), std::memory_order_relaxed);
	g_other.store(static_cast<int>(std::min(other, 100.0) + 0.5), std::memory_order_relaxed);
}

uint64_t Ticks(const FILETIME& time) {
	return (static_cast<uint64_t>(time.dwHighDateTime) << 32u) | time.dwLowDateTime;
}

struct CpuTimes {
	uint64_t own  = 0; // All in 100 ns.
	uint64_t idle = 0;
	uint64_t all  = 0;
	uint64_t wall = 0;
};

CpuTimes ReadCpu() {
	CpuTimes out;
	FILETIME created {};
	FILETIME exited {};
	FILETIME kernel {};
	FILETIME user {};
	FILETIME idle {};
	if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user) != FALSE) {
		out.own = Ticks(kernel) + Ticks(user);
	}
	if (GetSystemTimes(&idle, &kernel, &user) != FALSE) {
		out.idle = Ticks(idle);
		out.all  = Ticks(kernel) + Ticks(user); // Kernel time includes the idle time.
	}
	GetSystemTimeAsFileTime(&created);
	out.wall = Ticks(created);
	return out;
}

int AllowedCpus() {
	DWORD_PTR process = 0;
	DWORD_PTR system  = 0;
	if (GetProcessAffinityMask(GetCurrentProcess(), &process, &system) != FALSE && process != 0) {
		return static_cast<int>(__popcnt64(process));
	}
	return static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
}

void Run() {
	SetThreadDescription(GetCurrentThread(), L"LoadLog");
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
	const Pdh  pdh;
	const auto begin = std::chrono::steady_clock::now();
	const int  cpus  = AllowedCpus();
	CpuTimes   last  = ReadCpu();
	for (;;) {
		// A new query each time: it lists the programs that run now.
		PDH_HQUERY   query   = nullptr;
		PDH_HCOUNTER counter = nullptr;
		const bool   card    = pdh.ok && pdh.OpenQuery(nullptr, 0, &query) == ERROR_SUCCESS &&
		                  pdh.AddCounter(query, L"\\GPU Engine(*)\\Utilization Percentage", 0, &counter) ==
		                      ERROR_SUCCESS &&
		                  pdh.Collect(query) == ERROR_SUCCESS;
		Sleep(PERIOD_MS);
		if (card && pdh.Collect(query) == ERROR_SUCCESS) {
			ReadCard(pdh, counter);
		}
		if (query != nullptr) {
			pdh.CloseQuery(query);
		}
		const auto now = ReadCpu();
		if (now.wall > last.wall && now.all > last.all) {
			const double own = static_cast<double>(now.own - last.own) * 100.0 /
			                   (static_cast<double>(now.wall - last.wall) * cpus);
			const double pc  = 100.0 - static_cast<double>(now.idle - last.idle) * 100.0 /
			                              static_cast<double>(now.all - last.all);
			g_cpu.store(static_cast<int>(std::clamp(own, 0.0, 100.0) + 0.5), std::memory_order_relaxed);
			g_pc.store(static_cast<int>(std::clamp(pc, 0.0, 100.0) + 0.5), std::memory_order_relaxed);
		}
		last            = now;
		const auto load = Latest();
		std::printf("NHL27LOAD t=%lld card=%d other=%d cpu=%d pc=%d cap=%u\n",
		            static_cast<long long>(
		                std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - begin)
		                    .count()),
		            load.card, load.other, load.cpu, load.pc, Cap());
	}
}

#endif

} // namespace

void Start() {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	const char* value = std::getenv("KYTY_LOAD_LOG");
	if (value != nullptr && value[0] == '0') {
		return;
	}
	std::thread(Run).detach();
#endif
}

Load Latest() noexcept {
	return {g_card.load(std::memory_order_relaxed), g_other.load(std::memory_order_relaxed),
	        g_cpu.load(std::memory_order_relaxed), g_pc.load(std::memory_order_relaxed)};
}

void SetCap(uint32_t hz) noexcept {
	g_cap.store(hz, std::memory_order_relaxed);
}

uint32_t Cap() noexcept {
	return g_cap.load(std::memory_order_relaxed);
}

Limit LimitedBy(double fps, uint32_t cap, const Load& load) noexcept {
	if (cap != 0 && fps >= cap * 0.95) {
		return Limit::Cap;
	}
	if (load.card < 0) {
		return Limit::Unknown;
	}
	if (load.other >= 15 && load.card + load.other >= 85) {
		return Limit::OtherPrograms;
	}
	return load.card >= 88 ? Limit::Card : Limit::Processor;
}

} // namespace Common::LoadLog
