#include "loader/nhlStreamGuard.h"

#include "common/common.h"
#include "common/threads.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#include <windows.h> // IWYU pragma: keep
#endif

namespace Loader::NhlStreamGuard {

namespace {

std::atomic<uint64_t> g_released {0};
std::atomic<uint64_t> g_kept {0};

bool SameBytes(uint64_t address, const uint8_t* bytes, uint64_t size, ReadFn read) {
	uint8_t at[8] {};
	return size <= sizeof(at) && read(address, at, size) && std::memcmp(at, bytes, size) == 0;
}

} // namespace

bool CodeMatches(ReadFn read) {
	static constexpr uint8_t AT_FAULT[]  = {0x8b, 0xb8, 0x28, 0x04, 0x00, 0x00}; // mov edi, [rax + 0x428]
	static constexpr uint8_t AT_RETRY[]  = {0x89, 0xd9, 0x89, 0xda};             // mov ecx, ebx; mov edx, ebx
	static constexpr uint8_t AT_RETURN[] = {0x44, 0x89, 0xf0};                   // mov eax, r14d
	return SameBytes(FAULT_PC, AT_FAULT, sizeof(AT_FAULT), read) &&
	       SameBytes(RETRY_PC, AT_RETRY, sizeof(AT_RETRY), read) &&
	       SameBytes(RETURN_PC, AT_RETURN, sizeof(AT_RETURN), read);
}

bool IsOurs(const Fault& fault, ReadFn read) {
	return fault.pc == FAULT_PC && fault.address == FRAME_FIELD && fault.read && fault.rax == 0 && CodeMatches(read);
}

bool WaitForFrame(const Fault& fault, ReadFn read, uint32_t limit_ms, double* waited_ms) {
	const auto start  = std::chrono::steady_clock::now();
	uint64_t   stream = 0;
	bool       open   = false;
	if (read(fault.rbp - 0x40, &stream, sizeof(stream)) && stream != 0) {
		for (;;) {
			uint64_t frame = 0;
			if (!read(stream + FRAME_AT, &frame, sizeof(frame))) {
				break; // the stream is gone
			}
			if (frame != 0) {
				open = true;
				break;
			}
			if (std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(limit_ms)) {
				break;
			}
			Common::Thread::SleepMicro(200);
		}
	}
	if (waited_ms != nullptr) {
		*waited_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
	}
	return open;
}

Counts Totals() {
	return {g_released.load(), g_kept.load()};
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS

static bool ReadOwn(uint64_t address, void* out, uint64_t size) {
	SIZE_T got = 0;
	return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), out, size, &got) != 0 &&
	       got == size;
}

static LONG WINAPI Filter(PEXCEPTION_POINTERS info) {
	const auto* record = info->ExceptionRecord;
	auto*       c      = info->ContextRecord;
	if (c->Rip != FAULT_PC || record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) {
		return EXCEPTION_CONTINUE_SEARCH;
	}
	const Fault fault {c->Rip, record->ExceptionInformation[1], record->ExceptionInformation[0] == 0, c->Rax, c->Rbp};
	if (!IsOurs(fault, ReadOwn)) {
		return EXCEPTION_CONTINUE_SEARCH;
	}
	static std::atomic<uint64_t> last_kept {0};
	const uint64_t               now   = GetTickCount64();
	const uint64_t               kept  = last_kept.load();
	const uint32_t               limit = kept != 0 && now - kept < AGAIN_MS ? WAIT_AGAIN_MS : WAIT_MS;
	double                       ms    = 0.0;
	const bool                   open  = WaitForFrame(fault, ReadOwn, limit, &ms);
	const uint64_t               n     = (open ? g_released : g_kept).fetch_add(1) + 1;
	if (open) {
		c->Rip = RETRY_PC;
	} else {
		last_kept.store(GetTickCount64());
		c->Rip = RETURN_PC;
	}
	if (n <= 20 || n % 100 == 0) {
		std::printf("NHL27STREAMGUARD: %s handle=0x%x waited=%.2fms n=%llu\n",
		            open ? "released" : "kept (no open frame)", static_cast<uint32_t>(c->Rbx) + 2u, ms,
		            static_cast<unsigned long long>(n));
		std::fflush(stdout);
	}
	return EXCEPTION_CONTINUE_EXECUTION;
}

// The loader writes and patches the code after Install(), so look later: a second look 5 s after the first match.
static void SayState() {
	bool match = false;
	for (int i = 0; i < 60 && !match; i++) {
		std::this_thread::sleep_for(std::chrono::seconds(1));
		match = CodeMatches(ReadOwn);
	}
	if (match) {
		std::this_thread::sleep_for(std::chrono::seconds(5));
		match = CodeMatches(ReadOwn);
	}
	std::printf("NHL27STREAMGUARD: %s\n", match ? "armed" : "code differs, off");
	std::fflush(stdout);
}

bool Install() noexcept {
	static const bool installed = [] {
		const char* value = std::getenv("KYTY_NHL_STREAM_GUARD");
		if (value != nullptr && value[0] == '0') {
			return false;
		}
		if (AddVectoredExceptionHandler(1, Filter) == nullptr) {
			return false;
		}
		std::thread(SayState).detach();
		return true;
	}();
	return installed;
}

#else

bool Install() noexcept {
	return false;
}

#endif

} // namespace Loader::NhlStreamGuard
