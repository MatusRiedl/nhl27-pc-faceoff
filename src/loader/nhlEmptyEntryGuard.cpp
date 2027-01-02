#include "loader/nhlEmptyEntryGuard.h"

#include "common/common.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#include <windows.h> // IWYU pragma: keep
#endif

namespace Loader::NhlEmptyEntryGuard {

namespace {

// What the copy loop reads in place of an empty entry. The instruction needs it aligned.
alignas(32) constinit const std::array<uint8_t, 32> g_no_resource {};

std::array<std::atomic<uint64_t>, PLACES> g_count {};

template <size_t N>
bool Code(uint64_t address, const uint8_t (&bytes)[N], ReadFn read) {
	uint8_t at[N] {};
	return read(address, at, N) && std::memcmp(at, bytes, N) == 0;
}

} // namespace

int Resolve(Registers* r, uint64_t address, ReadFn read) {
	switch (r->pc) {
		case PICTURE_PC: {
			static constexpr uint8_t fault[] = {0x48, 0x8b, 0x07, 0xff, 0x50, 0x78};
			static constexpr uint8_t wait[]  = {0x48, 0x8b, 0xbb, 0xb8, 0x00, 0x00, 0x00, 0x48, 0x85, 0xff, 0x74, 0x14};
			if (address != 0 || r->rdi != 0 || !Code(PICTURE_PC, fault, read) || !Code(PICTURE_WAIT, wait, read)) {
				return -1;
			}
			r->pc = PICTURE_WAIT;
			return 0;
		}
		case DESCRIPTOR_PC: {
			static constexpr uint8_t fault[] = {0xc4, 0xc2, 0x79, 0x2a, 0x03, 0xc4, 0xc2, 0x79, 0x2a, 0x4b, 0x10};
			if (address != 0 || r->r11 != 0 || !Code(DESCRIPTOR_PC, fault, read)) {
				return -1;
			}
			r->r11 = reinterpret_cast<uint64_t>(g_no_resource.data()); // the same instruction again
			return 1;
		}
		case RELEASE_PC: {
			static constexpr uint8_t fault[] = {0x48, 0x8b, 0x40, 0x18, 0x48, 0x85, 0xc0, 0x75, 0xf4};
			static constexpr uint8_t end[]   = {0x44, 0x89, 0xf0, 0x48, 0x83, 0xc4, 0x18, 0x5b};
			// rcx is the head of the chain: only when that one is empty, not a later one.
			if (address != 0x18 || r->rax != 0 || r->rcx != 0 || !Code(RELEASE_PC, fault, read) ||
			    !Code(RELEASE_END, end, read)) {
				return -1;
			}
			r->pc = RELEASE_END;
			return 2;
		}
		// Each loop: the fault, the rest of this entry, and from PASS_NEXT on the step to the next one.
		case PASS_PC: {
			static constexpr uint8_t loop[] = {0x48, 0x8b, 0x36, 0x48, 0x8b, 0x3c, 0xce, 0x49, 0x89, 0x7e, 0x08, 0x4c,
			                                   0x89, 0x34, 0xce, 0x49, 0x83, 0xc6, 0x18, 0x49, 0x39, 0xd7, 0x75, 0xe1};
			if (address != 0 || r->rsi != 0 || !Code(PASS_PC, loop, read)) {
				return -1;
			}
			r->pc = PASS_NEXT;
			return 3;
		}
		case PASS_MAIN_PC: {
			static constexpr uint8_t loop[] = {0x48, 0x8b, 0x12, 0x48, 0x8b, 0x32, 0x49, 0x89, 0x76, 0x08, 0x4c,
			                                   0x89, 0x32, 0x49, 0x83, 0xc6, 0x18, 0x49, 0x39, 0xcf, 0x75, 0xe3};
			if (address != 0 || r->rdx != 0 || !Code(PASS_MAIN_PC, loop, read)) {
				return -1;
			}
			r->pc = PASS_MAIN_NEXT;
			return 3;
		}
		default: return -1;
	}
}

uint64_t Count(int place) {
	return place >= 0 && place < PLACES ? g_count[static_cast<size_t>(place)].load() : 0;
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS

static bool ReadOwn(uint64_t address, void* out, uint64_t size) {
	SIZE_T got = 0;
	return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), out, size, &got) != 0 &&
	       got == size;
}

static LONG WINAPI Filter(PEXCEPTION_POINTERS info) {
	auto* c = info->ContextRecord;
	if (c->Rip != PICTURE_PC && c->Rip != DESCRIPTOR_PC && c->Rip != RELEASE_PC && c->Rip != PASS_PC &&
	    c->Rip != PASS_MAIN_PC) {
		return EXCEPTION_CONTINUE_SEARCH;
	}
	const auto* record = info->ExceptionRecord;
	if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record->ExceptionInformation[0] != 0) {
		return EXCEPTION_CONTINUE_SEARCH;
	}
	Registers r {c->Rip, c->Rax, c->Rcx, c->Rdi, c->R11, c->Rsi, c->Rdx};
	const int place = Resolve(&r, record->ExceptionInformation[1], ReadOwn);
	if (place < 0) {
		return EXCEPTION_CONTINUE_SEARCH;
	}
	c->Rip = r.pc;
	c->R11 = r.r11;
	const uint64_t n = g_count[static_cast<size_t>(place)].fetch_add(1) + 1;
	if (n <= 8 || (n & (n - 1)) == 0) {
		static constexpr const char* names[PLACES] = {"picture without an image", "view entry without a resource",
		                                              "release of a missing object", "drawing pass without a list"};
		std::printf("NHL27EMPTYENTRY: %s passed n=%llu\n", names[place], static_cast<unsigned long long>(n));
		std::fflush(stdout);
	}
	return EXCEPTION_CONTINUE_EXECUTION;
}

bool Install() noexcept {
	static const bool installed = [] {
		const char* value = std::getenv("KYTY_NHL_EMPTY_ENTRY_GUARD");
		return (value == nullptr || value[0] != '0') && AddVectoredExceptionHandler(1, Filter) != nullptr;
	}();
	return installed;
}

#else

bool Install() noexcept {
	return false;
}

#endif

} // namespace Loader::NhlEmptyEntryGuard
