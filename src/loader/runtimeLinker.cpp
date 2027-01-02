#include "loader/runtimeLinker.h"

#include "common/assert.h"
#include "common/common.h"
#include "common/crashReport.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/failedFiles.h"
#include "common/file.h"
#include "common/freezeDump.h"
#include "common/hostException.h"
#include "common/logging/log.h"
#include "common/platform/sysDbg.h"
#include "common/profiler.h"
#include "common/singleton.h"
#include "common/startClock.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "common/virtualMemory.h"
#include "common/experiments.h"
#include "common/nhlHeadList.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/pageManager.h"
#include "graphics/presentation/fsr/fsr2Constants.h"
#include "kernel/fileSystem.h"
#include "kernel/memory.h"
#include "kernel/pthread.h"
#include "libs/crosscreaseLive.h"
#include "libs/crosscreaseOnline.h"
#include "libs/crosscreaseSocial.h"
#include "libs/errno.h"
#include "loader/elf.h"
#include "loader/gamePatch.h"
#include "loader/guestInstructionPatcher.h"
#include "loader/jit.h"
#include "loader/nhlEmptyEntryGuard.h"
#include "loader/nhlStreamGuard.h"
#include "loader/nullSlots.h"
#include "loader/symbolDatabase.h"
#include "loader/x64InstructionEmulator.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fmt/format.h>
#include <magic_enum.hpp>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// After windows.h.
#include <tlhelp32.h>
#else
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#elif KYTY_PLATFORM == KYTY_PLATFORM_LINUX
#include <sys/uio.h>
#include <unistd.h>
#endif
#endif

namespace Libs::LibKernel {
void SetProgName(const std::string& name);
} // namespace Libs::LibKernel

namespace Loader {

namespace {

// KYTY_NHL_RES_SCALE=<0.25..2.0> (NHL 27 PPSA34063 v01.003.001 experiment): keep Frostbite's
// GameRenderSettings.ResolutionScale and ResolutionScaleMin at the given value, so the game
// renders below its 4K-display preset. The NHL preset applier rewrites both whenever a preset is
// (re)selected, so the values are re-applied periodically. Offsets come from static analysis of
// this eboot: the settings pointer slot is at eboot+0xf1ef808, the floats at +0x170 and +0xc0.
// The eboot image (and some guest heap) is mapped at its guest address without a guest-memory
// backing, so TryReadBacking/TryWriteBacking refuse it; fall back to the mapping itself once
// VirtualQuery shows the range is readable (writable for writes).
bool NhlReadGuest(uint64_t address, void* out, uint64_t size) {
	if (Libs::LibKernel::Memory::TryReadBacking(address, out, size)) return true;
	if (!Common::VirtualMemory::IsReadable(address, size)) return false;
	std::memcpy(out, reinterpret_cast<const void*>(address), size);
	return true;
}

bool NhlWriteGuest(uint64_t address, const void* data, uint64_t size) {
	if (Libs::LibKernel::Memory::TryWriteBacking(address, data, size)) return true;
	if (!Common::VirtualMemory::IsWritable(address, size)) return false;
	std::memcpy(reinterpret_cast<void*>(address), data, size);
	return true;
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
// KYTY_NHL_RES_WATCH=1 (diagnostic, logging only): hardware data watchpoints (DR0/DR1: write, 4 bytes) on
// ResolutionScale (+0x170) and ResolutionScaleMin (+0xc0) in every thread of the process. A hit logs the
// storing instruction (eboot+offset), the code bytes around it, the registers, both field values and
// eboot return addresses found on the stack. The hit does not change the values.
struct NhlWatchHit {
	std::atomic<uint64_t> seq {0};
	uint32_t              tid   = 0;
	uint32_t              which = 0;
	uint64_t              ns    = 0;
	uint64_t              rip   = 0;
	uint64_t              regs[16] {};
	float                 scale = 0.0f;
	float                 min   = 0.0f;
	uint8_t               code[64] {};
	uint64_t              ret[4] {};
};
constexpr uint32_t    NhlWatchRing      = 512;
constexpr uint64_t    NhlWatchImageSize = 0x11000000;
NhlWatchHit           g_nhl_watch_hits[NhlWatchRing];
std::atomic<uint64_t> g_nhl_watch_next {0};
uint64_t              g_nhl_watch_addr[2] {};
uint64_t              g_nhl_watch_base = 0;
std::atomic<uint32_t> g_nhl_poller_tid {0};

uint64_t NhlWatchNowNs() {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
	                                 std::chrono::steady_clock::now().time_since_epoch())
	                                 .count());
}

LONG WINAPI NhlWatchFilter(PEXCEPTION_POINTERS info) {
	if (info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) {
		return EXCEPTION_CONTINUE_SEARCH;
	}
	CONTEXT*       c     = info->ContextRecord;
	const uint32_t which = static_cast<uint32_t>(c->Dr6 & 0x3u);
	if (which == 0) {
		return EXCEPTION_CONTINUE_SEARCH;
	}
	const uint64_t n = g_nhl_watch_next.fetch_add(1, std::memory_order_relaxed);
	NhlWatchHit&   h = g_nhl_watch_hits[n % NhlWatchRing];
	h.seq.store(0, std::memory_order_relaxed);
	h.tid   = GetCurrentThreadId();
	h.which = which;
	h.ns    = NhlWatchNowNs();
	h.rip   = c->Rip;
	const uint64_t regs[16] = {c->Rax, c->Rbx, c->Rcx, c->Rdx, c->Rsi, c->Rdi, c->Rbp, c->Rsp,
	                           c->R8,  c->R9,  c->R10, c->R11, c->R12, c->R13, c->R14, c->R15};
	std::memcpy(h.regs, regs, sizeof(regs));
	std::memcpy(&h.scale, reinterpret_cast<const void*>(g_nhl_watch_addr[0]), sizeof(float));
	std::memcpy(&h.min, reinterpret_cast<const void*>(g_nhl_watch_addr[1]), sizeof(float));
	std::memset(h.code, 0, sizeof(h.code));
	if (c->Rip >= 48 && Common::VirtualMemory::IsReadable(c->Rip - 48, sizeof(h.code))) {
		std::memcpy(h.code, reinterpret_cast<const void*>(c->Rip - 48), sizeof(h.code));
	}
	std::memset(h.ret, 0, sizeof(h.ret));
	if (Common::VirtualMemory::IsReadable(c->Rsp, 0x800)) {
		uint32_t found = 0;
		for (uint64_t k = 0; k < 0x800 / 8 && found < 4; k++) {
			uint64_t q = 0;
			std::memcpy(&q, reinterpret_cast<const void*>(c->Rsp + k * 8), sizeof(q));
			if (q > g_nhl_watch_base && q < g_nhl_watch_base + NhlWatchImageSize) {
				h.ret[found++] = q;
			}
		}
	}
	h.seq.store(n + 1, std::memory_order_release);
	c->Dr6 = 0;
	return EXCEPTION_CONTINUE_EXECUTION;
}

// Arms one thread: 1 = newly armed, 2 = was already armed, 0 = failed. Nothing between SuspendThread and
// ResumeThread may allocate or print (the suspended thread can hold the heap or CRT lock).
int NhlWatchArm(DWORD tid) {
	HANDLE h = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, tid);
	if (h == nullptr) {
		return 0;
	}
	int result = 0;
	if (SuspendThread(h) != static_cast<DWORD>(-1)) {
		CONTEXT ctx {};
		ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
		if (GetThreadContext(h, &ctx) != 0) {
			if (ctx.Dr0 == g_nhl_watch_addr[0] && ctx.Dr1 == g_nhl_watch_addr[1] && (ctx.Dr7 & 0x5u) == 0x5u) {
				result = 2;
			} else {
				ctx.Dr0 = g_nhl_watch_addr[0];
				ctx.Dr1 = g_nhl_watch_addr[1];
				// L0 and L1 on; RW=01 (write), LEN=11 (4 bytes) for both slots.
				ctx.Dr7 = (ctx.Dr7 & ~((0xffull << 16u) | 0xfull)) | 0x5u | (0xdull << 16u) | (0xdull << 20u);
				ctx.Dr6 = 0;
				result  = SetThreadContext(h, &ctx) != 0 ? 1 : 0;
			}
		}
		ResumeThread(h);
	}
	CloseHandle(h);
	return result;
}

void NhlWatchPrintHit(const NhlWatchHit& h, uint64_t n, uint64_t start_ns) {
	const auto rel = [](uint64_t a) -> unsigned long long {
		return static_cast<unsigned long long>(
		    a >= g_nhl_watch_base && a < g_nhl_watch_base + NhlWatchImageSize ? a - g_nhl_watch_base : a);
	};
	const bool poller = h.tid == g_nhl_poller_tid.load(std::memory_order_relaxed);
	::printf("NHL27RESWATCH: hit #%llu t=%.3f tid=%u%s field=%s%s rip=eboot+0x%llx scale=%g min=%g "
	         "ret=0x%llx,0x%llx,0x%llx,0x%llx\n",
	         static_cast<unsigned long long>(n), static_cast<double>(h.ns - start_ns) / 1e9, h.tid,
	         poller ? "(poller)" : "", (h.which & 1u) != 0 ? "scale" : "", (h.which & 2u) != 0 ? "min" : "",
	         rel(h.rip), h.scale, h.min, rel(h.ret[0]), rel(h.ret[1]), rel(h.ret[2]), rel(h.ret[3]));
	::printf("NHL27RESWATCH:   regs rax=%llx rbx=%llx rcx=%llx rdx=%llx rsi=%llx rdi=%llx rbp=%llx rsp=%llx "
	         "r8=%llx r9=%llx r10=%llx r11=%llx r12=%llx r13=%llx r14=%llx r15=%llx\n",
	         static_cast<unsigned long long>(h.regs[0]), static_cast<unsigned long long>(h.regs[1]),
	         static_cast<unsigned long long>(h.regs[2]), static_cast<unsigned long long>(h.regs[3]),
	         static_cast<unsigned long long>(h.regs[4]), static_cast<unsigned long long>(h.regs[5]),
	         static_cast<unsigned long long>(h.regs[6]), static_cast<unsigned long long>(h.regs[7]),
	         static_cast<unsigned long long>(h.regs[8]), static_cast<unsigned long long>(h.regs[9]),
	         static_cast<unsigned long long>(h.regs[10]), static_cast<unsigned long long>(h.regs[11]),
	         static_cast<unsigned long long>(h.regs[12]), static_cast<unsigned long long>(h.regs[13]),
	         static_cast<unsigned long long>(h.regs[14]), static_cast<unsigned long long>(h.regs[15]));
	char hex[sizeof(h.code) * 2 + 1] {};
	for (size_t i = 0; i < sizeof(h.code); i++) {
		std::snprintf(hex + i * 2, 3, "%02x", h.code[i]);
	}
	::printf("NHL27RESWATCH:   code rip-48..rip+16 %s\n", hex);
}

// Started once by the resolution poller when it has found the settings object.
void StartNhlResolutionWatch(uint64_t settings, uint64_t eboot_base) {
	g_nhl_watch_addr[0] = settings + 0x170;
	g_nhl_watch_addr[1] = settings + 0xc0;
	g_nhl_watch_base    = eboot_base;
	if (AddVectoredExceptionHandler(0, NhlWatchFilter) == nullptr) {
		::printf("NHL27RESWATCH: AddVectoredExceptionHandler failed\n");
		return;
	}
	std::thread([] {
		const DWORD    self     = GetCurrentThreadId();
		const DWORD    pid      = GetCurrentProcessId();
		const uint64_t start_ns = NhlWatchNowNs();
		std::map<DWORD, bool> armed;
		std::vector<DWORD>    tids;
		uint64_t              printed      = 0;
		uint64_t              full_printed = 0;
		uint64_t              last_status  = 0;
		uint64_t              hits_at_last = 0;
		uint32_t              lost_total   = 0;
		float                 last_value[2] = {-100.0f, -100.0f};
		::printf("NHL27RESWATCH: on, scale at 0x%016llx, min at 0x%016llx, eboot 0x%016llx\n",
		         static_cast<unsigned long long>(g_nhl_watch_addr[0]),
		         static_cast<unsigned long long>(g_nhl_watch_addr[1]), static_cast<unsigned long long>(g_nhl_watch_base));
		for (uint32_t pass = 0;; pass++) {
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
			const bool recheck = pass % 10 == 0;
			tids.clear();
			HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
			if (snap != INVALID_HANDLE_VALUE) {
				THREADENTRY32 te {};
				te.dwSize = sizeof(te);
				if (Thread32First(snap, &te) != 0) {
					do {
						if (te.th32OwnerProcessID == pid && te.th32ThreadID != self) {
							tids.push_back(te.th32ThreadID);
						}
						te.dwSize = sizeof(te);
					} while (Thread32Next(snap, &te) != 0);
				}
				CloseHandle(snap);
			}
			uint32_t fresh = 0;
			uint32_t lost  = 0;
			uint32_t failed = 0;
			for (DWORD tid: tids) {
				const auto it  = armed.find(tid);
				const bool had = it != armed.end();
				if (had && !recheck) {
					continue;
				}
				const int r = NhlWatchArm(tid);
				if (r == 0) {
					failed++;
					continue;
				}
				if (r == 1) {
					if (had) {
						lost++;
					} else {
						fresh++;
					}
				}
				armed[tid] = true;
			}
			lost_total += lost;
			const uint64_t next = g_nhl_watch_next.load(std::memory_order_acquire);
			if (next > printed + NhlWatchRing) {
				printed = next - NhlWatchRing;
			}
			for (; printed < next; printed++) {
				const NhlWatchHit& h = g_nhl_watch_hits[printed % NhlWatchRing];
				if (h.seq.load(std::memory_order_acquire) != printed + 1) {
					break;
				}
				const int  field   = (h.which & 1u) != 0 ? 0 : 1;
				const float value  = field == 0 ? h.scale : h.min;
				if (full_printed < 24 || value != last_value[field]) {
					if (full_printed < 400) {
						NhlWatchPrintHit(h, printed, start_ns);
						full_printed++;
					}
				}
				last_value[field] = value;
			}
			{
				const uint64_t now = NhlWatchNowNs();
				if (pass == 0 || now - last_status >= 2000000000ull) {
					::printf("NHL27RESWATCH: t=%.3f threads=%zu armed=%zu new=%u lost=%u (total %u) failed=%u "
					         "hits=%llu (+%llu)\n",
					         static_cast<double>(now - start_ns) / 1e9, tids.size(), armed.size(), fresh, lost,
					         lost_total, failed, static_cast<unsigned long long>(next),
					         static_cast<unsigned long long>(next - hits_at_last));
					last_status  = now;
					hits_at_last = next;
				}
			}
		}
	}).detach();
}
#endif

// Writes new bytes over the game's code, on every platform. Runs before any game code, so no thread can run the
// bytes while they change. Windows puts the old page protection back; elsewhere the page stays writable.
bool NhlWriteCode(uint64_t address, const void* data, uint64_t size, const char* what) {
	void* ptr = reinterpret_cast<void*>(static_cast<uintptr_t>(address));
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	DWORD old_protect = 0;
	if (VirtualProtect(ptr, size, PAGE_EXECUTE_READWRITE, &old_protect) == 0) {
		::printf("%s: not patched: VirtualProtect failed (0x%08lx)\n", what, static_cast<unsigned long>(GetLastError()));
		return false;
	}
#else
	if (!Common::VirtualMemory::Protect(address, size, Common::VirtualMemory::Mode::ExecuteReadWrite)) {
		::printf("%s: not patched: the page cannot be made writable\n", what);
		return false;
	}
#endif
	std::memcpy(ptr, data, size);
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	DWORD unused = 0;
	if (VirtualProtect(ptr, size, old_protect, &unused) == 0) {
		::printf("%s: the old page protection was NOT restored\n", what);
	}
#endif
	Common::VirtualMemory::FlushInstructionCache(address, size);
	return true;
}

// KYTY_NHL_OUTPUT_SIZE=<width>x<height> (NHL 27 PPSA34063 v01.003.001): the size of the game's own output picture
// instead of 3840x2160, for ultrawide monitors (such as 3440x1440 or 5120x1440). The engine has a setting for it
// (RenderDeviceSettings: ForceSwapchainToFullscreenSize, FullscreenWidth, FullscreenHeight), read once at start-up
// (eboot+0x93b50ed): with it on, width, height and refresh rate come from the settings. The patch puts the size
// straight into the registers. A second one keeps the "4K output" flag (Gen4kEnable) on, so that a smaller height
// does not choose other graphics presets.
void NhlPatchOutputSize(uint64_t eboot_base) {
	const char* env = std::getenv("KYTY_NHL_OUTPUT_SIZE");
	if (env == nullptr || env[0] == 0 || eboot_base == 0) {
		return;
	}
	unsigned width  = 0;
	unsigned height = 0;
	if (std::sscanf(env, "%ux%u", &width, &height) != 2 || width < 1280 || width > 7680 || height < 720 || height > 2160 ||
	    (width & 7u) != 0 || (height & 7u) != 0) {
		::printf("NHL27WIDE: ignoring KYTY_NHL_OUTPUT_SIZE=%s (expected 1280x720 to 7680x2160, multiples of 8)\n", env);
		return;
	}
	constexpr uint64_t       SizeOffset = 0x93b50ed;
	constexpr uint64_t       FlagOffset = 0x93b51ca;
	static constexpr uint8_t SizeExpected[25] = {
	    0x80, 0xb9, 0xf6, 0x00, 0x00, 0x00, 0x01, 0x75, 0x10, 0x8b, 0x51, 0x6c, 0x8b,
	    0x81, 0x90, 0x00, 0x00, 0x00, 0x49, 0xc7, 0xc7, 0xff, 0xff, 0xff, 0xff};
	static constexpr uint8_t FlagExpected[3] = {0x45, 0x20, 0xc1}; // and r9b, r8b
	static constexpr uint8_t FlagPatched[3]  = {0x41, 0xb1, 0x01}; // mov r9b, 1
	// mov edx, width; mov eax, height; mov r15, -1; nop
	uint8_t size_patched[25] = {0xba, 0, 0, 0, 0, 0xb8, 0, 0, 0, 0, 0x49, 0xc7, 0xc7,
	                            0xff, 0xff, 0xff, 0xff, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00};
	std::memcpy(size_patched + 1, &width, 4);
	std::memcpy(size_patched + 6, &height, 4);
	const uint64_t size_address = eboot_base + SizeOffset;
	const uint64_t flag_address = eboot_base + FlagOffset;
	if (!Common::VirtualMemory::IsReadable(size_address, sizeof(SizeExpected)) ||
	    !Common::VirtualMemory::IsReadable(flag_address, sizeof(FlagExpected)) ||
	    std::memcmp(reinterpret_cast<const void*>(size_address), SizeExpected, sizeof(SizeExpected)) != 0 ||
	    std::memcmp(reinterpret_cast<const void*>(flag_address), FlagExpected, sizeof(FlagExpected)) != 0) {
		::printf("NHL27WIDE: output size not patched: other bytes in the game (other game version?)\n");
		return;
	}
	if (NhlWriteCode(size_address, size_patched, sizeof(size_patched), "NHL27WIDE") &&
	    NhlWriteCode(flag_address, FlagPatched, sizeof(FlagPatched), "NHL27WIDE")) {
		::printf("NHL27WIDE: the game draws %ux%u\n", width, height);
	}
}

// At every scene change the game copies a per-scene preset into the settings (function eboot+0x7919500,
// found with KYTY_NHL_RES_WATCH=1 on 2026-11-22). The copy puts the preset scale (0.91666) and minimum (1)
// back; the poller then writes the chosen scale again, so the frame size changes twice at each cut and the
// upscaler re-creates itself twice. This replaces the two stores (scale +0x170, minimum +0xc0) with NOPs,
// so the chosen scale stays across cuts. The other copies in that function (+0x211, +0x18c) and its calls
// stay. The bytes are checked first; on a mismatch nothing changes and the poller works as before. It runs
// before any game code, so no thread can run these bytes while they change.
void NhlPatchCutStores(uint64_t eboot_base) {
	constexpr uint64_t Offset = 0x7919614;
	static constexpr uint8_t Expected[18] = {0xc4, 0xc1, 0x7a, 0x11, 0x85, 0x70, 0x01, 0x00, 0x00,
	                                         0xc4, 0xc1, 0x7a, 0x11, 0x95, 0xc0, 0x00, 0x00, 0x00};
	static constexpr uint8_t Nops[18]     = {0x66, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
	                                         0x66, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00};
	const uint64_t           address      = eboot_base + Offset;
	const auto               offset_print = static_cast<unsigned long long>(Offset);
	if (!Common::VirtualMemory::IsReadable(address, sizeof(Expected))) {
		::printf("NHL27RES: cut stores not patched: eboot+0x%llx is not readable\n", offset_print);
		return;
	}
	uint8_t current[sizeof(Expected)] = {};
	std::memcpy(current, reinterpret_cast<const void*>(address), sizeof(current));
	if (std::memcmp(current, Nops, sizeof(Nops)) == 0) {
		::printf("NHL27RES: cut stores already patched at eboot+0x%llx\n", offset_print);
		return;
	}
	if (std::memcmp(current, Expected, sizeof(Expected)) != 0) {
		::printf("NHL27RES: cut stores not patched: the bytes at eboot+0x%llx differ (other game version?)\n",
		         offset_print);
		return;
	}
	if (NhlWriteCode(address, Nops, sizeof(Nops), "NHL27RES: cut stores")) {
		::printf("NHL27RES: cut stores patched at eboot+0x%llx (the scale stays at scene changes)\n", offset_print);
	}
}

// Size-keyed texture lookup fix (default on, KYTY_NHL_POOL_LOOKUP_FALLBACK=0 turns it off; NHL 27 PPSA34063
// v01.003.001, other versions are left alone because the bytes are checked first): the game looks
// textures up by size in a small hash map (eboot+0x93c3f00: key = height << 16 | width, EASTL buckets at
// this+0x310, count at this+0x318) and dereferences the bucket array's end marker (-1) when the size is
// missing: "Unhandled host exception ... address=0x7" on a Job thread, in two harness boots (requested
// 1920x1080 at KYTY_NHL_RES_SCALE=0.5, 3840x2160 at 1). The patch keeps the function for every size it
// finds; for a missing one it returns the first entry of the map (a texture of another size) instead of
// crashing, or 0 for an empty map. Only the path that crashed before changes.
void NhlPatchPoolLookup(uint64_t eboot_base) {
	const char* env = std::getenv("KYTY_NHL_POOL_LOOKUP_FALLBACK");
	if ((env != nullptr && env[0] == '0') || eboot_base == 0) {
		return;
	}
	constexpr uint64_t Offset = 0x93c3f00;
	static constexpr uint8_t Expected[80] = {
	    0x89, 0xd1, 0x31, 0xd2, 0xc1, 0xe1, 0x10, 0x09, 0xf1, 0x8b, 0xb7, 0x18, 0x03, 0x00, 0x00, 0x89,
	    0xc8, 0xf7, 0xf6, 0x48, 0x8b, 0xbf, 0x10, 0x03, 0x00, 0x00, 0x48, 0x8b, 0x04, 0xd7, 0x48, 0x85,
	    0xc0, 0x74, 0x1a, 0x66, 0x66, 0x66, 0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
	    0x3b, 0x08, 0x74, 0x0d, 0x48, 0x8b, 0x40, 0x10, 0x48, 0x85, 0xc0, 0x75, 0xf3, 0x48, 0x8b, 0x04,
	    0xf7, 0x48, 0x8b, 0x40, 0x08, 0xc3, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc};
	// Same key and bucket, then: on a miss, the first non-empty bucket's first node (or 0).
	static constexpr uint8_t Patched[72] = {
	    0x89, 0xd1, 0xc1, 0xe1, 0x10, 0x09, 0xf1, 0x8b, 0xb7, 0x18, 0x03, 0x00, 0x00, 0x31, 0xd2, 0x89,
	    0xc8, 0xf7, 0xf6, 0x4c, 0x8b, 0x87, 0x10, 0x03, 0x00, 0x00, 0x49, 0x8b, 0x04, 0xd0, 0x48, 0x85,
	    0xc0, 0x74, 0x0a, 0x3b, 0x08, 0x74, 0x1c, 0x48, 0x8b, 0x40, 0x10, 0xeb, 0xf1, 0x31, 0xd2, 0x39,
	    0xf2, 0x73, 0x0d, 0x49, 0x8b, 0x04, 0xd0, 0x48, 0x85, 0xc0, 0x75, 0x07, 0xff, 0xc2, 0xeb, 0xef,
	    0x31, 0xc0, 0xc3, 0x48, 0x8b, 0x40, 0x08, 0xc3};
	const uint64_t address = eboot_base + Offset;
	if (!Common::VirtualMemory::IsReadable(address, sizeof(Expected))) {
		::printf("NHL27POOL: lookup not patched: eboot+0x%llx is not readable\n", static_cast<unsigned long long>(Offset));
		return;
	}
	if (std::memcmp(reinterpret_cast<const void*>(address), Expected, sizeof(Expected)) != 0) {
		::printf("NHL27POOL: lookup not patched: the bytes at eboot+0x%llx differ (other game version?)\n",
		         static_cast<unsigned long long>(Offset));
		return;
	}
	uint8_t code[sizeof(Expected)];
	std::memcpy(code, Expected, sizeof(code));
	std::memcpy(code, Patched, sizeof(Patched));
	if (NhlWriteCode(address, code, sizeof(code), "NHL27POOL: lookup")) {
		::printf("NHL27POOL: size lookup at eboot+0x%llx falls back to the first entry instead of crashing\n",
		         static_cast<unsigned long long>(Offset));
	}
}

// How long a job thread of the game looks for a next job before it sleeps (default on, KYTY_NHL_JOB_SPIN=0 turns
// it off; NHL 27 PPSA34063 v01.003.001, other versions are left alone because the bytes are checked first). The
// game sets this time once at start-up (eboot+0x2d55bdf, about 0.1 ms); 99 % of the job searches, 37 % of all
// running time of its 13 job threads, were this looking. An eighth of the time instead: the threads sleep
// sooner and leave the cores to threads that have work. Measured inside one game with a tenth (5 s blocks):
// 6 CPUs 70 -> 81 fps, 8 CPUs 73 -> 78, all CPUs the same fps with 1.4 cores less work.
// The replaced instructions only handled values above 2^63.
void NhlPatchJobSpin(uint64_t eboot_base) {
	const char* env = std::getenv("KYTY_NHL_JOB_SPIN");
	if ((env != nullptr && env[0] == '0') || eboot_base == 0) {
		return;
	}
	constexpr uint64_t Offset = 0x2d55bb8;
	static constexpr uint8_t Expected[39] = {
	    0xc5, 0xfa, 0x5c, 0x05, 0x84, 0x45, 0x18, 0x0b, 0x48, 0x89, 0xc1, 0x48, 0xc1, 0xf9, 0x3f, 0xc4,
	    0xe1, 0xfa, 0x2c, 0xd0, 0xc5, 0xf2, 0x59, 0x05, 0x28, 0x2d, 0x18, 0x0b, 0x48, 0x21, 0xca, 0xb9,
	    0xff, 0xff, 0xff, 0xff, 0x48, 0x09, 0xc2};
	// mov rdx, rax; shr rdx, 3; the rest as before or NOPs.
	static constexpr uint8_t Patched[39] = {
	    0x48, 0x89, 0xc2, 0x48, 0xc1, 0xea, 0x03, 0x0f, 0x1f, 0x44, 0x00, 0x00, 0x0f, 0x1f, 0x84, 0x00,
	    0x00, 0x00, 0x00, 0x00, 0xc5, 0xf2, 0x59, 0x05, 0x28, 0x2d, 0x18, 0x0b, 0x0f, 0x1f, 0x00, 0xb9,
	    0xff, 0xff, 0xff, 0xff, 0x0f, 0x1f, 0x00};
	const uint64_t address      = eboot_base + Offset;
	const auto     offset_print = static_cast<unsigned long long>(Offset);
	if (!Common::VirtualMemory::IsReadable(address, sizeof(Expected))) {
		::printf("NHL27JOBS: search time not patched: eboot+0x%llx is not readable\n", offset_print);
		return;
	}
	if (std::memcmp(reinterpret_cast<const void*>(address), Expected, sizeof(Expected)) != 0) {
		::printf("NHL27JOBS: search time not patched: the bytes at eboot+0x%llx differ (other game version?)\n", offset_print);
		return;
	}
	if (NhlWriteCode(address, Patched, sizeof(Patched), "NHL27JOBS: search time")) {
		::printf("NHL27JOBS: job threads sleep after an eighth of the search time (eboot+0x%llx)\n", offset_print);
	}
}

// Team names on the leaderboard boards beside the rink (default on, KYTY_NHL_BOARD_TEAM_NAMES=0
// turns it off; NHL 27 PPSA34063 v01.003.001, other versions are left alone because the bytes are
// checked first): the rows of players of the two teams on the ice have an empty team column. The
// row (ar_leaderboard_row_item) hides the short name of these teams because their logo should stand
// there, but nothing fills the logo channel in this version. The name's visibility comes from a
// "not" node of the row, and only that node has the id 0x0879644f (entity data +0x18). The patch
// lets the two functions of the node type (input changed, start) answer "visible" for this id and
// computes every other node as before. Each computes `movzx eax, byte ptr [rax]; xor al, 1` in 5
// bytes, just enough for a call into a page of our own.
void NhlPatchBoardTeamNames(uint64_t eboot_base) {
	const char* env = std::getenv("KYTY_NHL_BOARD_TEAM_NAMES");
	if ((env != nullptr && env[0] == '0') || eboot_base == 0) {
		return;
	}
	constexpr uint64_t       ChangedOffset = 0x21afafb;
	constexpr uint64_t       StartOffset   = 0x21afa7d;
	static constexpr uint8_t Expected[5]   = {0x0f, 0xb6, 0x00, 0x34, 0x01};
	// The replaced code, then `if (entity->data->id == 0x0879644f) al = 1`. rcx is free at both
	// places.
	static constexpr uint8_t ChangedCode[21] = {
	    0x0f, 0xb6, 0x00, 0x34, 0x01,             // movzx eax, byte ptr [rax]; xor al, 1
	    0x48, 0x8b, 0x4f, 0x38,                   // mov rcx, [rdi + 0x38]
	    0x81, 0x79, 0x18, 0x4f, 0x64, 0x79, 0x08, // cmp dword ptr [rcx + 0x18], 0x0879644f
	    0x75, 0x02, 0xb0, 0x01, 0xc3};            // jne +2; mov al, 1; ret
	static constexpr uint8_t StartCode[21] = {
	    0x0f, 0xb6, 0x00, 0x34, 0x01,             // movzx eax, byte ptr [rax]; xor al, 1
	    0x48, 0x8b, 0x4b, 0x38,                   // mov rcx, [rbx + 0x38]
	    0x81, 0x79, 0x18, 0x4f, 0x64, 0x79, 0x08, // cmp dword ptr [rcx + 0x18], 0x0879644f
	    0x75, 0x02, 0xb0, 0x01, 0xc3};            // jne +2; mov al, 1; ret
	constexpr uint64_t StartCodeOffset = 0x20;
	for (const auto offset: {ChangedOffset, StartOffset}) {
		if (!Common::VirtualMemory::IsReadable(eboot_base + offset, sizeof(Expected))) {
			::printf("NHL27BOARD: team names not patched: eboot+0x%llx is not readable\n",
			         static_cast<unsigned long long>(offset));
			return;
		}
		if (std::memcmp(reinterpret_cast<const void*>(eboot_base + offset), Expected,
		                sizeof(Expected)) != 0) {
			::printf("NHL27BOARD: team names not patched: the bytes at eboot+0x%llx differ (other "
			         "game version?)\n",
			         static_cast<unsigned long long>(offset));
			return;
		}
	}
	// Behind the game's modules, in reach of a 32-bit call.
	const uint64_t page = Libs::LibKernel::Memory::AllocateRuntimeMemory(
	    eboot_base + 0x40000000u, 0x4000, Common::VirtualMemory::Mode::ExecuteReadWrite,
	    "nhl_board_team_names");
	if (page == 0 || page < eboot_base || page - eboot_base > 0x7fff0000u) {
		if (page != 0) {
			Libs::LibKernel::Memory::FreeGuestMemory(page, 0x4000);
		}
		::printf("NHL27BOARD: team names not patched: no memory near the game's code\n");
		return;
	}
	std::memcpy(reinterpret_cast<void*>(page), ChangedCode, sizeof(ChangedCode));
	std::memcpy(reinterpret_cast<void*>(page + StartCodeOffset), StartCode, sizeof(StartCode));
	Common::VirtualMemory::FlushInstructionCache(page, StartCodeOffset + sizeof(StartCode));

	const auto patch_call = [eboot_base](uint64_t offset, uint64_t target) {
		const uint64_t address  = eboot_base + offset;
		const auto     distance = static_cast<int32_t>(target - (address + sizeof(Expected)));
		uint8_t        call[5]  = {0xe8};
		std::memcpy(call + 1, &distance, sizeof(distance));
		return NhlWriteCode(address, call, sizeof(call), "NHL27BOARD");
	};
	const bool changed = patch_call(ChangedOffset, page);
	const bool start   = patch_call(StartOffset, page + StartCodeOffset);
	if (changed && start) {
		::printf("NHL27BOARD: the leaderboard boards show the short names of both teams (code at "
		         "0x%llx)\n",
		         static_cast<unsigned long long>(page));
	}
}

// A start with online play (CROSSCREASE_ONLINE_CONFIG names its settings file, also when the file is not usable).
bool NhlOnlineStart() {
	const char* path = std::getenv("CROSSCREASE_ONLINE_CONFIG");
	return (path != nullptr && path[0] != '\0') || Libs::CrossCreaseOnline::Enabled();
}

// A 32-bit distance in inserted code (the last four bytes of its instruction) and the place in the eboot it leads to.
struct NhlCodeLink {
	uint32_t at;
	uint32_t target;
};

int32_t NhlDistance(uint64_t from, uint64_t to) {
	return static_cast<int32_t>(to - from);
}

constexpr uint64_t NhlCodePageSize = 0x4000;

// Puts code of our own in a page behind the game's modules, in reach of a 32-bit jump, and fills in its links.
// Returns the address of the page, or 0.
uint64_t NhlPlaceCode(uint64_t eboot_base, std::span<const uint8_t> code, std::span<const NhlCodeLink> links, const char* what,
                      const char* page_name) {
	const uint64_t page = Libs::LibKernel::Memory::AllocateRuntimeMemory(
	    eboot_base + 0x40000000u, NhlCodePageSize, Common::VirtualMemory::Mode::ExecuteReadWrite, page_name);
	if (page == 0 || page < eboot_base || page - eboot_base > 0x7fff0000u) {
		if (page != 0) {
			Libs::LibKernel::Memory::FreeGuestMemory(page, NhlCodePageSize);
		}
		::printf("%s: not patched: no memory near the game's code\n", what);
		return 0;
	}
	std::memcpy(reinterpret_cast<void*>(page), code.data(), code.size());
	for (const auto& link: links) {
		const int32_t value = NhlDistance(page + link.at + sizeof(int32_t), eboot_base + link.target);
		std::memcpy(reinterpret_cast<void*>(page + link.at), &value, sizeof(value));
	}
	Common::VirtualMemory::FlushInstructionCache(page, code.size());
	return page;
}

// Puts code of our own behind the game's modules and lets the 7-byte instruction at eboot+site jump there.
// `code` holds that instruction too and ends with the jump back. `expected` are the game's bytes around the
// place, with the instruction at byte NhlSiteInExpected; if they differ, nothing changes.
constexpr size_t NhlSiteInExpected = 16;
constexpr size_t NhlSiteSize       = 7;

bool NhlInsertCode(uint64_t eboot_base, uint64_t site, std::span<const uint8_t> expected, std::span<const uint8_t> code,
                   std::span<const NhlCodeLink> links, const char* what, const char* page_name) {
	const uint64_t address      = eboot_base + site;
	const uint64_t compared     = address - NhlSiteInExpected;
	const auto     offset_print = static_cast<unsigned long long>(site);
	if (!Common::VirtualMemory::IsReadable(compared, expected.size())) {
		::printf("%s: not patched: eboot+0x%llx is not readable\n", what, offset_print);
		return false;
	}
	if (std::memcmp(reinterpret_cast<const void*>(compared), expected.data(), expected.size()) != 0) {
		::printf("%s: not patched: the bytes at eboot+0x%llx differ (other game version?)\n", what, offset_print);
		return false;
	}
	const uint64_t page = NhlPlaceCode(eboot_base, code, links, what, page_name);
	if (page == 0) {
		return false;
	}
	uint8_t       jump[NhlSiteSize] = {0xe9, 0, 0, 0, 0, 0x66, 0x90}; // jmp page; nop
	const int32_t value             = NhlDistance(address + 5, page);
	std::memcpy(jump + 1, &value, sizeof(value));
	if (!NhlWriteCode(address, jump, sizeof(jump), what)) {
		Libs::LibKernel::Memory::FreeGuestMemory(page, NhlCodePageSize);
		return false;
	}
	return true;
}

// Franchise Mode, player card before a game (default on, KYTY_NHL_CARD_SEASON_STATS=0 turns it off; NHL 27 PPSA34063
// v01.003.001, other versions are left alone because the bytes are checked first): the card counted preseason and
// playoffs too. In the franchise menu the game puts a "StatsMode" into the request for the card's stats
// (eboot+0x57f7e20); before a game it leaves it out, gets the rows of all three parts of the season and
// adds them up. This sets it there by the rule of the menu: the mode the card was opened with, else PLAYOFF in
// the phases PLAYOFFS and COMPLETE, else REGULAR_SEASON. Only for franchise saves ("BeAGM"). Only the display
// changes. Nothing happens in an online start.
void NhlPatchCardSeasonStats(uint64_t eboot_base) {
	const char* env = std::getenv("KYTY_NHL_CARD_SEASON_STATS");
	if ((env != nullptr && env[0] == '0') || eboot_base == 0) {
		return;
	}
	if (NhlOnlineStart()) {
		::printf("NHL27CARD: not patched: online start\n");
		return;
	}
	// At the site: r14 = league info, r15 = mode name, r13 = what the card was opened with, [rbp-0x1e8] = the
	// request, [rbp-0x188] = "always regular season". The game calls functions right after it, so the registers that
	// calls may change are free.
	constexpr uint64_t       Site         = 0x57fa719;
	static constexpr uint8_t Expected[32] = { // Site is byte 16
	    0xeb, 0xda, 0xfb, 0xeb, 0x0b, 0x45, 0x31, 0xf6, 0xeb, 0x06, 0x49, 0x8d, 0x46, 0x14, 0x8b, 0x00,
	    0x48, 0x8d, 0x35, 0x74, 0x3b, 0x58, 0x08, 0x4c, 0x89, 0xf7, 0xe8, 0x48, 0x08, 0xdb, 0xfb, 0x48};
	static constexpr uint8_t Code[209] = {
	    0x4d, 0x85, 0xf6,                                      //   0: test r14, r14
	    0x0f, 0x84, 0xbc, 0x00, 0x00, 0x00,                    //   3: je +0xc5
	    0x4c, 0x89, 0xff,                                      //   9: mov rdi, r15
	    0x48, 0x8d, 0x35, 0x00, 0x00, 0x00, 0x00,              //   c: lea rsi, "BeAGM"
	    0xe8, 0x00, 0x00, 0x00, 0x00,                          //  13: call strcmp
	    0x85, 0xc0,                                            //  18: test eax, eax
	    0x0f, 0x85, 0xa5, 0x00, 0x00, 0x00,                    //  1a: jne +0xc5
	    0x4c, 0x89, 0xef,                                      //  20: mov rdi, r13
	    0x48, 0x8b, 0x35, 0x00, 0x00, 0x00, 0x00,              //  23: mov rsi, &"StatMode"
	    0xe8, 0x00, 0x00, 0x00, 0x00,                          //  2a: call HasValue
	    0x84, 0xc0,                                            //  2f: test al, al
	    0x74, 0x1c,                                            //  31: je +0x4f
	    0x4c, 0x89, 0xef,                                      //  33: mov rdi, r13
	    0x48, 0x8b, 0x35, 0x00, 0x00, 0x00, 0x00,              //  36: mov rsi, &"StatMode"
	    0xe8, 0x00, 0x00, 0x00, 0x00,                          //  3d: call GetValue
	    0x48, 0x8b, 0x38,                                      //  42: mov rdi, qword ptr [rax]
	    0xe8, 0x00, 0x00, 0x00, 0x00,                          //  45: call AsString
	    0x48, 0x89, 0xc2,                                      //  4a: mov rdx, rax
	    0xeb, 0x63,                                            //  4d: jmp +0xb2
	    0x48, 0x8d, 0x15, 0x00, 0x00, 0x00, 0x00,              //  4f: lea rdx, "REGULAR_SEASON"
	    0x80, 0xbd, 0x78, 0xfe, 0xff, 0xff, 0x00,              //  56: cmp byte ptr [rbp - 0x188], 0
	    0x75, 0x53,                                            //  5d: jne +0xb2
	    0x4c, 0x89, 0xf7,                                      //  5f: mov rdi, r14
	    0x48, 0x8d, 0x35, 0x00, 0x00, 0x00, 0x00,              //  62: lea rsi, "CurrentPhase"
	    0xe8, 0x00, 0x00, 0x00, 0x00,                          //  69: call GetValue
	    0x48, 0x8b, 0x38,                                      //  6e: mov rdi, qword ptr [rax]
	    0xe8, 0x00, 0x00, 0x00, 0x00,                          //  71: call AsString
	    0x50,                                                  //  76: push rax
	    0x50,                                                  //  77: push rax
	    0x48, 0x89, 0xc7,                                      //  78: mov rdi, rax
	    0x48, 0x8d, 0x35, 0x00, 0x00, 0x00, 0x00,              //  7b: lea rsi, "PLAYOFFS"
	    0xe8, 0x00, 0x00, 0x00, 0x00,                          //  82: call strcmp
	    0x5f,                                                  //  87: pop rdi
	    0x59,                                                  //  88: pop rcx
	    0x48, 0x8d, 0x15, 0x00, 0x00, 0x00, 0x00,              //  89: lea rdx, "PLAYOFF"
	    0x85, 0xc0,                                            //  90: test eax, eax
	    0x74, 0x1e,                                            //  92: je +0xb2
	    0x48, 0x8d, 0x35, 0x00, 0x00, 0x00, 0x00,              //  94: lea rsi, "COMPLETE"
	    0xe8, 0x00, 0x00, 0x00, 0x00,                          //  9b: call strcmp
	    0x48, 0x8d, 0x15, 0x00, 0x00, 0x00, 0x00,              //  a0: lea rdx, "PLAYOFF"
	    0x85, 0xc0,                                            //  a7: test eax, eax
	    0x74, 0x07,                                            //  a9: je +0xb2
	    0x48, 0x8d, 0x15, 0x00, 0x00, 0x00, 0x00,              //  ab: lea rdx, "REGULAR_SEASON"
	    0x48, 0x8b, 0xbd, 0x18, 0xfe, 0xff, 0xff,              //  b2: mov rdi, qword ptr [rbp - 0x1e8]
	    0x48, 0x8d, 0x35, 0x00, 0x00, 0x00, 0x00,              //  b9: lea rsi, "StatsMode"
	    0xe8, 0x00, 0x00, 0x00, 0x00,                          //  c0: call SetString
	    0x48, 0x8d, 0x35, 0x00, 0x00, 0x00, 0x00,              //  c5: lea rsi, "CurrentDate"
	    0xe9, 0x00, 0x00, 0x00, 0x00,                          //  cc: jmp back
	};
	static constexpr NhlCodeLink Links[] = {
	    {0xf, 0xdccdd23}, {0x14, 0x19a05a0}, {0x26, 0xef59550}, {0x2b, 0x15ab9b0},
	    {0x39, 0xef59550}, {0x3e, 0x15aaf70}, {0x46, 0x15a91d0}, {0x52, 0xdaf7ecc},
	    {0x65, 0xd8dd42b}, {0x6a, 0x15aaf70}, {0x72, 0x15a91d0}, {0x7e, 0xde8a97b},
	    {0x83, 0x19a05a0}, {0x8c, 0xda73b6e}, {0x97, 0xd9149fb}, {0x9c, 0x19a05a0},
	    {0xa3, 0xda73b6e}, {0xae, 0xdaf7ecc}, {0xbc, 0xdc3e17b}, {0xc1, 0x3667e30},
	    {0xc8, 0xdd7e294}, {0xcd, 0x57fa720},
	};
	if (NhlInsertCode(eboot_base, Site, Expected, Code, Links, "NHL27CARD", "nhl_card_season_stats")) {
		::printf("NHL27CARD: the player card before a franchise game shows one part of the season\n");
	}
}

// Franchise Mode, statistics of a coach (default on, KYTY_NHL_COACH_STATS_GUARD=0 turns it off; NHL 27 PPSA34063
// v01.003.001, other versions are left alone because the bytes are checked first): CoachingStaffStat::GetStat
// (eboot+0x3862d60) asks for the rows of one coach and copies the first one without looking whether there is one.
// For a coach without a row it copied what was left in that memory and the game ended (reports 491 and 492, while
// days were simulated). This gives it an empty row then. A coach with rows gets the same one as before.
void NhlPatchCoachStats(uint64_t eboot_base) {
	const char* env = std::getenv("KYTY_NHL_COACH_STATS_GUARD");
	if ((env != nullptr && env[0] == '0') || eboot_base == 0) {
		return;
	}
	// At the site: [rbp-0x60] = first row, [rbp-0x58] = end of the rows, a row has 0x330 bytes. The code there gives the
	// copy its source (rsi) and target (rdi); all registers that calls may change are free.
	constexpr uint64_t       Site         = 0x3862dc1;
	constexpr size_t         EmptyRow     = 0x100;
	constexpr size_t         RowSize      = 0x330;
	static constexpr uint8_t Expected[38] = { // Site is byte 16
	    0x48, 0x89, 0xd6, 0x89, 0xca, 0x4c, 0x8d, 0x45, 0xa0, 0x89, 0xc1, 0xe8, 0xbf, 0xfd, 0xff, 0xff,
	    0x48, 0x8b, 0x75, 0xa0, 0x48, 0x8d, 0x7b, 0x08, 0x48, 0x83, 0xc6, 0x08, 0xe8, 0xce, 0x4a, 0x02,
	    0x00, 0x4c, 0x8b, 0x75, 0xa0, 0x4c};
	static constexpr uint8_t Code[EmptyRow + RowSize] = { // the rest is zero: the empty row
	    0x48, 0x8b, 0x75, 0xa0,                   //  0: mov rsi, [rbp - 0x60]
	    0x48, 0x3b, 0x75, 0xa8,                   //  4: cmp rsi, [rbp - 0x58]
	    0x75, 0x07,                               //  8: jne +0x11
	    0x48, 0x8d, 0x35, 0xef, 0x00, 0x00, 0x00, //  a: lea rsi, the empty row
	    0x48, 0x8d, 0x7b, 0x08,                   // 11: lea rdi, [rbx + 8]
	    0xe9, 0x00, 0x00, 0x00, 0x00,             // 15: jmp back
	};
	static constexpr NhlCodeLink Links[] = {{0x16, 0x3862dc9}};
	if (NhlInsertCode(eboot_base, Site, Expected, Code, Links, "NHL27COACH", "nhl_coach_stats")) {
		::printf("NHL27COACH: a coach without statistics gets an empty row instead of ending the game\n");
	}
}

// Franchise Mode, goalie list (default on, KYTY_NHL_GOALIE_AVERAGES=0 turns it off; NHL 27 PPSA34063 v01.003.001,
// other versions are left alone because the bytes are checked first): a goalie who played for two teams has two
// rows. The list adds up their whole numbers, then works out shooting percentage, time on ice per game and
// faceoff percentage again, but not save percentage and goals-against average: these stayed at the first
// row's values. This works both out from the sums, with the game's own formulas and its rounding of the average to
// two places. Players without shots against are left alone. Only the display changes. Nothing happens in an
// online start.
void NhlPatchGoalieAverages(uint64_t eboot_base) {
	const char* env = std::getenv("KYTY_NHL_GOALIE_AVERAGES");
	if ((env != nullptr && env[0] == '0') || eboot_base == 0) {
		return;
	}
	if (NhlOnlineStart()) {
		::printf("NHL27GOALIE: not patched: online start\n");
		return;
	}
	// At the site: [rbp-0xe0] = the stats of the first row, already added up. Stats: 0xdd shots against, 0xc5 goals against,
	// 0xbe time on ice in seconds, 0xc8 save percentage, 0xc6 goals-against average.
	// +0x8e reads the stat edx (-1 if it is missing), +0xbe writes xmm0 to it, +0x104 looks it up.
	constexpr uint64_t       Site         = 0x5826690;
	static constexpr uint8_t Expected[32] = { // Site is byte 16
	    0xff, 0xff, 0x48, 0x85, 0xff, 0x0f, 0x85, 0x35, 0x07, 0x00, 0x00, 0xe9, 0x76, 0xfc, 0xff, 0xff,
	    0x48, 0x8b, 0xb5, 0x20, 0xff, 0xff, 0xff, 0x48, 0x8d, 0x1d, 0x34, 0x15, 0x2d, 0x08, 0x4c, 0x89};
	static constexpr uint8_t Code[298] = {
	    0x48, 0x83, 0xec, 0x20,                                //   0: sub rsp, 0x20
	    0xba, 0xdd, 0x00, 0x00, 0x00,                          //   4: mov edx, 0xdd
	    0xe8, 0x80, 0x00, 0x00, 0x00,                          //   9: call +0x8e
	    0x85, 0xc0,                                            //   e: test eax, eax
	    0x7e, 0x6c,                                            //  10: jle +0x7e
	    0x89, 0x04, 0x24,                                      //  12: mov dword ptr [rsp], eax
	    0xba, 0xc5, 0x00, 0x00, 0x00,                          //  15: mov edx, 0xc5
	    0xe8, 0x6f, 0x00, 0x00, 0x00,                          //  1a: call +0x8e
	    0x85, 0xc0,                                            //  1f: test eax, eax
	    0x78, 0x5b,                                            //  21: js +0x7e
	    0x89, 0x44, 0x24, 0x04,                                //  23: mov dword ptr [rsp + 4], eax
	    0x89, 0xc6,                                            //  27: mov esi, eax
	    0x8b, 0x14, 0x24,                                      //  29: mov edx, dword ptr [rsp]
	    0xe8, 0x00, 0x00, 0x00, 0x00,                          //  2c: call SavePercentage
	    0xba, 0xc8, 0x00, 0x00, 0x00,                          //  31: mov edx, 0xc8
	    0xe8, 0x83, 0x00, 0x00, 0x00,                          //  36: call +0xbe
	    0xba, 0xbe, 0x00, 0x00, 0x00,                          //  3b: mov edx, 0xbe
	    0xe8, 0x49, 0x00, 0x00, 0x00,                          //  40: call +0x8e
	    0x85, 0xc0,                                            //  45: test eax, eax
	    0x7e, 0x35,                                            //  47: jle +0x7e
	    0x89, 0xc6,                                            //  49: mov esi, eax
	    0x8b, 0x54, 0x24, 0x04,                                //  4b: mov edx, dword ptr [rsp + 4]
	    0xe8, 0x00, 0x00, 0x00, 0x00,                          //  4f: call GoalsAgainstAverage
	    0xf3, 0x0f, 0x59, 0x05, 0x00, 0x00, 0x00, 0x00,        //  54: mulss xmm0, 100.0f
	    0xf3, 0x0f, 0x58, 0x05, 0x00, 0x00, 0x00, 0x00,        //  5c: addss xmm0, 0.49999997f
	    0xf3, 0x0f, 0x2c, 0xc0,                                //  64: cvttss2si eax, xmm0
	    0xf3, 0x0f, 0x2a, 0xc0,                                //  68: cvtsi2ss xmm0, eax
	    0xf3, 0x0f, 0x5e, 0x05, 0x00, 0x00, 0x00, 0x00,        //  6c: divss xmm0, 100.0f
	    0xba, 0xc6, 0x00, 0x00, 0x00,                          //  74: mov edx, 0xc6
	    0xe8, 0x40, 0x00, 0x00, 0x00,                          //  79: call +0xbe
	    0x48, 0x83, 0xc4, 0x20,                                //  7e: add rsp, 0x20
	    0x48, 0x8b, 0xb5, 0x20, 0xff, 0xff, 0xff,              //  82: mov rsi, qword ptr [rbp - 0xe0]
	    0xe9, 0x00, 0x00, 0x00, 0x00,                          //  89: jmp back
	    0x53,                                                  //  8e: push rbx
	    0x48, 0x83, 0xec, 0x10,                                //  8f: sub rsp, 0x10
	    0xe8, 0x6c, 0x00, 0x00, 0x00,                          //  93: call +0x104
	    0x48, 0x85, 0xff,                                      //  98: test rdi, rdi
	    0x74, 0x18,                                            //  9b: je +0xb5
	    0x48, 0x8d, 0x35, 0x00, 0x00, 0x00, 0x00,              //  9d: lea rsi, "IntegerValue"
	    0xe8, 0x00, 0x00, 0x00, 0x00,                          //  a4: call GetValue
	    0x48, 0x8b, 0x38,                                      //  a9: mov rdi, qword ptr [rax]
	    0xe8, 0x00, 0x00, 0x00, 0x00,                          //  ac: call AsInteger
	    0x89, 0xc3,                                            //  b1: mov ebx, eax
	    0xeb, 0x30,                                            //  b3: jmp +0xe5
	    0x83, 0xc8, 0xff,                                      //  b5: or eax, 0xffffffff
	    0x48, 0x83, 0xc4, 0x10,                                //  b8: add rsp, 0x10
	    0x5b,                                                  //  bc: pop rbx
	    0xc3,                                                  //  bd: ret
	    0x53,                                                  //  be: push rbx
	    0x48, 0x83, 0xec, 0x10,                                //  bf: sub rsp, 0x10
	    0xf3, 0x0f, 0x11, 0x44, 0x24, 0x08,                    //  c3: movss dword ptr [rsp + 8], xmm0
	    0xe8, 0x36, 0x00, 0x00, 0x00,                          //  c9: call +0x104
	    0x48, 0x85, 0xff,                                      //  ce: test rdi, rdi
	    0x74, 0xe2,                                            //  d1: je +0xb5
	    0xf3, 0x0f, 0x10, 0x44, 0x24, 0x08,                    //  d3: movss xmm0, dword ptr [rsp + 8]
	    0x48, 0x8d, 0x35, 0x00, 0x00, 0x00, 0x00,              //  d9: lea rsi, "FloatValue"
	    0xe8, 0x00, 0x00, 0x00, 0x00,                          //  e0: call SetFloat
	    0x48, 0x8b, 0x3c, 0x24,                                //  e5: mov rdi, qword ptr [rsp]
	    0xf0, 0xff, 0x4f, 0x14,                                //  e9: lock dec dword ptr [rdi + 0x14]
	    0x75, 0x0d,                                            //  ed: jne +0xfc
	    0xb8, 0x01, 0x00, 0x00, 0x00,                          //  ef: mov eax, 1
	    0x87, 0x47, 0x14,                                      //  f4: xchg dword ptr [rdi + 0x14], eax
	    0xe8, 0x00, 0x00, 0x00, 0x00,                          //  f7: call Release
	    0x89, 0xd8,                                            //  fc: mov eax, ebx
	    0x48, 0x83, 0xc4, 0x10,                                //  fe: add rsp, 0x10
	    0x5b,                                                  // 102: pop rbx
	    0xc3,                                                  // 103: ret
	    0x48, 0x8d, 0x7c, 0x24, 0x08,                          // 104: lea rdi, [rsp + 8]
	    0x48, 0x83, 0xec, 0x08,                                // 109: sub rsp, 8
	    0x48, 0x8b, 0xb5, 0x20, 0xff, 0xff, 0xff,              // 10d: mov rsi, qword ptr [rbp - 0xe0]
	    0x48, 0x8d, 0x0d, 0x00, 0x00, 0x00, 0x00,              // 114: lea rcx, "PlayerAttributeId"
	    0xe8, 0x00, 0x00, 0x00, 0x00,                          // 11b: call FindEntry
	    0x48, 0x83, 0xc4, 0x08,                                // 120: add rsp, 8
	    0x48, 0x8b, 0x7c, 0x24, 0x08,                          // 124: mov rdi, qword ptr [rsp + 8]
	    0xc3,                                                  // 129: ret
	};
	static constexpr NhlCodeLink Links[] = {
	    {0x2d, 0x38285b0}, {0x50, 0x3828580}, {0x58, 0xdedc22c}, {0x60, 0xded9730},
	    {0x70, 0xdedc22c}, {0x8a, 0x5826697}, {0xa0, 0xde75415}, {0xa5, 0x15ab110},
	    {0xad, 0x15a9180}, {0xdc, 0xdd66283}, {0xe1, 0x3667d20}, {0xf8, 0x15a9290},
	    {0x117, 0xdaf7bd2}, {0x11c, 0x3936dc0},
	};
	if (NhlInsertCode(eboot_base, Site, Expected, Code, Links, "NHL27GOALIE", "nhl_goalie_averages")) {
		::printf("NHL27GOALIE: the goalie list works out save percentage and goals-against average from the sums\n");
	}
}

// The game's own player editor in Franchise Mode (off by default, KYTY_NHL_FRANCHISE_PLAYER_EDITOR=1 turns it on; NHL 27
// PPSA34063 v01.003.001, other versions are left alone because the bytes are checked first). The game has this editor in
// Franchise Mode, but most of it is locked there. Seven parts that belong together:
// - Unlock: the editor has two developer switches, "Force all objects to be enabled" and "... unlocked", both off. When the
//   editor loads and when it opens, the game looks up its mode (eboot+0x41f8230). Both switches are now set there: on in
//   the modes LEAGUE_EDITPLAYER_GOALIE and LEAGUE_EDITPLAYER_SKATER of Franchise Mode, off in every other mode, as the
//   game has them. Only code of the editor reads them.
// - Changed values stay: at the end of a season the game keeps each value between two limits, and it computes some values
//   again from a base value. The editor wrote only the value itself. Base value and limits now follow it.
// - No crash when a goalie gets a new name: the list of names for the commentary does not exist for goalies, and the
//   game read from address 7. A missing list now counts as empty.
// - The date of birth is saved: in Franchise Mode the editor hands only height and weight to the bio of the player when it
//   saves. The bio takes the date as well, so it is handed over too. Month and day are counted from 0 there, as they are
//   stored: the game adds 1 to each when it reads them and does not take it off when it writes them.
// - Nobody becomes a rookie again: after saving, the game can give an edited player under 26 (on 16 September 2026)
//   the status of a rookie, unless the year of birth is locked, as it is in Franchise Mode. It is not locked any more, so
//   this step is now skipped there in another way.
// - All heads: the editor lists only the player's own head and a grey bust, see common/nhlHeadList.cpp.
// - Seven tiles without a page in Franchise Mode stay grey. Who opened one could not get back.
// Changed players are saved in the franchise and stay as they are when the setting is off again. Nothing happens in an
// online start.
void NhlPatchFranchisePlayerEditor(uint64_t eboot_base) {
	const char* env = std::getenv("KYTY_NHL_FRANCHISE_PLAYER_EDITOR");
	if (env == nullptr || env[0] != '1' || eboot_base == 0) {
		return;
	}
	if (NhlOnlineStart()) {
		::printf("NHL27EDITOR: not patched: online start\n");
		return;
	}
	// An instruction of the game that becomes a call (0xe8) or jump (0xe9) to Code + target, filled up with NOPs.
	// `expected` are the game's bytes around it, with the instruction at byte PlaceInExpected.
	constexpr size_t PlaceInExpected = 8;
	struct Place {
		uint32_t offset;
		uint8_t  size;
		uint8_t  opcode;
		uint32_t target;
		uint8_t  expected[24];
	};
	static constexpr uint8_t Code[0x3e0] = {
	    // +0x0: set while the editor of a franchise save takes over its changes
	    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	    // +0x10: the editor takes over its changes
	    0x48, 0x8b, 0x05, 0x00, 0x00, 0x00, 0x00,              // mov rax, ForceEnable
	    0x8a, 0x40, 0x29,                                      // mov al, byte ptr [rax + 0x29]
	    0x88, 0x05, 0xe0, 0xff, 0xff, 0xff,                    // mov byte ptr [+0x0], al
	    0x48, 0x8b, 0x07,                                      // mov rax, qword ptr [rdi]
	    0x48, 0x83, 0xec, 0x08,                                // sub rsp, 8
	    0xff, 0x50, 0x08,                                      // call qword ptr [rax + 8]
	    0x48, 0x83, 0xc4, 0x08,                                // add rsp, 8
	    0xc6, 0x05, 0xcb, 0xff, 0xff, 0xff, 0x00,              // mov byte ptr [+0x0], 0
	    0xc3,                                                  // ret
	    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	    // +0x80: a player value is set: rdi = values, esi = field, dl = new value
	    0x80, 0x3d, 0x79, 0xff, 0xff, 0xff, 0x00,              // cmp byte ptr [+0x0], 0
	    0x0f, 0x84, 0x7b, 0x01, 0x00, 0x00,                    // je +0x208
	    0x51,                                                  // push rcx
	    0x41, 0x50,                                            // push r8
	    0x41, 0x51,                                            // push r9
	    0x89, 0xf0,                                            // mov eax, esi
	    0x66, 0x83, 0xbf, 0xad, 0x00, 0x00, 0x00, 0xff,        // cmp word ptr [rdi + 0xad], -1
	    0x74, 0x58,                                            // je +0xf6
	    0x0f, 0xb6, 0x4f, 0xf0,                                // movzx ecx, byte ptr [rdi - 0x10]
	    0x83, 0xf9, 0x03,                                      // cmp ecx, 3
	    0x0f, 0x87, 0x58, 0x01, 0x00, 0x00,                    // ja +0x203
	    0x83, 0xf8, 0x56,                                      // cmp eax, 0x56
	    0x0f, 0x84, 0x0d, 0x01, 0x00, 0x00,                    // je +0x1c1
	    0x8d, 0x48, 0xfe,                                      // lea ecx, [rax - 2]
	    0x83, 0xf9, 0x03,                                      // cmp ecx, 3
	    0x0f, 0x86, 0x91, 0x00, 0x00, 0x00,                    // jbe +0x151
	    0x83, 0xf8, 0x07,                                      // cmp eax, 7
	    0x0f, 0x82, 0x3a, 0x01, 0x00, 0x00,                    // jb +0x203
	    0x83, 0xf8, 0x09,                                      // cmp eax, 9
	    0x0f, 0x86, 0x8d, 0x00, 0x00, 0x00,                    // jbe +0x15f
	    0x83, 0xf8, 0x0b,                                      // cmp eax, 0xb
	    0x0f, 0x84, 0x84, 0x00, 0x00, 0x00,                    // je +0x15f
	    0x8d, 0x48, 0xa2,                                      // lea ecx, [rax - 0x5e]
	    0x83, 0xf9, 0x11,                                      // cmp ecx, 0x11
	    0x76, 0x05,                                            // jbe +0xe8
	    0xe9, 0x1b, 0x01, 0x00, 0x00,                          // jmp +0x203
	    0x41, 0xb8, 0x4f, 0x00, 0x00, 0x00,                    // mov r8d, 0x4f
	    0x41, 0xbb, 0x3d, 0x00, 0x00, 0x00,                    // mov r11d, 0x3d
	    0xeb, 0x75,                                            // jmp +0x16b
	    0x83, 0xf8, 0x56,                                      // cmp eax, 0x56
	    0x0f, 0x84, 0xc2, 0x00, 0x00, 0x00,                    // je +0x1c1
	    0x8d, 0x48, 0xfe,                                      // lea ecx, [rax - 2]
	    0x83, 0xf9, 0x03,                                      // cmp ecx, 3
	    0x76, 0x4a,                                            // jbe +0x151
	    0x83, 0xf8, 0x07,                                      // cmp eax, 7
	    0x0f, 0x82, 0xf3, 0x00, 0x00, 0x00,                    // jb +0x203
	    0x83, 0xf8, 0x0b,                                      // cmp eax, 0xb
	    0x76, 0x4a,                                            // jbe +0x15f
	    0x83, 0xf8, 0x5e,                                      // cmp eax, 0x5e
	    0x0f, 0x82, 0xe5, 0x00, 0x00, 0x00,                    // jb +0x203
	    0x83, 0xf8, 0x62,                                      // cmp eax, 0x62
	    0x76, 0x20,                                            // jbe +0x143
	    0x83, 0xf8, 0x63,                                      // cmp eax, 0x63
	    0x0f, 0x84, 0xd7, 0x00, 0x00, 0x00,                    // je +0x203
	    0x83, 0xf8, 0x6b,                                      // cmp eax, 0x6b
	    0x0f, 0x87, 0xce, 0x00, 0x00, 0x00,                    // ja +0x203
	    0x41, 0xb8, 0x35, 0x00, 0x00, 0x00,                    // mov r8d, 0x35
	    0x41, 0xbb, 0x27, 0x00, 0x00, 0x00,                    // mov r11d, 0x27
	    0xeb, 0x28,                                            // jmp +0x16b
	    0x41, 0xb8, 0x36, 0x00, 0x00, 0x00,                    // mov r8d, 0x36
	    0x41, 0xbb, 0x27, 0x00, 0x00, 0x00,                    // mov r11d, 0x27
	    0xeb, 0x1a,                                            // jmp +0x16b
	    0x41, 0xb8, 0x2b, 0x00, 0x00, 0x00,                    // mov r8d, 0x2b
	    0x41, 0xbb, 0x21, 0x00, 0x00, 0x00,                    // mov r11d, 0x21
	    0xeb, 0x0c,                                            // jmp +0x16b
	    0x41, 0xb8, 0x2a, 0x00, 0x00, 0x00,                    // mov r8d, 0x2a
	    0x41, 0xbb, 0x21, 0x00, 0x00, 0x00,                    // mov r11d, 0x21
	    0x44, 0x0f, 0xb6, 0x14, 0x07,                          // movzx r10d, byte ptr [rdi + rax]
	    0x44, 0x0f, 0xb6, 0xca,                                // movzx r9d, dl
	    0x45, 0x29, 0xd1,                                      // sub r9d, r10d
	    0x0f, 0x84, 0x86, 0x00, 0x00, 0x00,                    // je +0x203
	    0x49, 0x01, 0xc0,                                      // add r8, rax
	    0x42, 0x0f, 0xb6, 0x0c, 0x07,                          // movzx ecx, byte ptr [rdi + r8]
	    0x44, 0x89, 0xd0,                                      // mov eax, r10d
	    0x29, 0xc8,                                            // sub eax, ecx
	    0x83, 0xf8, 0x0f,                                      // cmp eax, 0xf
	    0x7f, 0x74,                                            // jg +0x203
	    0x83, 0xf8, 0xf1,                                      // cmp eax, -0xf
	    0x7c, 0x6f,                                            // jl +0x203
	    0x44, 0x01, 0xc9,                                      // add ecx, r9d
	    0x85, 0xc9,                                            // test ecx, ecx
	    0x79, 0x02,                                            // jns +0x19d
	    0x31, 0xc9,                                            // xor ecx, ecx
	    0x83, 0xf9, 0x63,                                      // cmp ecx, 0x63
	    0x7e, 0x05,                                            // jle +0x1a7
	    0xb9, 0x63, 0x00, 0x00, 0x00,                          // mov ecx, 0x63
	    0x42, 0x88, 0x0c, 0x07,                                // mov byte ptr [rdi + r8], cl
	    0x4d, 0x29, 0xd8,                                      // sub r8, r11
	    0x0f, 0xb6, 0xca,                                      // movzx ecx, dl
	    0x83, 0xf9, 0x63,                                      // cmp ecx, 0x63
	    0x7e, 0x05,                                            // jle +0x1bb
	    0xb9, 0x63, 0x00, 0x00, 0x00,                          // mov ecx, 0x63
	    0x42, 0x88, 0x0c, 0x07,                                // mov byte ptr [rdi + r8], cl
	    0xeb, 0x42,                                            // jmp +0x203
	    0x44, 0x0f, 0xb6, 0x57, 0x56,                          // movzx r10d, byte ptr [rdi + 0x56]
	    0x44, 0x0f, 0xb6, 0xca,                                // movzx r9d, dl
	    0x45, 0x29, 0xd1,                                      // sub r9d, r10d
	    0x74, 0x34,                                            // je +0x203
	    0x0f, 0xb6, 0x4f, 0x07,                                // movzx ecx, byte ptr [rdi + 7]
	    0x44, 0x01, 0xc9,                                      // add ecx, r9d
	    0x85, 0xc9,                                            // test ecx, ecx
	    0x79, 0x02,                                            // jns +0x1dc
	    0x31, 0xc9,                                            // xor ecx, ecx
	    0x83, 0xf9, 0x63,                                      // cmp ecx, 0x63
	    0x7e, 0x05,                                            // jle +0x1e6
	    0xb9, 0x63, 0x00, 0x00, 0x00,                          // mov ecx, 0x63
	    0x88, 0x4f, 0x07,                                      // mov byte ptr [rdi + 7], cl
	    0x0f, 0xb6, 0x4f, 0x31,                                // movzx ecx, byte ptr [rdi + 0x31]
	    0x44, 0x01, 0xc9,                                      // add ecx, r9d
	    0x85, 0xc9,                                            // test ecx, ecx
	    0x79, 0x02,                                            // jns +0x1f6
	    0x31, 0xc9,                                            // xor ecx, ecx
	    0x83, 0xf9, 0x63,                                      // cmp ecx, 0x63
	    0x7e, 0x05,                                            // jle +0x200
	    0xb9, 0x63, 0x00, 0x00, 0x00,                          // mov ecx, 0x63
	    0x88, 0x4f, 0x31,                                      // mov byte ptr [rdi + 0x31], cl
	    0x41, 0x59,                                            // pop r9
	    0x41, 0x58,                                            // pop r8
	    0x59,                                                  // pop rcx
	    0x89, 0xf0,                                            // mov eax, esi
	    0x88, 0x14, 0x07,                                      // mov byte ptr [rdi + rax], dl
	    0xc3,                                                  // ret
	    0x00, 0x00,
	    // +0x210: editor mode: unlock in the two modes of Franchise Mode only
	    0x48, 0x83, 0xec, 0x08,                                // sub rsp, 8
	    0xe8, 0x00, 0x00, 0x00, 0x00,                          // call GetEditorMode
	    0x8d, 0x48, 0xed,                                      // lea ecx, [rax - 0x13]
	    0x83, 0xf9, 0x02,                                      // cmp ecx, 2
	    0x0f, 0x92, 0xc1,                                      // setb cl
	    0x48, 0x8b, 0x15, 0x00, 0x00, 0x00, 0x00,              // mov rdx, ForceEnable
	    0x88, 0x4a, 0x29,                                      // mov byte ptr [rdx + 0x29], cl
	    0x48, 0x8b, 0x15, 0x00, 0x00, 0x00, 0x00,              // mov rdx, ForceUnlock
	    0x88, 0x4a, 0x29,                                      // mov byte ptr [rdx + 0x29], cl
	    0x48, 0x83, 0xc4, 0x08,                                // add rsp, 8
	    0xc3,                                                  // ret
	    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	    0x00, 0x00, 0x00, 0x00, 0x00,
	    // +0x250: name of the commentary: a missing list counts as empty
	    0x48, 0x8b, 0x46, 0x10,                                // mov rax, qword ptr [rsi + 0x10]
	    0x48, 0x85, 0xc0,                                      // test rax, rax
	    0x75, 0x04,                                            // jne +0x25d
	    0x48, 0x8b, 0x46, 0x08,                                // mov rax, qword ptr [rsi + 8]
	    0xc5, 0xf8, 0x57, 0xc0,                                // vxorps xmm0, xmm0, xmm0
	    0xc5, 0xf8, 0x11, 0x03,                                // vmovups xmmword ptr [rbx], xmm0
	    0x48, 0xc7, 0x43, 0x10, 0x00, 0x00, 0x00, 0x00,        // mov qword ptr [rbx + 0x10], 0
	    0x48, 0x89, 0x43, 0x18,                                // mov qword ptr [rbx + 0x18], rax
	    0xc7, 0x43, 0x20, 0x00, 0x00, 0x00, 0x00,              // mov dword ptr [rbx + 0x20], 0
	    0x48, 0x8d, 0x05, 0x00, 0x00, 0x00, 0x00,              // lea rax, eboot+0xd82f8ab
	    0x48, 0x89, 0x43, 0x28,                                // mov qword ptr [rbx + 0x28], rax
	    0xe9, 0x00, 0x00, 0x00, 0x00,                          // jmp back
	    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	    // +0x290: state of a tile: the tiles without a page stay grey
	    0x8b, 0x8b, 0xa4, 0x00, 0x00, 0x00,                    // mov ecx, dword ptr [rbx + 0xa4]
	    0x81, 0xf9, 0xe6, 0x55, 0x0f, 0x00,                    // cmp ecx, 0xf55e6
	    0x74, 0x3d,                                            // je +0x2db
	    0x81, 0xf9, 0xdd, 0x55, 0x0f, 0x00,                    // cmp ecx, 0xf55dd
	    0x74, 0x35,                                            // je +0x2db
	    0x81, 0xf9, 0xc3, 0x59, 0x0f, 0x00,                    // cmp ecx, 0xf59c3
	    0x74, 0x2d,                                            // je +0x2db
	    0x81, 0xf9, 0xc4, 0x59, 0x0f, 0x00,                    // cmp ecx, 0xf59c4
	    0x74, 0x25,                                            // je +0x2db
	    0x81, 0xf9, 0xc5, 0x3e, 0x0f, 0x00,                    // cmp ecx, 0xf3ec5
	    0x74, 0x1d,                                            // je +0x2db
	    0x81, 0xf9, 0xce, 0x3e, 0x0f, 0x00,                    // cmp ecx, 0xf3ece
	    0x74, 0x15,                                            // je +0x2db
	    0x81, 0xf9, 0xd2, 0x3e, 0x0f, 0x00,                    // cmp ecx, 0xf3ed2
	    0x74, 0x0d,                                            // je +0x2db
	    0x49, 0x8b, 0x4f, 0x40,                                // mov rcx, qword ptr [r15 + 0x40]
	    0x80, 0x79, 0x29, 0x00,                                // cmp byte ptr [rcx + 0x29], 0
	    0xe9, 0x00, 0x00, 0x00, 0x00,                          // jmp back
	    0xe9, 0x00, 0x00, 0x00, 0x00,                          // jmp keep "Disabled"
	    // +0x2e0: save: the date of birth is handed over as well, rdi = bio, xmm0 = height, r13d = mode
	    0x53,                                                  // push rbx
	    0x41, 0x56,                                            // push r14
	    0x41, 0x57,                                            // push r15
	    0x49, 0x89, 0xff,                                      // mov r15, rdi
	    0xe8, 0x00, 0x00, 0x00, 0x00,                          // call SetFloat
	    0x41, 0x8d, 0x45, 0xed,                                // lea eax, [r13 - 0x13]
	    0x83, 0xf8, 0x02,                                      // cmp eax, 2
	    0x73, 0x61,                                            // jae +0x357
	    0x48, 0x8d, 0x35, 0x00, 0x00, 0x00, 0x00,              // lea rsi, "BirthYearSelectable"
	    0xe8, 0x5b, 0x00, 0x00, 0x00,                          // call +0x35d
	    0x8d, 0x48, 0xff,                                      // lea ecx, [rax - 1]
	    0x81, 0xf9, 0xc8, 0x00, 0x00, 0x00,                    // cmp ecx, 0xc8
	    0x73, 0x4a,                                            // jae +0x357
	    0x41, 0x89, 0xc6,                                      // mov r14d, eax
	    0x48, 0x8d, 0x35, 0x00, 0x00, 0x00, 0x00,              // lea rsi, "BirthMonthSelectable"
	    0xe8, 0x41, 0x00, 0x00, 0x00,                          // call +0x35d
	    0x83, 0xf8, 0x0c,                                      // cmp eax, 0xc
	    0x73, 0x36,                                            // jae +0x357
	    0x89, 0xc3,                                            // mov ebx, eax
	    0x48, 0x8d, 0x35, 0x00, 0x00, 0x00, 0x00,              // lea rsi, "BirthDaySelectable"
	    0xe8, 0x2e, 0x00, 0x00, 0x00,                          // call +0x35d
	    0x83, 0xf8, 0x1f,                                      // cmp eax, 0x1f
	    0x73, 0x23,                                            // jae +0x357
	    0x45, 0x69, 0xf6, 0x10, 0x27, 0x00, 0x00,              // imul r14d, r14d, 0x2710
	    0x6b, 0xdb, 0x64,                                      // imul ebx, ebx, 0x64
	    0x44, 0x01, 0xf3,                                      // add ebx, r14d
	    0x8d, 0x94, 0x18, 0xc0, 0xea, 0x21, 0x01,              // lea edx, [rax + rbx + 0x121eac0]
	    0x4c, 0x89, 0xff,                                      // mov rdi, r15
	    0x48, 0x8d, 0x35, 0x00, 0x00, 0x00, 0x00,              // lea rsi, "BirthDate"
	    0xe8, 0x00, 0x00, 0x00, 0x00,                          // call SetInt
	    0x41, 0x5f,                                            // pop r15
	    0x41, 0x5e,                                            // pop r14
	    0x5b,                                                  // pop rbx
	    0xc3,                                                  // ret
	    // +0x35d: number of the chosen entry, rsi = list, -1 = no such list
	    0x48, 0x83, 0xec, 0x08,                                // sub rsp, 8
	    0x44, 0x89, 0xef,                                      // mov edi, r13d
	    0x48, 0x8d, 0x55, 0x98,                                // lea rdx, [rbp - 0x68]
	    0xe8, 0x00, 0x00, 0x00, 0x00,                          // call AddProSkaterOrProGoalie
	    0x48, 0x8d, 0x75, 0x98,                                // lea rsi, [rbp - 0x68]
	    0x80, 0x7d, 0xa7, 0x00,                                // cmp byte ptr [rbp - 0x59], 0
	    0x79, 0x04,                                            // jns +0x37b
	    0x48, 0x8b, 0x75, 0x98,                                // mov rsi, qword ptr [rbp - 0x68]
	    0x48, 0x8b, 0x85, 0x50, 0xff, 0xff, 0xff,              // mov rax, qword ptr [rbp - 0xb0]
	    0x48, 0x8b, 0xb8, 0xa0, 0x00, 0x00, 0x00,              // mov rdi, qword ptr [rax + 0xa0]
	    0xe8, 0x00, 0x00, 0x00, 0x00,                          // call FindSelectable
	    0x48, 0x85, 0xc0,                                      // test rax, rax
	    0x74, 0x20,                                            // je +0x3b3
	    0x48, 0x8b, 0x80, 0x40, 0x02, 0x00, 0x00,              // mov rax, qword ptr [rax + 0x240]
	    0x48, 0x85, 0xc0,                                      // test rax, rax
	    0x74, 0x14,                                            // je +0x3b3
	    0x48, 0x8b, 0x80, 0x30, 0x03, 0x00, 0x00,              // mov rax, qword ptr [rax + 0x330]
	    0x48, 0x85, 0xc0,                                      // test rax, rax
	    0x74, 0x08,                                            // je +0x3b3
	    0x8b, 0x40, 0x1c,                                      // mov eax, dword ptr [rax + 0x1c]
	    0x48, 0x83, 0xc4, 0x08,                                // add rsp, 8
	    0xc3,                                                  // ret
	    0x83, 0xc8, 0xff,                                      // or eax, 0xffffffff
	    0x48, 0x83, 0xc4, 0x08,                                // add rsp, 8
	    0xc3,                                                  // ret
	    // +0x3bb: after saving: new rookie status? r14 = flow, returns "no answer" in Franchise Mode
	    0x49, 0x8b, 0x86, 0xa0, 0x00, 0x00, 0x00,              // mov rax, qword ptr [r14 + 0xa0]
	    0x8b, 0x80, 0x88, 0x00, 0x00, 0x00,                    // mov eax, dword ptr [rax + 0x88]
	    0x83, 0xe8, 0x13,                                      // sub eax, 0x13
	    0x83, 0xf8, 0x02,                                      // cmp eax, 2
	    0x73, 0x03,                                            // jae +0x3d3
	    0x31, 0xc0,                                            // xor eax, eax
	    0xc3,                                                  // ret
	    0xe9, 0x00, 0x00, 0x00, 0x00,                          // jmp Has
	    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	};
	static constexpr NhlCodeLink Links[] = {
	    {0x13, 0xfa40608}, {0x215, 0x41f8230}, {0x225, 0xfa40608}, {0x22f, 0xfa40650},
	    {0x27b, 0xd82f8ab}, {0x284, 0x41e0660}, {0x2d7, 0x41c0931}, {0x2dc, 0x41c0933},
	    {0x2e9, 0x3667d20}, {0x2f9, 0xdbc516b}, {0x313, 0xd9de85a}, {0x326, 0xd865a8a},
	    {0x34e, 0xdd4bcd2}, {0x353, 0x3667c10}, {0x369, 0x42caf10}, {0x38a, 0x422ce80},
	    {0x3d4, 0x15ab9b0},
	};
	static constexpr Place Places[] = {
	    {0x41e064e, 6, 0xe9, 0x250,
	     {0x8b, 0x52, 0x10, 0x48, 0x85, 0xd2, 0x75, 0xc2, 0x89, 0xfa, 0x48, 0x8b,
	      0x14, 0xd0, 0x48, 0x8b, 0x52, 0x08, 0x48, 0x89, 0xdf, 0xe8, 0xb0, 0x1a}},
	    {0x41c0929, 8, 0xe9, 0x290,
	     {0x82, 0x08, 0x00, 0x83, 0xf8, 0x02, 0x75, 0x0a, 0x49, 0x8b, 0x4f, 0x40,
	      0x80, 0x79, 0x29, 0x00, 0x75, 0xcf, 0x83, 0xf8, 0x08, 0x72, 0xb8, 0x83}},
	    {0x4228eaa, 6, 0xe8, 0x10,
	     {0xff, 0x48, 0x8d, 0x8d, 0x30, 0xff, 0xff, 0xff, 0x48, 0x8b, 0x07, 0xff,
	      0x50, 0x08, 0x48, 0x8b, 0xb5, 0x00, 0xff, 0xff, 0xff, 0x48, 0x85, 0xf6}},
	    {0x4342f65, 6, 0xe9, 0x80,
	     {0xc3, 0x89, 0x97, 0xe8, 0x00, 0x00, 0x00, 0xc3, 0x89, 0xf0, 0x88, 0x14,
	      0x07, 0xc3, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0x48, 0x8d, 0x0d, 0x71, 0xd2}},
	    {0x43367ea, 6, 0xe9, 0x80,
	     {0xc3, 0x89, 0x97, 0xbc, 0x00, 0x00, 0x00, 0xc3, 0x89, 0xf0, 0x88, 0x14,
	      0x07, 0xc3, 0x48, 0x8d, 0x0d, 0xb1, 0x99, 0x4c, 0x0a, 0x48, 0x89, 0xf0}},
	    {0x55c4132, 5, 0xe8, 0x2e0,
	     {0x03, 0x00, 0x00, 0xc5, 0x82, 0x2a, 0x40, 0x1c, 0xe8, 0xe9, 0x3b, 0x0a,
	      0xfe, 0x48, 0x8d, 0x35, 0xb5, 0xf6, 0x7a, 0x08, 0x44, 0x89, 0xef, 0x4c}},
	    {0x55c6fb1, 5, 0xe8, 0x3bb,
	     {0x35, 0x64, 0x13, 0x2e, 0x08, 0x4c, 0x89, 0xff, 0xe8, 0xfa, 0x49, 0xfe,
	      0xfb, 0x84, 0xc0, 0x0f, 0x84, 0x6a, 0x06, 0x00, 0x00, 0x83, 0xe3, 0x04}},
	    {0x4e24aa5, 5, 0xe8, 0x210,
	     {0xe8, 0x2e, 0x47, 0x78, 0xfc, 0x48, 0x89, 0xc7, 0xe8, 0x86, 0x37, 0x3d,
	      0xff, 0x89, 0xc7, 0xe8, 0x0f, 0x50, 0x3c, 0xff, 0x48, 0x8d, 0x7d, 0xa8}},
	    {0x4e2506d, 5, 0xe8, 0x210,
	     {0xe8, 0x66, 0x41, 0x78, 0xfc, 0x48, 0x89, 0xc7, 0xe8, 0xbe, 0x31, 0x3d,
	      0xff, 0x89, 0xc7, 0x89, 0xc3, 0xe8, 0x15, 0x22, 0x3a, 0xff, 0x89, 0xdf}},
	};
	// The two places that unlock the editor come last, when everything that protects it is there.
	for (const auto& place: Places) {
		const uint64_t compared = eboot_base + place.offset - PlaceInExpected;
		if (!Common::VirtualMemory::IsReadable(compared, sizeof(place.expected)) ||
		    std::memcmp(reinterpret_cast<const void*>(compared), place.expected, sizeof(place.expected)) != 0) {
			::printf("NHL27EDITOR: not patched: the bytes at eboot+0x%x differ (other game version?)\n", place.offset);
			return;
		}
	}
	const uint64_t page = NhlPlaceCode(eboot_base, Code, Links, "NHL27EDITOR", "nhl_franchise_editor");
	if (page == 0) {
		return;
	}
	for (const auto& place: Places) {
		const uint64_t address = eboot_base + place.offset;
		const int32_t  value   = NhlDistance(address + 5, page + place.target);
		uint8_t        code[8] = {place.opcode, 0, 0, 0, 0, 0x90, 0x90, 0x90};
		std::memcpy(code + 1, &value, sizeof(value));
		if (!NhlWriteCode(address, code, place.size, "NHL27EDITOR")) {
			return;
		}
	}
	Common::NhlHeadList::Enable();
	::printf("NHL27EDITOR: the player editor is unlocked in Franchise Mode\n");
}

// World of CHEL, line-up before a match (NHL 27 PPSA34063 v01.003.001): computer players stood in a T-pose.
// A club-style team (every Drop-In team is one) is filled with the stock club players, and the game builds
// their line-up data with the default intro animation. That default is 82 (skater) or 130 (goalie) only when
// the mode is "UltimateTeam" (eboot+0x539fa80: sete [rbx+0x40]); in every other mode it is 0, and the step
// that gives computer players a random intro animation is skipped in the online club flow, so they kept 0.
// This sets the flag always (mov byte [rbx+0x40], 1), so the defaults apply in every mode. Players with an
// animation of their own keep it. The bytes are checked first; on a mismatch nothing changes. It runs before
// any game code. KYTY_NHL_CHEL_INTRO_PATCH=0 turns it off.
void NhlPatchChelIntroAnimations(uint64_t eboot_base) {
	if (eboot_base == 0) {
		return;
	}
	if (const char* env = std::getenv("KYTY_NHL_CHEL_INTRO_PATCH"); env != nullptr && std::atoi(env) == 0) {
		::printf("NHL27CHEL: intro animation default not patched (KYTY_NHL_CHEL_INTRO_PATCH=0)\n");
		return;
	}
	constexpr uint64_t Offset = 0x539fa9f;
	// The call to the string compare and its test come first, so another game version does not match.
	static constexpr uint8_t Before[7]   = {0xe8, 0x03, 0x0b, 0x60, 0xfc, 0x85, 0xc0};
	static constexpr uint8_t Expected[4] = {0x0f, 0x94, 0x43, 0x40};
	static constexpr uint8_t Patched[4]  = {0xc6, 0x43, 0x40, 0x01};
	const uint64_t           address     = eboot_base + Offset;
	const auto               offset_print = static_cast<unsigned long long>(Offset);
	if (!Common::VirtualMemory::IsReadable(address - sizeof(Before), sizeof(Before) + sizeof(Expected))) {
		::printf("NHL27CHEL: intro animation default not patched: eboot+0x%llx is not readable\n", offset_print);
		return;
	}
	const auto* current = reinterpret_cast<const uint8_t*>(address);
	if (std::memcmp(current, Patched, sizeof(Patched)) == 0) {
		return;
	}
	if (std::memcmp(current - sizeof(Before), Before, sizeof(Before)) != 0 ||
	    std::memcmp(current, Expected, sizeof(Expected)) != 0) {
		::printf("NHL27CHEL: intro animation default not patched: the bytes at eboot+0x%llx differ (other game "
		         "version?)\n",
		         offset_print);
		return;
	}
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	void* ptr         = reinterpret_cast<void*>(static_cast<uintptr_t>(address));
	DWORD old_protect = 0;
	if (VirtualProtect(ptr, sizeof(Patched), PAGE_EXECUTE_READWRITE, &old_protect) == 0) {
		::printf("NHL27CHEL: intro animation default not patched: VirtualProtect failed (0x%08lx)\n",
		         static_cast<unsigned long>(GetLastError()));
		return;
	}
	std::memcpy(ptr, Patched, sizeof(Patched));
	DWORD unused = 0;
	(void)VirtualProtect(ptr, sizeof(Patched), old_protect, &unused);
	Common::VirtualMemory::FlushInstructionCache(address, sizeof(Patched));
	::printf("NHL27CHEL: intro animation default patched at eboot+0x%llx\n", offset_print);
#else
	::printf("NHL27CHEL: intro animation default not patched: not supported on this platform\n");
#endif
}

void StartNhlResolutionScale(uint64_t eboot_base) {
	const char* env = std::getenv("KYTY_NHL_RES_SCALE");
	if (env == nullptr || eboot_base == 0) {
		return;
	}
	const float scale = std::strtof(env, nullptr);
	if (!(scale >= 0.25f && scale <= 2.0f)) {
		::printf("NHL27RES: ignoring KYTY_NHL_RES_SCALE=%s (expected 0.25..2.0)\n", env);
		return;
	}
	// KYTY_NHL_RES_CUT_PATCH (default 1; 0 = as before 2026-11-22, the game puts its scale back at every
	// scene change): see NhlPatchCutStores.
	if (const char* cut = std::getenv("KYTY_NHL_RES_CUT_PATCH"); cut == nullptr || std::atoi(cut) != 0) {
		NhlPatchCutStores(eboot_base);
	} else {
		::printf("NHL27RES: cut stores not patched (KYTY_NHL_RES_CUT_PATCH=0)\n");
	}
	// KYTY_NHL_RES_POLL_MS (default 1; 50 = v0.40.0 and older): how often the scale is checked. The game
	// puts its own scale (0.91666) back at scene changes; a frame rendered at it makes the upscaler
	// re-create itself twice (to 3520x1980 and back), a long frame each time.
	int poll_ms = 1;
	if (const char* value = std::getenv("KYTY_NHL_RES_POLL_MS"); value != nullptr) {
		const int parsed = std::atoi(value);
		if (parsed >= 1 && parsed <= 1000) poll_ms = parsed;
	}
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	const char* watch_env = std::getenv("KYTY_NHL_RES_WATCH");
	const bool  watch     = watch_env != nullptr && std::atoi(watch_env) == 1;
#else
	const bool watch = false;
#endif
	std::thread([eboot_base, scale, poll_ms, watch] {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		g_nhl_poller_tid.store(GetCurrentThreadId(), std::memory_order_relaxed);
		bool watching = false;
#else
		(void)watch;
#endif
		constexpr uint64_t SlotOffset     = 0xf1ef808;
		constexpr uint64_t ScaleOffset    = 0x170;
		constexpr uint64_t ScaleMinOffset = 0xc0;
		uint64_t           announced      = 0;
		uint32_t           writes         = 0;
		uint32_t           polls          = 0;
		const auto         poll_start     = std::chrono::steady_clock::now();
		for (;;) {
			std::this_thread::sleep_for(std::chrono::milliseconds(poll_ms));
			if (++polls == 2000) {
				const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
				                                                            poll_start).count();
				::printf("NHL27RES: poll_ms=%d achieved=%.2f ms\n", poll_ms, ms / polls);
			}
			uint64_t settings = 0;
			if (!NhlReadGuest(eboot_base + SlotOffset, &settings,
			                                            sizeof(settings)) ||
			    settings == 0 || (settings & 0xfu) != 0) {
				continue;
			}
			float current = 0.0f;
			float current_min = 0.0f;
			if (!NhlReadGuest(settings + ScaleOffset, &current,
			                                            sizeof(current)) ||
			    !NhlReadGuest(settings + ScaleMinOffset, &current_min,
			                                            sizeof(current_min))) {
				continue;
			}
			// Only touch what looks like the expected fields: ResolutionScale in (0, 2], and the
			// minimum either -1 ("90% of scale") or a scale.
			if (!(current > 0.0f && current <= 2.0f) ||
			    !(current_min == -1.0f || (current_min > 0.0f && current_min <= 2.0f))) {
				if (announced != settings) {
					announced = settings;
					::printf("NHL27RES: settings at 0x%016llx look wrong (scale=%g min=%g); "
					         "not patching\n",
					         static_cast<unsigned long long>(settings), current, current_min);
				}
				continue;
			}
			if (announced != settings) {
				announced = settings;
				uint8_t drs = 0;
				(void)NhlReadGuest(settings + 0x211, &drs, 1);
				::printf("NHL27RES: settings at 0x%016llx scale=%g min=%g drs=%u -> %g\n",
				         static_cast<unsigned long long>(settings), current, current_min,
				         static_cast<unsigned>(drs), scale);
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
				if (watch && !watching) {
					watching = true;
					StartNhlResolutionWatch(settings, eboot_base);
				}
#endif
			}
			if (current != scale || current_min != scale) {
				const bool wrote = NhlWriteGuest(settings + ScaleOffset, &scale, sizeof(scale)) &&
				                   NhlWriteGuest(settings + ScaleMinOffset, &scale, sizeof(scale));
				if (++writes <= 2000) {
					::printf("NHL27RES: %s scale %g (was %g, min %g)\n", wrote ? "applied" : "FAILED to write",
					         scale, current, current_min);
				}
			}
		}
	}).detach();
}

// KYTY_NHL_SET=<Class.Field=value[,...]> (NHL 27 PPSA34063 v01.003.001): hold named render settings of the game
// (classes "WorldRender" and "Render") at the given values, for example
// "WorldRender.DynamicAoQualityLevel=0,WorldRender.ForceDisableSSR=1". Each field is looked up by its name in the
// game's own reflection table, so a different game version finds nothing and changes nothing. The value the game
// had is kept and put back when the field leaves the list.
// KYTY_NHL_SET_FILE=<path>: the list is read from this file instead, again each time the file changes (test runs).
// KYTY_NHL_SET_DUMP=<seconds>: print all settings with their values once, that many seconds after the start.
struct NhlClass {
	const char* name;
	uint64_t    slot;
	uint64_t    table;
	uint32_t    fields;
	uint32_t    size;
};
constexpr NhlClass NhlClasses[] = {
    {"WorldRender", 0xf4ad810, 0xebfffc0, 568, 0x914},
    {"Render", 0xf1ef808, 0xe9e4530, 188, 0x230},
};
enum class NhlKind : uint32_t { None, Bool, Int, Float };
struct NhlField {
	std::string     key;
	const NhlClass* klass      = nullptr;
	uint64_t        offset     = 0;
	NhlKind         kind       = NhlKind::None;
	uint32_t        value      = 0;
	uint32_t        original   = 0;
	uint32_t        writes     = 0;
	uint64_t        seen       = 0;
	bool            has_before = false;
};
struct NhlFieldEntry {
	uint64_t name;
	uint64_t hash;
	uint64_t offset;
	uint64_t type;
};

bool NhlFieldName(uint64_t address, char* out, size_t size) {
	for (size_t i = 0; i < size; i++) {
		if (!NhlReadGuest(address + i, &out[i], 1)) return false;
		if (out[i] == 0) return i != 0;
	}
	return false;
}

NhlKind NhlFieldKind(uint64_t eboot_base, uint64_t type) {
	switch (type - eboot_base) {
		case 0x108ce3e0: return NhlKind::Bool;
		case 0x108ce7f0:
		case 0x108ce8c0:
		case 0xf399e00:
		case 0x10b891a0:
		case 0x10b89600:
		case 0x10b89650:
		case 0x109984f8: return NhlKind::Int;
		case 0x108ceb30: return NhlKind::Float;
		default: return NhlKind::None;
	}
}

// Walks the game's field table; `visit` sees every readable entry and stops the walk with true.
template <typename Visit>
bool NhlWalkFields(uint64_t eboot_base, const NhlClass& klass, Visit&& visit) {
	for (uint32_t i = 0; i < klass.fields; i++) {
		NhlFieldEntry entry {};
		char          name[96] = {};
		if (!NhlReadGuest(eboot_base + klass.table + uint64_t {32} * i, &entry, sizeof(entry)) ||
		    entry.offset >= klass.size || !NhlFieldName(entry.name, name, sizeof(name))) {
			return false;
		}
		if (visit(name, entry)) return true;
	}
	return false;
}

bool NhlParseField(uint64_t eboot_base, const std::string& text, NhlField* out) {
	const auto equal = text.find('=');
	const auto dot   = text.find('.');
	if (equal == std::string::npos || dot == std::string::npos || dot > equal) return false;
	const auto class_name = text.substr(0, dot);
	const auto field_name = text.substr(dot + 1, equal - dot - 1);
	const auto value      = text.substr(equal + 1);
	for (const auto& klass: NhlClasses) {
		if (class_name != klass.name) continue;
		out->klass = &klass;
		out->key   = text.substr(0, equal);
		if (!NhlWalkFields(eboot_base, klass, [&](const char* name, const NhlFieldEntry& entry) {
			    if (field_name != name) return false;
			    out->offset = entry.offset;
			    out->kind   = NhlFieldKind(eboot_base, entry.type);
			    return true;
		    })) {
			return false;
		}
		switch (out->kind) {
			case NhlKind::Bool: out->value = std::atoi(value.c_str()) != 0 ? 1u : 0u; return true;
			case NhlKind::Int: out->value = static_cast<uint32_t>(std::atoi(value.c_str())); return true;
			case NhlKind::Float: out->value = std::bit_cast<uint32_t>(std::strtof(value.c_str(), nullptr)); return true;
			default: return false;
		}
	}
	return false;
}

std::string NhlValueText(NhlKind kind, uint32_t value) {
	char text[48] = {};
	if (kind == NhlKind::Float) {
		(void)std::snprintf(text, sizeof(text), "%g", std::bit_cast<float>(value));
	} else {
		(void)std::snprintf(text, sizeof(text), "%d", static_cast<int>(value));
	}
	return text;
}

uint64_t NhlInstance(uint64_t eboot_base, const NhlClass& klass) {
	uint64_t instance = 0;
	if (!NhlReadGuest(eboot_base + klass.slot, &instance, sizeof(instance)) || instance == 0 ||
	    (instance & 0xfu) != 0) {
		return 0;
	}
	uint8_t last = 0;
	return NhlReadGuest(instance + klass.size - 1, &last, 1) ? instance : 0;
}

void NhlDumpSettings(uint64_t eboot_base) {
	for (const auto& klass: NhlClasses) {
		const auto instance = NhlInstance(eboot_base, klass);
		::printf("NHL27SET dump %s instance=0x%016llx\n", klass.name, static_cast<unsigned long long>(instance));
		if (instance == 0) continue;
		(void)NhlWalkFields(eboot_base, klass, [&](const char* name, const NhlFieldEntry& entry) {
			const auto kind  = NhlFieldKind(eboot_base, entry.type);
			uint32_t   value = 0;
			if (kind != NhlKind::None &&
			    NhlReadGuest(instance + entry.offset, &value, kind == NhlKind::Bool ? 1 : 4)) {
				::printf("NHL27SET %s.%s=%s\n", klass.name, name, NhlValueText(kind, value).c_str());
			}
			return false;
		});
	}
}

void StartNhlSettings(uint64_t eboot_base) {
	const char* list_env = std::getenv("KYTY_NHL_SET");
	const char* file_env = std::getenv("KYTY_NHL_SET_FILE");
	const char* dump_env = std::getenv("KYTY_NHL_SET_DUMP");
	if (eboot_base == 0 || (list_env == nullptr && file_env == nullptr && dump_env == nullptr)) return;
	const std::string list   = list_env != nullptr ? list_env : "";
	const std::string file   = file_env != nullptr ? file_env : "";
	const int         dump_s = dump_env != nullptr ? std::atoi(dump_env) : 0;
	std::thread([eboot_base, list, file, dump_s] {
		std::vector<NhlField> fields;
		std::string           current;
		bool                  parsed = false;
		bool                  dumped = dump_s <= 0;
		uint32_t              tick   = 0;
		const auto            start  = std::chrono::steady_clock::now();
		for (;; tick++) {
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
			if (NhlInstance(eboot_base, NhlClasses[0]) == 0 || NhlInstance(eboot_base, NhlClasses[1]) == 0) continue;
			if (!dumped && seconds >= dump_s) {
				dumped = true;
				NhlDumpSettings(eboot_base);
			}
			std::string wanted = list;
			if (!file.empty()) {
				if (parsed && tick % 10 != 0) {
					wanted = current;
				} else {
					wanted.clear();
					if (auto* f = std::fopen(file.c_str(), "rb"); f != nullptr) {
						char       buffer[4096];
						const auto size = std::fread(buffer, 1, sizeof(buffer), f);
						(void)std::fclose(f);
						wanted.assign(buffer, size);
					}
				}
			}
			if (!parsed || wanted != current) {
				parsed  = true;
				current = wanted;
				for (const auto& field: fields) {
					const auto instance = NhlInstance(eboot_base, *field.klass);
					if (field.has_before && instance != 0 && instance == field.seen) {
						(void)NhlWriteGuest(instance + field.offset, &field.original,
						                    field.kind == NhlKind::Bool ? 1 : 4);
					}
				}
				fields.clear();
				std::string item;
				const auto  add = [&] {
					if (item.empty()) return;
					NhlField field;
					if (NhlParseField(eboot_base, item, &field)) {
						fields.push_back(field);
					} else {
						::printf("NHL27SET ignored: %s\n", item.c_str());
					}
					item.clear();
				};
				for (const char c: current) {
					if (c == ',' || c == ';' || c == ' ' || c == '\n' || c == '\r') {
						add();
					} else {
						item += c;
					}
				}
				add();
				::printf("NHL27SET t=%.1f fields=%zu list=%s\n", seconds, fields.size(),
				         current.substr(0, current.find_first_of("\r\n")).c_str());
			}
			for (auto& field: fields) {
				const auto instance = NhlInstance(eboot_base, *field.klass);
				if (instance == 0) continue;
				const auto size = field.kind == NhlKind::Bool ? size_t {1} : size_t {4};
				uint32_t   now  = 0;
				if (!NhlReadGuest(instance + field.offset, &now, size)) continue;
				if (!field.has_before || field.seen != instance) {
					field.has_before = true;
					field.seen       = instance;
					field.original   = now;
					::printf("NHL27SET %s %s -> %s\n", field.key.c_str(), NhlValueText(field.kind, now).c_str(),
					         NhlValueText(field.kind, field.value).c_str());
				}
				if (now == field.value) continue;
				if (field.writes != 0) field.original = now; // the game wrote a new value itself
				const bool wrote = NhlWriteGuest(instance + field.offset, &field.value, size);
				if (++field.writes <= 5 && (field.writes > 1 || !wrote)) {
					::printf("NHL27SET %s was %s again%s\n", field.key.c_str(), NhlValueText(field.kind, now).c_str(),
					         wrote ? "" : "; the write FAILED");
				}
			}
		}
	}).detach();
}

} // namespace

Program::Program() = default;

Program::~Program() = default;

static void FreeTlsBlock(ThreadLocalStorage::Block* block) {
	if (block == nullptr || block->ptr == nullptr) {
		return;
	}

	if (block->free_func != nullptr) {
		block->free_func(block->ptr);
	} else if (block->vm_alloc) {
		EXIT_IF(!Libs::LibKernel::Memory::FreeGuestMemory(reinterpret_cast<uint64_t>(block->ptr),
		                                                  block->alloc_size));
	} else {
		delete[] block->ptr;
	}

	block->ptr        = nullptr;
	block->free_func  = nullptr;
	block->vm_alloc   = false;
	block->alloc_size = 0;
}

static uint64_t AlignUp(uint64_t value, uint64_t alignment) {
	return alignment != 0 ? (value + alignment - 1) & ~(alignment - 1) : value;
}

ThreadLocalStorage::~ThreadLocalStorage() {
	for (auto& [_, block]: tlss) {
		FreeTlsBlock(&block);
	}
}

using atexit_func_t = KYTY_SYSV_ABI void (*)();
using entry_func_t  = KYTY_SYSV_ABI void (*)(EntryParams* params, atexit_func_t atexit_func);
using module_ini_fini_func_t = KYTY_SYSV_ABI int (*)(size_t args, const void* argp,
                                                     module_func_t func);

enum class BindType { Unknown, Local, Global, Weak };

struct RelocationInfo {
	bool        resolved   = false;
	BindType    bind       = BindType::Unknown;
	SymbolType  type       = SymbolType::Unknown;
	uint64_t    value      = 0;
	uint64_t    vaddr      = 0;
	uint64_t    base_vaddr = 0;
	std::string name;
	std::string dbg_name;
	bool        bind_self = false;
};

struct StubbedImportRecord {
	uint32_t    index       = 0;
	uint64_t    patch_vaddr = 0;
	uint64_t    thunk_vaddr = 0;
	std::string name;
	SymbolType  type = SymbolType::Unknown;
	BindType    bind = BindType::Unknown;
	std::string program;
};

static std::vector<StubbedImportRecord> g_stubbed_imports;
static std::atomic_uint32_t             g_unresolved_stub_call_log_count {0};
static std::vector<uint64_t>            g_unresolved_stub_thunk_pages;
static uint64_t                         g_unresolved_stub_thunk_offset = 0;
static constexpr uint64_t               UNRESOLVED_STUB_PAGE_SIZE      = 4096;

static KYTY_SYSV_ABI uint64_t UnresolvedImportStub(uint64_t record_id);

static bool PatchGuestMemory64(uint64_t vaddr, uint64_t value) {
	auto* ptr     = reinterpret_cast<uint64_t*>(vaddr);
	bool  changed = (*ptr != value);
	std::memcpy(ptr, &value, sizeof(value));
	return changed;
}

static uint64_t AllocateUnresolvedImportThunk(uint64_t record_id) {
	constexpr uint64_t thunk_size = 34;

	if (g_unresolved_stub_thunk_pages.empty() ||
	    g_unresolved_stub_thunk_offset + thunk_size > UNRESOLVED_STUB_PAGE_SIZE) {
		auto page = Libs::LibKernel::Memory::AllocateRuntimeMemory(
		    0, UNRESOLVED_STUB_PAGE_SIZE, Common::VirtualMemory::Mode::ExecuteReadWrite,
		    "unresolved_import_thunk");
		EXIT_NOT_IMPLEMENTED(page == 0);
		g_unresolved_stub_thunk_pages.push_back(page);
		g_unresolved_stub_thunk_offset = 0;
	}

	auto* code = reinterpret_cast<uint8_t*>(g_unresolved_stub_thunk_pages.back() +
	                                        g_unresolved_stub_thunk_offset);
	g_unresolved_stub_thunk_offset += thunk_size;

	uint8_t bytes[thunk_size] = {
	    0x48, 0x83, 0xec, 0x08,               // sub rsp, 8
	    0x48, 0xbf, 0, 0, 0, 0, 0, 0, 0, 0, // mov rdi, record_id
	    0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, // mov rax, UnresolvedImportStub
	    0xff, 0xd0,                           // call rax
	    0x48, 0x83, 0xc4, 0x08,               // add rsp, 8
	    0x0f, 0x57, 0xc0,                     // xorps xmm0, xmm0
	    0xc3,                                 // ret
	};
	const auto target = reinterpret_cast<uint64_t>(UnresolvedImportStub);
	std::memcpy(bytes + 6, &record_id, sizeof(record_id));
	std::memcpy(bytes + 16, &target, sizeof(target));
	std::memcpy(code, bytes, sizeof(bytes));
	Common::VirtualMemory::FlushInstructionCache(reinterpret_cast<uint64_t>(code), thunk_size);
	return reinterpret_cast<uint64_t>(code);
}

static uint64_t RegisterStubbedImport(uint32_t index, const Program* program,
                                      const RelocationInfo& ri) {
	for (const auto& record: g_stubbed_imports) {
		if (record.patch_vaddr == ri.vaddr) {
			return record.thunk_vaddr;
		}
	}

	StubbedImportRecord record {};
	record.index       = index;
	record.patch_vaddr = ri.vaddr;
	record.name        = ri.name;
	record.type        = ri.type;
	record.bind        = ri.bind;
	record.program     = Common::PathToString(program->file_name);
	g_stubbed_imports.push_back(record);
	const auto record_id                     = g_stubbed_imports.size() - 1;
	const auto thunk                         = AllocateUnresolvedImportThunk(record_id);
	g_stubbed_imports[record_id].thunk_vaddr = thunk;
	return thunk;
}

static KYTY_SYSV_ABI uint64_t UnresolvedImportStub(uint64_t record_id) {
	Common::DebugCounters::Add(Common::DebugCounters::Counter::UnresolvedImportCalls);
	const auto log_index = g_unresolved_stub_call_log_count.fetch_add(1);
	if (log_index < 1024) {
		if (record_id < g_stubbed_imports.size()) {
			const auto& record = g_stubbed_imports[record_id];
			printf("Unresolved import stub called: %s\n", record.name.c_str());
			// NHL 27 calls Coredump when it gives up (a hang at the match-load screen): which
			// thread, and the guest code addresses on its stack (the first calls only).
			static std::atomic<uint32_t> coredump_reports {0};
			if (record.name.find("Coredump") != std::string::npos &&
			    coredump_reports.fetch_add(1, std::memory_order_relaxed) < 4) {
				char thread_name[64] = "(host thread)";
				if (auto self = Libs::LibKernel::PthreadSelfOrNull(); self != nullptr) {
					if (Libs::LibKernel::PthreadGetname(self, thread_name) != 0) {
						std::snprintf(thread_name, sizeof(thread_name), "(unnamed guest thread)");
					}
				}
				std::string frames;
				const auto* stack = static_cast<const uint64_t*>(__builtin_frame_address(0));
				for (int i = 0, found = 0; i < 1024 && found < 24; i++) {
					const uint64_t word = stack[i];
					if (word >= 0x900000000ull && word < 0xa00000000ull) {
						frames += fmt::format(" {:x}", word);
						found++;
					}
				}
				printf("NHL27COREDUMP: thread=%s guest return addresses:%s\n", thread_name, frames.c_str());
				std::fflush(stdout);
				// NHL27FREEZE: the first call writes freeze_<time>.dmp (waits up to 10 s for it).
				Common::FreezeDump::OnGameCoredump(thread_name);
			}
			LOGF("Unresolved import stub called [%u]: patch_vaddr=0x%016" PRIx64
			     " jmprela_index=%" PRIu32 " symbol=%s type=%s bind=%s program=%s\n",
			     log_index, record.patch_vaddr, record.index, record.name.c_str(),
			     magic_enum::enum_name(record.type), magic_enum::enum_name(record.bind),
			     record.program.c_str());
		} else {
			printf("Unresolved import stub called: <bad-record>\n");
			LOGF("Unresolved import stub called [%u]: record_id=%" PRIu64 " symbol=<bad-record>\n",
			     log_index, record_id);
		}
	}
	return 0;
}

constexpr uint64_t SYSTEM_RESERVED  = 0x800000000u;
constexpr uint64_t CODE_BASE_INCR   = 0x010000000u;
constexpr uint64_t INVALID_OFFSET   = 0x040000000u;
constexpr uint64_t CODE_BASE_OFFSET = 0x100000000u;
constexpr uint64_t INVALID_MEMORY   = SYSTEM_RESERVED + INVALID_OFFSET;

static uint64_t g_desired_base_addr = SYSTEM_RESERVED + CODE_BASE_OFFSET;
static uint64_t g_invalid_memory    = 0;

static Program*              g_tls_main_program        = nullptr;
static thread_local Program* g_tls_cached_main_program = nullptr;
static thread_local uint8_t* g_tls_cached_main_tcb     = nullptr;

static KYTY_SYSV_ABI void RunEntry(uint64_t addr, EntryParams* params, atexit_func_t atexit_func,
                                   void* stack_top) {
#if defined(__x86_64__) || defined(_M_X64)
	auto* func = reinterpret_cast<entry_func_t>(addr);

	if (stack_top != nullptr) {
		const auto aligned_stack_top =
		    reinterpret_cast<uintptr_t>(stack_top) & ~static_cast<uintptr_t>(0x0f);
		const auto guest_rsp = aligned_stack_top - 2u * sizeof(uintptr_t);
		const auto guest_rbp = guest_rsp;

		auto* guest_root_frame = reinterpret_cast<uintptr_t*>(guest_rbp);
		guest_root_frame[0]    = 0;
		guest_root_frame[1]    = 0;

#if defined(__APPLE__)
		// Clang on macOS can allocate plain "r" inputs to r12/r13, which the template
		// clobbers before consuming them. Pin the inputs to registers the SysV guest
		// preserves without changing register allocation on Windows or Linux.
		register entry_func_t func_reg asm("rbx")      = func;
		register uintptr_t    guest_rsp_reg asm("r14") = guest_rsp;
		register uintptr_t    guest_rbp_reg asm("r15") = guest_rbp;
#endif

#if defined(__APPLE__)
		asm volatile(
		    "pushq %%r12\n\t"
		    "pushq %%r13\n\t"
		    "movq %%rsp, %%r12\n\t"
		    "movq %%rbp, %%r13\n\t"
		    "movq %[guest_rsp], %%rsp\n\t"
		    "movq %[guest_rbp], %%rbp\n\t"
		    "callq *%[func]\n\t"
		    "movq %%r13, %%rbp\n\t"
		    "movq %%r12, %%rsp\n\t"
		    "popq %%r13\n\t"
		    "popq %%r12\n\t"
		    :
		    : [func] "r"(func_reg), "D"(params),
		      "S"(atexit_func), [guest_rsp] "r"(guest_rsp_reg), [guest_rbp] "r"(guest_rbp_reg)
		    : "cc", "memory", "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "xmm0", "xmm1", "xmm2",
		      "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12",
		      "xmm13", "xmm14", "xmm15");
#elif KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		// Windows stack probes use the TEB stack limits during the guest stack switch.
		// bounds, which describe the host stack and are invalid while RSP is in guest memory.
		register entry_func_t func_reg asm("rbx")     = func;
		register uintptr_t    guest_rsp_reg asm("r8") = guest_rsp;
		register uintptr_t    guest_rbp_reg asm("r9") = guest_rbp;
		asm volatile("pushq %%r12\n\t"
		             "pushq %%r13\n\t"
		             "pushq %%r14\n\t"
		             "pushq %%r15\n\t"
		             "movq %%gs:0x08, %%r14\n\t"
		             "movq %%gs:0x10, %%r15\n\t"
		             "movq %[guest_stack_base], %%rcx\n\t"
		             "movq %%rcx, %%gs:0x08\n\t"
		             "xorq %%rcx, %%rcx\n\t"
		             "movq %%rcx, %%gs:0x10\n\t"
		             "movq %%rsp, %%r12\n\t"
		             "movq %%rbp, %%r13\n\t"
		             "movq %[guest_rsp], %%rsp\n\t"
		             "movq %[guest_rbp], %%rbp\n\t"
		             "callq *%[func]\n\t"
		             "movq %%r13, %%rbp\n\t"
		             "movq %%r12, %%rsp\n\t"
		             "movq %%r14, %%gs:0x08\n\t"
		             "movq %%r15, %%gs:0x10\n\t"
		             "popq %%r15\n\t"
		             "popq %%r14\n\t"
		             "popq %%r13\n\t"
		             "popq %%r12\n\t"
		             : [guest_rsp] "+r"(guest_rsp_reg), [guest_rbp] "+r"(guest_rbp_reg)
		             : [func] "r"(func_reg), "D"(params), "S"(atexit_func),
		               [guest_stack_base] "m"(Common::HostException::g_guest_stack_base)
		             : "cc", "memory", "rax", "rcx", "rdx", "r10", "r11", "xmm0", "xmm1", "xmm2",
		               "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11",
		               "xmm12", "xmm13", "xmm14", "xmm15");
#else
		// Clobbers prevent inputs from being allocated to r12/r13.
		asm volatile("movq %%rsp, %%r12\n\t"
		             "movq %%rbp, %%r13\n\t"
		             "movq %[guest_rsp], %%rsp\n\t"
		             "movq %[guest_rbp], %%rbp\n\t"
		             "callq *%[func]\n\t"
		             "movq %%r13, %%rbp\n\t"
		             "movq %%r12, %%rsp\n\t"
		             :
		             : [func] "r"(func), "D"(params),
		               "S"(atexit_func), [guest_rsp] "r"(guest_rsp), [guest_rbp] "r"(guest_rbp)
		             : "cc", "memory", "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "r12", "r13",
		               "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8",
		               "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
#endif
		return;
	}

	uintptr_t guest_root_frame[2] = {};

#if defined(__APPLE__)
	register entry_func_t func_reg asm("rbx")      = func;
	register uintptr_t    guest_rbp_reg asm("r14") = reinterpret_cast<uintptr_t>(guest_root_frame);
#endif

#if defined(__APPLE__) || KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	asm volatile("pushq %%r12\n\t"
	             "pushq %%r13\n\t"
	             "movq %%rbp, %%r12\n\t"
	             "movq %[guest_rbp], %%rbp\n\t"
	             "callq *%[func]\n\t"
	             "movq %%r12, %%rbp\n\t"
	             "popq %%r13\n\t"
	             "popq %%r12\n\t"
	             :
#if defined(__APPLE__)
	             : [func] "r"(func_reg), "D"(params),
	               "S"(atexit_func), [guest_rbp] "r"(guest_rbp_reg)
#else
	             : [func] "r"(func), "D"(params),
	               "S"(atexit_func), [guest_rbp] "r"(guest_root_frame)
#endif
	             : "cc", "memory", "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "xmm0", "xmm1",
	               "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11",
	               "xmm12", "xmm13", "xmm14", "xmm15");
#else
	// Keep inputs out of r12.
	asm volatile("movq %%rbp, %%r12\n\t"
	             "movq %[guest_rbp], %%rbp\n\t"
	             "callq *%[func]\n\t"
	             "movq %%r12, %%rbp\n\t"
	             :
	             : [func] "r"(func), "D"(params),
	               "S"(atexit_func), [guest_rbp] "r"(guest_root_frame)
	             : "cc", "memory", "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "r12", "xmm0",
	               "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10",
	               "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
#endif
#else
	(void)stack_top;
	reinterpret_cast<entry_func_t>(addr)(params, atexit_func);
#endif
}

#if defined(KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS)
struct MainEntryStackTestState {
	bool      called = false;
	uintptr_t rsp    = 0;
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	uintptr_t teb_stack_base  = UINTPTR_MAX;
	uintptr_t teb_stack_limit = UINTPTR_MAX;
	volatile char* read_only_page = nullptr;
#endif
};

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
static volatile char* g_main_entry_test_page = nullptr;

// What the emulator does all the time: a write to a protected page is allowed and the thread goes on.
static LONG CALLBACK MainEntryStackTestFilter(PEXCEPTION_POINTERS exception) {
	const auto* record = exception->ExceptionRecord;
	DWORD       old    = 0;
	if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
	    record->ExceptionInformation[1] != reinterpret_cast<uintptr_t>(g_main_entry_test_page) ||
	    VirtualProtect(const_cast<char*>(g_main_entry_test_page), 1, PAGE_READWRITE, &old) == 0) {
		return EXCEPTION_CONTINUE_SEARCH;
	}
	return EXCEPTION_CONTINUE_EXECUTION;
}
#endif

static KYTY_SYSV_ABI void TestMainEntryStackCallback(EntryParams* params,
                                                     atexit_func_t /*atexit_func*/) {
	auto* state = reinterpret_cast<MainEntryStackTestState*>(const_cast<char*>(params->argv[0]));
	asm volatile("pushq %%r15\n\t"
	             "pushq %%r14\n\t"
	             "popq %%r14\n\t"
	             "popq %%r15\n\t"
	             :
	             :
	             : "memory");
	asm volatile("movq %%rsp, %0" : "=r"(state->rsp) : : "memory");
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	asm volatile("movq %%gs:0x08, %0\n\t"
	             "movq %%gs:0x10, %1\n\t"
	             : "=r"(state->teb_stack_base), "=r"(state->teb_stack_limit)
	             :
	             : "memory");
	*state->read_only_page = 1;
#endif
	state->called = true;
}

bool TestMainEntryUsesGuestStack() {
	constexpr uint64_t stack_size = 0x10000;
	const auto         stack_base = Libs::LibKernel::Memory::AllocateRuntimeMemory(
	    0, stack_size, Common::VirtualMemory::Mode::ReadWrite, "main_entry_stack_test");
	if (stack_base == 0) {
		return false;
	}

	MainEntryStackTestState state {};
	EntryParams             params {};
	params.argv[0] = reinterpret_cast<const char*>(&state);
	std::memset(reinterpret_cast<void*>(stack_base), 0xcd, stack_size);
	auto* root_frame = reinterpret_cast<const uintptr_t*>(stack_base + stack_size) - 2;

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	uintptr_t original_teb_stack_base  = 0;
	uintptr_t original_teb_stack_limit = 0;
	asm volatile("movq %%gs:0x08, %0\n\t"
	             "movq %%gs:0x10, %1\n\t"
	             : "=r"(original_teb_stack_base), "=r"(original_teb_stack_limit)
	             :
	             : "memory");
	auto* page = static_cast<char*>(VirtualAlloc(nullptr, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READONLY));
	state.read_only_page   = page;
	g_main_entry_test_page = page;
	void* filter           = AddVectoredExceptionHandler(1, MainEntryStackTestFilter);
#endif

	RunEntry(reinterpret_cast<uint64_t>(TestMainEntryStackCallback), &params, nullptr,
	         reinterpret_cast<void*>(stack_base + stack_size));

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	uintptr_t restored_teb_stack_base  = 0;
	uintptr_t restored_teb_stack_limit = 0;
	asm volatile("movq %%gs:0x08, %0\n\t"
	             "movq %%gs:0x10, %1\n\t"
	             : "=r"(restored_teb_stack_base), "=r"(restored_teb_stack_limit)
	             :
	             : "memory");
	RemoveVectoredExceptionHandler(filter);
	const bool written = page[0] == 1;
	VirtualFree(page, 0, MEM_RELEASE);
	const bool teb_ok = written && state.teb_stack_base == Common::HostException::g_guest_stack_base &&
	                    state.teb_stack_limit == 0 &&
	                    restored_teb_stack_base == original_teb_stack_base &&
	                    restored_teb_stack_limit == original_teb_stack_limit;
#else
	constexpr bool teb_ok = true;
#endif

	const bool rsp_ok  = state.rsp >= stack_base && state.rsp < stack_base + stack_size;
	const bool root_ok = root_frame[0] == 0 && root_frame[1] == 0;
	const bool freed   = Libs::LibKernel::Memory::FreeGuestMemory(stack_base, stack_size);
	return state.called && rsp_ok && root_ok && teb_ok && freed;
}

bool TestModuleRelocationUsesWritableHostMapping() {
	constexpr uint64_t page_size = 0x4000;
	constexpr uint64_t value     = 0x4b59545950415443;
	const auto         base      = Libs::LibKernel::Memory::AllocateProgramMemory(
	    0, page_size, Common::VirtualMemory::Mode::ReadWrite, "host_only_patch_test");
	if (base == 0) {
		return false;
	}
	Libs::LibKernel::Memory::SetProgramMemoryProtection(base, page_size,
	                                                    Common::VirtualMemory::Mode::Read);

	Libs::LibKernel::Memory::VirtualQueryInfo before {};
	Libs::LibKernel::Memory::VirtualQueryInfo after {};
	const bool                                before_ok =
	    Libs::LibKernel::Memory::KernelVirtualQuery(reinterpret_cast<const void*>(base), 0, &before,
	                                                sizeof(before)) == 0;
	const bool changed  = PatchGuestMemory64(base, value);
	const bool after_ok = Libs::LibKernel::Memory::KernelVirtualQuery(
	                          reinterpret_cast<const void*>(base), 0, &after, sizeof(after)) == 0;
	const bool value_ok = *reinterpret_cast<const uint64_t*>(base) == value;
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	MEMORY_BASIC_INFORMATION mbi {};
	const bool               host_mode_ok =
	    VirtualQuery(reinterpret_cast<const void*>(base), &mbi, sizeof(mbi)) != 0 &&
	    mbi.Protect == PAGE_READWRITE;
#else
	constexpr bool host_mode_ok = true;
#endif
	const bool freed = Libs::LibKernel::Memory::FreeGuestMemory(base, page_size);

	return before_ok && after_ok && changed && value_ok && host_mode_ok && freed &&
	       before.protection == after.protection;
}
#endif

static uint64_t GetAlignedSize(const Elf64_Phdr* p) {
	return (p->p_align != 0 ? (p->p_memsz + (p->p_align - 1)) & ~(p->p_align - 1) : p->p_memsz);
}

static void DbgDumpSymbols(const std::string& folder, Elf64_Sym* symbols, uint64_t size,
                           const char* names) {
	auto folder_str = Common::FixDirectorySlash(folder);

	Common::File::CreateDirectories(folder_str);

	Common::File f;
	f.Create(folder_str + "symbols.txt");

	for (auto* sym = symbols;
	     reinterpret_cast<uint8_t*>(sym) < reinterpret_cast<uint8_t*>(symbols) + size; sym++) {
		f.Printf("----\n");
		f.Printf("st_name = %" PRIu32 ", %s\n", sym->st_name, names + sym->st_name);
		f.Printf("st_info = 0x%02" PRIx8 "\n", sym->st_info);
		f.Printf("st_other = 0x%02" PRIx8 "\n", sym->st_other);
		f.Printf("st_shndx = 0x%04" PRIx16 "\n", sym->st_shndx);
		f.Printf("st_value = 0x%016" PRIx64 "\n", sym->st_value);
		f.Printf("st_size = %" PRIu64 "\n", sym->st_size);
	}

	f.Close();
}

static void DbgDumpRela(const std::string& folder, Elf64_Rela* records, uint64_t size,
                        const char* /*names*/, const char* file_name) {
	auto folder_str = Common::FixDirectorySlash(folder);

	Common::File::CreateDirectories(folder_str);

	Common::File f;
	f.Create(folder_str + file_name);

	for (auto* r = records;
	     reinterpret_cast<uint8_t*>(r) < reinterpret_cast<uint8_t*>(records) + size; r++) {
		f.Printf("----\n"
		         "r_offset = 0x%016" PRIx64 "\n"
		         "r_info = 0x%016" PRIx64 "\n"
		         "r_addend = %" PRId64 "\n",
		         r->r_offset, r->r_info, r->r_addend);
	}

	f.Close();
}

static Common::VirtualMemory::Mode GetMode(Elf64_Word flags) {
	switch (flags) {
		case PF_R: return Common::VirtualMemory::Mode::Read;
		case PF_W: return Common::VirtualMemory::Mode::Write;
		case PF_R | PF_W: return Common::VirtualMemory::Mode::ReadWrite;
		case PF_X: return Common::VirtualMemory::Mode::Execute;
		case PF_X | PF_R: return Common::VirtualMemory::Mode::ExecuteRead;
		case PF_X | PF_W: return Common::VirtualMemory::Mode::ExecuteWrite;
		case PF_X | PF_W | PF_R: return Common::VirtualMemory::Mode::ExecuteReadWrite;

		default: return Common::VirtualMemory::Mode::NoAccess;
	}
}

struct GuestStackFrame {
	GuestStackFrame* next;
	uintptr_t        return_address;
};

static bool IsReadableRange(uint64_t addr, uint64_t size);

static int WalkGuestStack(uint64_t rbp, uint64_t rsp, void** stack, int capacity) {
	constexpr uintptr_t STACK_SIZE = 1024u * 1024u;
	const uintptr_t     code_start = SYSTEM_RESERVED + CODE_BASE_OFFSET;
	const uintptr_t     stack_end  = rsp + STACK_SIZE;
	if (stack == nullptr || capacity <= 0 || rsp == 0 || rbp < rsp || stack_end < rsp ||
	    g_desired_base_addr <= code_start) {
		return 0;
	}

	auto* frame = reinterpret_cast<GuestStackFrame*>(rbp);

	int depth = 0;
	while (depth < capacity) {
		const auto frame_addr = reinterpret_cast<uintptr_t>(frame);
		if (frame_addr < rsp || frame_addr > stack_end - sizeof(GuestStackFrame) ||
		    !IsReadableRange(frame_addr, sizeof(GuestStackFrame)) ||
		    frame->return_address < code_start || frame->return_address >= g_desired_base_addr) {
			break;
		}
		stack[depth++] = reinterpret_cast<void*>(frame->return_address);
		if (reinterpret_cast<uintptr_t>(frame->next) <= frame_addr) {
			break;
		}
		frame = frame->next;
	}
	return depth;
}

// Probe diagnostic ranges without raising another fault.
static bool IsReadableRange(uint64_t addr, uint64_t size) {
	if (addr == 0 || size == 0) {
		return false;
	}

	const uint64_t end = addr + size;
	if (end < addr) {
		return false;
	}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	uint64_t current = addr;
	while (current < end) {
		MEMORY_BASIC_INFORMATION mbi {};
		if (VirtualQuery(reinterpret_cast<const void*>(current), &mbi, sizeof(mbi)) == 0 ||
		    mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
			return false;
		}
		const auto region_end = reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
		if (region_end <= current) {
			return false;
		}
		current = std::min(region_end, end);
	}
#elif defined(__APPLE__)
	// Walk the Mach regions covering the range and require read permission. The fatal
	// report dumps memory behind raw register values, and a fault inside the reporter
	// re-enters the signal handler and wedges the reporting thread.
	uint64_t current = addr;
	while (current < end) {
		mach_vm_address_t              region_addr = current;
		mach_vm_size_t                 region_size = 0;
		vm_region_basic_info_data_64_t info {};
		mach_msg_type_number_t         count       = VM_REGION_BASIC_INFO_COUNT_64;
		mach_port_t                    object_name = MACH_PORT_NULL;
		if (mach_vm_region(mach_task_self(), &region_addr, &region_size, VM_REGION_BASIC_INFO_64,
		                   reinterpret_cast<vm_region_info_t>(&info), &count,
		                   &object_name) != KERN_SUCCESS ||
		    region_addr > current || (info.protection & VM_PROT_READ) == 0) {
			return false;
		}
		current = region_addr + region_size;
	}
#elif KYTY_PLATFORM == KYTY_PLATFORM_LINUX
	const auto page_size = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
	if (page_size == 0) {
		return false;
	}

	for (uint64_t current = addr; current < end;) {
		uint8_t probe = 0;

		iovec local {&probe, sizeof(probe)};
		iovec remote {reinterpret_cast<void*>(current), sizeof(probe)};

		if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) !=
		    static_cast<ssize_t>(sizeof(probe))) {
			return false;
		}

		const uint64_t next = (current & ~(page_size - 1)) + page_size;
		if (next <= current) { // wrapped at the top of the address space
			break;
		}
		current = next;
	}
#else
	(void)end;
#endif
	return true;
}

// The entry a null read came from (see NullSlots): the words around it, whether the list goes on after it, and the
// emulator's writes to the list. Players' games stopped in the game's render module on such an entry.
static void ReportNullSlots(const std::pair<const char*, uint64_t>* regs, size_t reg_count) {
	uint64_t values[16] = {};
	reg_count           = std::min(reg_count, std::size(values));
	for (size_t i = 0; i < reg_count; i++) {
		values[i] = regs[i].second;
	}
	uint64_t   page = 0; // the last page found readable: one query per page, not per word
	const auto read = [&page](uint64_t address, uint64_t& value) {
		if ((address & ~uint64_t {0xfff}) != page) {
			if (!IsReadableRange(address & ~uint64_t {0xfff}, 0x1000)) {
				return false;
			}
			page = address & ~uint64_t {0xfff};
		}
		value = *reinterpret_cast<const uint64_t*>(address);
		return true;
	};
	Loader::NullSlot slots[4];
	const auto       found = Loader::FindNullSlots(values, reg_count, slots, std::size(slots), read);
	for (size_t i = 0; i < found; i++) {
		const auto& slot = slots[i];
		std::printf("NHL27NULLSLOT: %s+%s 0x%016" PRIx64 " entry=%" PRIu64 " empty_before=%" PRIu64 " empty_after=%" PRIu64
		            " filled_later=%" PRIu64 "/%" PRIu64,
		            regs[slot.base].first, regs[slot.index].first, slot.address, values[slot.index] / 8, slot.empty_before,
		            slot.empty_after, slot.filled_later, slot.looked_at);
		for (int64_t w = -16; w < 16; w++) {
			uint64_t   value = 0;
			const bool ok    = read(slot.address + static_cast<uint64_t>(w * 8), value);
			std::printf("%s%c%016" PRIx64, w % 4 == 0 ? "\n " : "", w == 0 ? '>' : ' ', ok ? value : ~uint64_t {0});
		}
		std::printf("\n");
		Libs::LibKernel::Memory::ReportHostWritesIn("entry", slot.address, slot.address + 8, 8);
		Libs::LibKernel::Memory::ReportHostWritesIn("list", values[slot.base], slot.address + (slot.empty_after + 1) * 8, 16);
	}
	std::printf("NHL27NULLSLOT: %zu found\n", found);
}

// KYTY_PERF_GPU_FAULT_STACKS=1 (diagnostic): the faults the GPU (execution) thread takes on GPU-tracked
// memory, grouped by host call stack. Every 5 s the groups that spent the most time in the fault handler
// print as NHL27GPUFAULT lines: count, time, the operation being executed, how many bytes of the faulting
// page and of the load are GPU-dirty, whether the FalseShareReads load emulation can decode the
// instruction (emul) and how its clean read ended (result), the instruction bytes, and the host stack as
// module+offset (kyty_emulator.exe is linked at a fixed base, so the map file resolves the offsets).
namespace GpuFaultStacks {

static bool Enabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_PERF_GPU_FAULT_STACKS");
		return value != nullptr && value[0] == '1';
	}();
	return enabled;
}

constexpr int MaxFrames = 14;

struct Sample {
	uint64_t frames[MaxFrames] {};
	int      depth      = 0;
	uint8_t  code[12] {};
	bool     emulable   = false;
	uint64_t load_addr  = 0;
	uint64_t load_size  = 0;
	uint64_t load_dirty = 0;
	uint64_t page_dirty = 0;
	uint64_t vaddr      = 0;
	uint64_t exec_op    = 0;
	bool     read       = false;
};

struct Group {
	Sample   first;
	uint64_t count       = 0;
	uint64_t ns          = 0;
	uint64_t max_ns      = 0;
	uint64_t results[6] {};
	uint64_t emulable    = 0;
	uint64_t dirty_loads = 0;
};

static thread_local bool     t_probe_called = false;
static thread_local uint64_t t_probe_addr   = 0;
static thread_local uint64_t t_probe_size   = 0;

// A LoadReader that only records the load; TryEmulateLoad changes nothing when its reader fails.
static bool ProbeReader(uint64_t address, void* /*out*/, uint64_t size) {
	t_probe_called = true;
	t_probe_addr   = address;
	t_probe_size   = size;
	return false;
}

static void Capture(Sample& sample, const Common::HostException::ExceptionInfo& info, bool read) {
	sample.read    = read;
	sample.vaddr   = info.access_violation_vaddr;
	sample.exec_op = Libs::Graphics::GuestGpu::CurrentExecOp();
	if (IsReadableRange(info.exception_address, sizeof(sample.code))) {
		std::memcpy(sample.code, reinterpret_cast<const void*>(info.exception_address), sizeof(sample.code));
	}
	t_probe_called = false;
	(void)Loader::X64InstructionEmulator::TryEmulateLoad(info.native_context, ProbeReader);
	sample.emulable = t_probe_called;
	if (sample.emulable) {
		sample.load_addr  = t_probe_addr;
		sample.load_size  = t_probe_size;
		sample.load_dirty = Libs::LibKernel::Memory::GpuDirtyByteCount(t_probe_addr, t_probe_size);
	}
	sample.page_dirty = Libs::LibKernel::Memory::GpuDirtyByteCount(sample.vaddr & ~uint64_t {0xfff}, 0x1000);
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	if (info.native_context == nullptr) {
		return;
	}
	CONTEXT ctx = *static_cast<const CONTEXT*>(info.native_context);
	while (sample.depth < MaxFrames && ctx.Rip != 0) {
		sample.frames[sample.depth++] = ctx.Rip;
		DWORD64 image_base = 0;
		auto*   entry      = RtlLookupFunctionEntry(ctx.Rip, &image_base, nullptr);
		if (entry == nullptr) {
			// Leaf function: the return address is at [rsp].
			if (!IsReadableRange(ctx.Rsp, sizeof(uint64_t))) {
				break;
			}
			ctx.Rip = *reinterpret_cast<const DWORD64*>(ctx.Rsp);
			ctx.Rsp += 8;
			continue;
		}
		void*   handler_data      = nullptr;
		DWORD64 establisher_frame = 0;
		RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, ctx.Rip, entry, &ctx, &handler_data, &establisher_frame,
		                 nullptr);
	}
#endif
}

static void FormatFrame(char* out, size_t out_size, uint64_t rip) {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	HMODULE module                = nullptr;
	char    module_name[MAX_PATH] = "?";
	if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                       reinterpret_cast<LPCSTR>(rip), &module) &&
	    module != nullptr) {
		GetModuleFileNameA(module, module_name, MAX_PATH);
		const char* short_name = std::strrchr(module_name, '\\');
		short_name             = short_name != nullptr ? short_name + 1 : module_name;
		std::snprintf(out, out_size, "%s+0x%" PRIx64, short_name, rip - reinterpret_cast<uint64_t>(module));
		return;
	}
#endif
	std::snprintf(out, out_size, "0x%" PRIx64, rip);
}

static void Record(const Sample& sample, int result, uint64_t ns) {
	static std::mutex                 mutex;
	static std::map<uint64_t, Group>  groups;
	static auto                       last_print = std::chrono::steady_clock::now();
	uint64_t                          key        = sample.read ? 0xcbf29ce484222325ull : 0x84222325cbf29ce4ull;
	for (int i = 0; i < sample.depth; ++i) {
		key = (key ^ sample.frames[i]) * 0x100000001b3ull;
	}
	std::scoped_lock lock {mutex};
	auto&            group = groups[key];
	if (group.count == 0) {
		group.first = sample;
	}
	group.count++;
	group.ns += ns;
	group.max_ns = std::max(group.max_ns, ns);
	group.results[std::clamp(result, 0, 5)]++;
	group.emulable += sample.emulable ? 1 : 0;
	group.dirty_loads += sample.load_dirty != 0 ? 1 : 0;
	const auto now = std::chrono::steady_clock::now();
	if (now - last_print < std::chrono::seconds(5)) {
		return;
	}
	last_print = now;
	std::vector<const Group*> top;
	top.reserve(groups.size());
	for (const auto& entry: groups) {
		top.push_back(&entry.second);
	}
	std::sort(top.begin(), top.end(), [](const Group* a, const Group* b) { return a->ns > b->ns; });
	for (size_t i = 0; i < top.size() && i < 10; ++i) {
		const auto& g = *top[i];
		const auto& s = g.first;
		std::string stack;
		for (int f = 0; f < s.depth; ++f) {
			char frame[80] {};
			FormatFrame(frame, sizeof(frame), s.frames[f]);
			if (!stack.empty()) {
				stack += ' ';
			}
			stack += frame;
		}
		char code[sizeof(s.code) * 3 + 1] {};
		for (size_t b = 0; b < sizeof(s.code); ++b) {
			std::snprintf(code + b * 2, 3, "%02x", s.code[b]);
		}
		std::printf("NHL27GPUFAULT: n=%" PRIu64 " ms=%.1f max=%.2fms access=%s op=0x%" PRIx64 " vaddr=0x%" PRIx64
		            " page_dirty=%" PRIu64 " emul=%" PRIu64 " load=0x%" PRIx64 "+%" PRIu64 " load_dirty=%" PRIu64
		            " dirty_loads=%" PRIu64 " result=none/served/dirty/cap/fail/na=%" PRIu64 "/%" PRIu64 "/%" PRIu64
		            "/%" PRIu64 "/%" PRIu64 "/%" PRIu64 " code=%s stack=%s\n",
		            g.count, static_cast<double>(g.ns) / 1e6, static_cast<double>(g.max_ns) / 1e6,
		            s.read ? "read" : "write", s.exec_op, s.vaddr, s.page_dirty, g.emulable, s.load_addr, s.load_size,
		            s.load_dirty, g.dirty_loads, g.results[0], g.results[1], g.results[2], g.results[3], g.results[4],
		            g.results[5], code, stack.c_str());
	}
	std::fflush(stdout);
	groups.clear();
}

} // namespace GpuFaultStacks

// Kept out of KytyExceptionHandler: that function runs for every memory fault of the game,
// and the compiler drops its speed profile when its shape changes.
[[gnu::noinline]] static void NoteFatalException(const Common::HostException::ExceptionInfo& info) noexcept {
	using CoreAccess = Common::HostException::AccessViolationType;
	Common::CrashReport::NoteException(info.native_code, info.exception_address,
	                                   info.access_violation_type == CoreAccess::Read    ? 0
	                                   : info.access_violation_type == CoreAccess::Write ? 1
	                                                                                     : 8,
	                                   info.access_violation_vaddr, info.native_context, true);
}

static bool KytyExceptionHandler(const Common::HostException::ExceptionInfo& exception_info) {
	const auto* info = &exception_info;

	if (info->type == Common::HostException::ExceptionType::IllegalInstruction &&
	    Loader::X64InstructionEmulator::TryEmulate(info->native_context)) {
		Common::DebugCounters::Add(Common::DebugCounters::Counter::EmulatedInstructions);
		return true;
	}

	if (info->type == Common::HostException::ExceptionType::AccessViolation) {
		using CoreAccess = Common::HostException::AccessViolationType;
		using GpuAccess  = Libs::Graphics::PageFaultAccess;
		GpuAccess access;
		switch (info->access_violation_type) {
			case CoreAccess::Read: access = GpuAccess::Read; break;
			case CoreAccess::Write: access = GpuAccess::Write; break;
			case CoreAccess::Execute: access = GpuAccess::Execute; break;
			case CoreAccess::Unknown: return false;
		}
		// KYTY_PERF_FAULT_RIPS=1 (diagnostic): report which host/guest instructions take GPU
		// tracking faults, so false-sharing reads (no GPU-dirty byte touched) can be found.
		// KYTY_PERF_FAULT_RIPS=gpu limits the report to faults taken by the GPU thread itself.
		static const char* fault_rips_setting = std::getenv("KYTY_PERF_FAULT_RIPS");
		static const bool  fault_rips         = fault_rips_setting != nullptr;
		static const bool  fault_rips_gpu =
		    fault_rips && std::strcmp(fault_rips_setting, "gpu") == 0;
		if (fault_rips && (!fault_rips_gpu || Libs::Graphics::GuestGpu::IsGpuThread())) {
			static std::mutex                         mutex;
			static std::map<uint64_t, uint64_t>      counts;
#if defined(_WIN32)
			static const uint64_t host_base = reinterpret_cast<uint64_t>(GetModuleHandleA(nullptr));
#else
			static const uint64_t host_base = 0;
#endif
			uint64_t                                  count = 0;
			{
				std::scoped_lock lock {mutex};
				count = ++counts[info->exception_address];
			}
			if (count == 1 || count == 10 || count == 100 || count % 1000 == 0) {
				const auto rip = info->exception_address;
				const bool host = rip >= host_base && rip < host_base + 0x10000000u;
				char       text[96];
				if (!Loader::X64InstructionEmulator::DescribeInstruction(info->native_context, text,
				                                                         sizeof(text))) {
					std::snprintf(text, sizeof(text), "?");
				}
				std::printf("NHL27FAULTRIP: %s rip=0x%016llx host+0x%llx vaddr=0x%016llx access=%d "
				            "count=%llu insn=%s\n",
				            host ? "host" : "other", static_cast<unsigned long long>(rip),
				            static_cast<unsigned long long>(host ? rip - host_base : 0),
				            static_cast<unsigned long long>(info->access_violation_vaddr),
				            static_cast<int>(access), static_cast<unsigned long long>(count), text);
			}
		}
		// KYTY_DBG_SHARED_WRITES=1 (diagnostic): the instruction behind each guest write fault,
		// first time per instruction address, then at counts 10, 100, 1000, ... (NHL27SHW).
		static const bool shared_writes = [] {
			const char* value = std::getenv("KYTY_DBG_SHARED_WRITES");
			return value != nullptr && value[0] == '1';
		}();
		if (shared_writes && access == GpuAccess::Write && !Libs::Graphics::GuestGpu::IsGpuThread()) {
			static std::mutex                    mutex;
			static std::map<uint64_t, uint64_t> counts;
			uint64_t                             count = 0;
			{
				std::scoped_lock lock {mutex};
				count = ++counts[info->exception_address];
			}
			if (count == 1 || count == 10 || count == 100 || count % 1000 == 0) {
				char text[96];
				if (!Loader::X64InstructionEmulator::DescribeInstruction(info->native_context, text,
				                                                         sizeof(text))) {
					std::snprintf(text, sizeof(text), "?");
				}
				std::printf("NHL27SHW: rip=0x%016llx vaddr=0x%016llx insn=%s count=%llu\n",
				            static_cast<unsigned long long>(info->exception_address),
				            static_cast<unsigned long long>(info->access_violation_vaddr), text,
				            static_cast<unsigned long long>(count));
			}
		}
		// KYTY_PERF_GPU_FAULT_STACKS: describe the GPU thread's fault before anything resolves it.
		const bool                            gpu_stacks = GpuFaultStacks::Enabled() && Libs::Graphics::GuestGpu::IsGpuThread();
		GpuFaultStacks::Sample                gpu_sample;
		std::chrono::steady_clock::time_point gpu_start {};
		if (gpu_stacks) {
			GpuFaultStacks::Capture(gpu_sample, *info, access == GpuAccess::Read);
			(void)Libs::LibKernel::Memory::TakeCleanReadResult();
			gpu_start = std::chrono::steady_clock::now();
		}
		const auto gpu_elapsed = [&gpu_start] {
			return static_cast<uint64_t>(
			    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - gpu_start).count());
		};
		// Experiment FalseShareReads: the GPU thread's own read of bytes the GPU never wrote, on a
		// page protected for other GPU-written bytes, is served from the backing instead of
		// downloading the page, which would wait for all queued GPU work.
		if (access == GpuAccess::Read && Libs::Graphics::GuestGpu::IsGpuThread() &&
		    Common::Experiments::FalseShareReads() &&
		    Loader::X64InstructionEmulator::TryEmulateLoad(info->native_context,
		                                                   Libs::LibKernel::Memory::TryReadCleanBacking)) {
			Libs::Graphics::BufferCache::PerfCount(Libs::Graphics::BufferCache::PerfEvent::FalseShareRead);
			Libs::LibKernel::Memory::NoteReadFaultPage(info->access_violation_vaddr);
			if (gpu_stacks) {
				GpuFaultStacks::Record(gpu_sample, Libs::LibKernel::Memory::TakeCleanReadResult(), gpu_elapsed());
			}
			return true;
		}
		const int gpu_result = gpu_stacks ? Libs::LibKernel::Memory::TakeCleanReadResult() : 0;
		// Experiment FalseShareAnyThread: the same for the command processor and guest threads, which
		// otherwise wait for all queued GPU work to read bytes the GPU never wrote.
		if (access == GpuAccess::Read && !Libs::Graphics::GuestGpu::IsGpuThread() &&
		    Common::Experiments::Enabled(Common::Experiments::FalseShareAnyThread) &&
		    Loader::X64InstructionEmulator::TryEmulateLoad(info->native_context,
		                                                   Libs::LibKernel::Memory::TryReadCleanBackingAnyThread)) {
			Libs::Graphics::BufferCache::PerfCount(Libs::Graphics::BufferCache::PerfEvent::FalseShareRead);
			return true;
		}
		Libs::Graphics::BufferCache::NoteFaultRip(info->exception_address);
		const bool handled = Libs::LibKernel::Memory::HandleGpuFault(access, info->access_violation_vaddr);
		// Later invalidations on this thread outside a fault must not be billed to this instruction.
		Libs::Graphics::BufferCache::NoteFaultRip(0);
		if (gpu_stacks) {
			GpuFaultStacks::Record(gpu_sample, gpu_result, gpu_elapsed());
		}
		if (handled) {
			Common::DebugCounters::Add(Common::DebugCounters::Counter::GpuFaults);
			return true;
		}
	}
	NoteFatalException(*info);
	// Report whatever guest context can be read safely before terminating: which guest thread
	// faulted, the register file, the faulting code bytes and the top of its stack.
	{
		char thread_name[64] = "(host thread)";
		if (auto self = Libs::LibKernel::PthreadSelfOrNull(); self != nullptr) {
			if (Libs::LibKernel::PthreadGetname(self, thread_name) != 0) {
				std::snprintf(thread_name, sizeof(thread_name), "(unnamed guest thread)");
			}
		}
		std::printf("--- Guest fault context ---\n");
		std::printf("thread: %s\n", thread_name);
		std::printf("rax=%016" PRIx64 " rbx=%016" PRIx64 " rcx=%016" PRIx64 " rdx=%016" PRIx64 "\n"
		            "rsi=%016" PRIx64 " rdi=%016" PRIx64 " rbp=%016" PRIx64 " rsp=%016" PRIx64 "\n"
		            "r8 =%016" PRIx64 " r9 =%016" PRIx64 " r10=%016" PRIx64 " r11=%016" PRIx64 "\n"
		            "r12=%016" PRIx64 " r13=%016" PRIx64 " r14=%016" PRIx64 " r15=%016" PRIx64 "\n",
		            info->rax, info->rbx, info->rcx, info->rdx, info->rsi, info->rdi, info->rbp,
		            info->rsp, info->r8, info->r9, info->r10, info->r11, info->r12, info->r13,
		            info->r14, info->r15);
		{
			// Which emulator (GPU / command processor) writes touched the memory this thread was
			// using: a guest pointer that holds garbage written by the host points at the emulator.
			const std::pair<const char*, uint64_t> regs[] = {
			    {"fault", info->access_violation_vaddr}, {"rax", info->rax}, {"rbx", info->rbx},
			    {"rcx", info->rcx}, {"rdx", info->rdx}, {"rsi", info->rsi}, {"rdi", info->rdi},
			    {"rbp", info->rbp}, {"r8", info->r8}, {"r9", info->r9}, {"r10", info->r10},
			    {"r11", info->r11}, {"r12", info->r12}, {"r13", info->r13}, {"r14", info->r14},
			    {"r15", info->r15}};
			std::printf("--- Host writes near guest pointers ---\n");
			for (const auto& [name, value]: regs) {
				if (value < 0x1000000000ull || value >= 0x4000000000ull) continue;
				if (IsReadableRange(value & ~uint64_t {7}, 64)) {
					const auto* words = reinterpret_cast<const uint64_t*>(value & ~uint64_t {7});
					std::printf("  %s 0x%016" PRIx64 " =", name, value);
					for (int i = 0; i < 8; i++) {
						std::printf(" %016" PRIx64, words[i]);
					}
					std::printf("\n");
				}
				Libs::LibKernel::Memory::ReportHostWrites(name, value, 0x400);
			}
			if (info->access_violation_vaddr < 0x1000) {
				ReportNullSlots(regs, std::size(regs));
			}
		}
		if (IsReadableRange(info->exception_address - 48, 96)) {
			const auto* code = reinterpret_cast<const uint8_t*>(info->exception_address - 48);
			std::printf("code (pc-48 .. pc+48, fault at byte 48):");
			for (int i = 0; i < 96; i++) {
				std::printf("%s%02x", (i % 16 == 0) ? "\n " : " ", code[i]);
			}
			std::printf("\n");
		}
		{
			// NHL27CODE: larger guest code windows for offline disassembly: the code before the fault,
			// the functions called directly just before it, and the code before each guest return
			// address on the stack.
			const auto dump = [](const char* what, uint64_t addr, uint64_t len) {
				if (!IsReadableRange(addr, len)) {
					return;
				}
				const auto* code = reinterpret_cast<const uint8_t*>(addr);
				std::printf("NHL27CODE %s addr=0x%016" PRIx64 " len=0x%" PRIx64, what, addr, len);
				for (uint64_t i = 0; i < len; i++) {
					std::printf("%s%02x", (i % 32 == 0) ? "\n " : "", code[i]);
				}
				std::printf("\n");
			};
			const uint64_t pc = info->exception_address;
			dump("fault", pc - 0x400, 0x500);
			uint64_t targets[16] = {};
			size_t   target_count = 0;
			if (IsReadableRange(pc - 0x100, 0x100)) {
				const auto* code = reinterpret_cast<const uint8_t*>(pc - 0x100);
				for (uint64_t i = 0; i + 5 <= 0x100 && target_count < 16; i++) {
					if (code[i] != 0xe8) {
						continue;
					}
					int32_t rel = 0;
					std::memcpy(&rel, code + i + 1, sizeof(rel));
					const uint64_t target = pc - 0x100 + i + 5 + static_cast<uint64_t>(static_cast<int64_t>(rel));
					if (rel > -0x20000000 && rel < 0x20000000 &&
					    std::find(targets, targets + target_count, target) == targets + target_count) {
						targets[target_count++] = target;
					}
				}
			}
			for (size_t i = 0; i < target_count; i++) {
				dump("callee", targets[i], 0x300);
			}
			if (IsReadableRange(info->rsp, 64 * sizeof(uint64_t))) {
				const auto* stack  = reinterpret_cast<const uint64_t*>(info->rsp);
				int         callers = 0;
				for (int i = 0; i < 64 && callers < 8; i++) {
					if (stack[i] >= 0x800000000ull && stack[i] < 0x1000000000ull) {
						dump("caller", stack[i] - 0x200, 0x220);
						callers++;
					}
				}
			}
		}
		if (IsReadableRange(info->rsp, 32 * sizeof(uint64_t))) {
			const auto* stack = reinterpret_cast<const uint64_t*>(info->rsp);
			std::printf("stack:");
			for (int i = 0; i < 32; i++) {
				std::printf("%s %016" PRIx64, (i % 4 == 0) ? "\n " : "", stack[i]);
			}
			std::printf("\n");
		}
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		// Unwind the faulting host stack and print module+offset per frame.
		if (info->native_context != nullptr) {
			CONTEXT ctx = *static_cast<const CONTEXT*>(info->native_context);
			std::printf("host backtrace:\n");
			for (int frame = 0; frame < 48 && ctx.Rip != 0; frame++) {
				HMODULE module = nullptr;
				char    module_name[MAX_PATH] = "?";
				if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
				                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				                       reinterpret_cast<LPCSTR>(ctx.Rip), &module) &&
				    module != nullptr) {
					GetModuleFileNameA(module, module_name, MAX_PATH);
				}
				const char* short_name = std::strrchr(module_name, '\\');
				short_name             = short_name != nullptr ? short_name + 1 : module_name;
				std::printf("  #%02d %016" PRIx64 " %s+0x%" PRIx64 "\n", frame, ctx.Rip, short_name,
				            module != nullptr ? ctx.Rip - reinterpret_cast<uint64_t>(module) : 0);
				DWORD64 image_base = 0;
				auto*   entry      = RtlLookupFunctionEntry(ctx.Rip, &image_base, nullptr);
				if (entry == nullptr) {
					// Leaf function: return address is at [rsp].
					if (!IsReadableRange(ctx.Rsp, sizeof(uint64_t))) {
						break;
					}
					ctx.Rip = *reinterpret_cast<const DWORD64*>(ctx.Rsp);
					ctx.Rsp += 8;
					continue;
				}
				void*   handler_data     = nullptr;
				DWORD64 establisher_frame = 0;
				RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, ctx.Rip, entry, &ctx, &handler_data,
				                 &establisher_frame, nullptr);
			}
		}
#endif
		std::fflush(stdout);
	}
	EXIT("Unhandled host exception: type=%u code=%u pc=0x%016" PRIx64
	     " access=%u address=0x%016" PRIx64 "\n",
	     static_cast<unsigned>(info->type), info->native_code, info->exception_address,
	     static_cast<unsigned>(info->access_violation_type), info->access_violation_vaddr);
}

static void EncodeId64(uint16_t in_id, std::string* out_id) {
	static const char* str = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
	if (in_id < 0x40u) {
		*out_id += str[in_id];
	} else {
		if (in_id < 0x1000u) {
			*out_id += str[static_cast<uint16_t>(in_id >> 6u) & 0x3fu];
			*out_id += str[in_id & 0x3fu];
		} else {
			*out_id += str[static_cast<uint16_t>(in_id >> 12u) & 0x3fu];
			*out_id += str[static_cast<uint16_t>(in_id >> 6u) & 0x3fu];
			*out_id += str[in_id & 0x3fu];
		}
	}
}

template <class T>
static void GetDynDataOs(Elf64* elf, T* out, Elf64_Sxword tag) {
	if (const auto* dyn = elf->GetDynValue(tag); dyn != nullptr) {
		*out = elf->GetDynamicData<T>(dyn->d_un.d_ptr);
	}
}

template <class T>
static void GetDynData(Elf64* elf, uint64_t base_vaddr, T* out, Elf64_Sxword tag) {
	if (const auto* dyn = elf->GetDynValue(tag); dyn != nullptr) {
		*out = reinterpret_cast<T>(base_vaddr + dyn->d_un.d_ptr);
	}
}

template <class T>
static void GetDynValue(Elf64* elf, T* out, Elf64_Sxword tag) {
	if (const auto* dyn = elf->GetDynValue(tag); dyn != nullptr) {
		*out = dyn->d_un.d_val;
	}
}

template <class T>
static void GetDynValues(Elf64* elf, T* out, Elf64_Sxword tag) {
	for (const auto* dyn: elf->GetDynList(tag)) {
		out->push_back(dyn->d_un.d_val);
	}
}

template <class T>
static void GetDynPtr(Elf64* elf, T* out, Elf64_Sxword tag) {
	if (const auto* dyn = elf->GetDynValue(tag); dyn != nullptr) {
		*out = dyn->d_un.d_ptr;
	}
}

static void KYTY_SYSV_ABI ProgramExitHandler() {
	Common::Singleton<RuntimeLinker>::Instance()->StopAllModules();

	LOGF("exit!!!\n");
}

template <class T>
static void GetDynModules(Elf64* elf, T* out, const char* names, Elf64_Sxword tag) {
	std::vector<uint64_t> needed_modules;
	GetDynValues(elf, &needed_modules, tag);
	for (auto need: needed_modules) {
		ModuleId id {};
		// id.id            = static_cast<int>((need >> 48u) & 0xffffu);
		EncodeId64(static_cast<uint16_t>((need >> 48u) & 0xffffu), &id.id);
		id.version_major = static_cast<int>((need >> 40u) & 0xffu);
		id.version_minor = static_cast<int>((need >> 32u) & 0xffu);
		id.name          = names + (need & 0xffffffff);
		out->push_back(id);
	}
}

template <class T>
static void GetDynLibs(Elf64* elf, T* out, const char* names, Elf64_Sxword tag) {
	std::vector<uint64_t> needed_modules;
	GetDynValues(elf, &needed_modules, tag);
	for (auto need: needed_modules) {
		LibraryId id {};
		// id.id      = static_cast<int>((need >> 48u) & 0xffffu);
		EncodeId64(static_cast<uint16_t>((need >> 48u) & 0xffffu), &id.id);
		id.version = static_cast<int>((need >> 32u) & 0xffffu);
		id.name    = names + (need & 0xffffffff);
		out->push_back(id);
	}
}

static RelocationInfo GetRelocationInfo(Elf64_Rela* r, Program* program) {
	KYTY_PROFILER_FUNCTION();

	RelocationInfo ret;
	// SymbolRecord   sr {};

	auto         type    = r->GetType();
	auto         symbol  = r->GetSymbol();
	Elf64_Sxword addend  = r->r_addend;
	auto*        symbols = program->dynamic_info->symbol_table;
	auto*        names   = program->dynamic_info->str_table;
	ret.base_vaddr       = program->base_vaddr;
	ret.vaddr            = ret.base_vaddr + r->r_offset;
	ret.bind_self        = false;

	switch (type) {
		case R_X86_64_GLOB_DAT:
		case R_X86_64_JUMP_SLOT: addend = 0; [[fallthrough]];
		case R_X86_64_64: {
			auto         sym          = symbols[symbol];
			auto         bind         = sym.GetBind();
			auto         sym_type     = sym.GetType();
			uint64_t     symbol_vaddr = 0;
			SymbolRecord sr {};
			switch (sym_type) {
				case STT_NOTYPE: ret.type = SymbolType::NoType; break;
				case STT_FUNC: ret.type = SymbolType::Func; break;
				case STT_OBJECT: ret.type = SymbolType::Object; break;
				default: EXIT("unknown symbol type: %d\n", (int)sym_type);
			}
			switch (bind) {
				case STB_LOCAL:
					symbol_vaddr = ret.base_vaddr + sym.st_value;
					ret.bind     = BindType::Local;
					break;
				case STB_GLOBAL: ret.bind = BindType::Global; [[fallthrough]];
				case STB_WEAK: {
					ret.bind = (ret.bind == BindType::Unknown ? BindType::Weak : ret.bind);
					ret.name = names + sym.st_name;
					program->rt->Resolve(ret.name, ret.type, program, &sr, &ret.bind_self);
					symbol_vaddr = sr.vaddr;
				} break;
				default: EXIT("unknown bind: %d\n", (int)bind);
			}
			ret.resolved = (symbol_vaddr != 0);
			ret.value    = (ret.resolved ? symbol_vaddr + addend : 0);
			ret.name     = sr.name;
			ret.dbg_name = sr.dbg_name;
		} break;
		case R_X86_64_RELATIVE:
			ret.value    = ret.base_vaddr + addend;
			ret.resolved = true;
			break;
		case R_X86_64_DTPMOD64:
			ret.value    = reinterpret_cast<uint64_t>(program);
			ret.resolved = true;
			ret.type     = SymbolType::TlsModule;
			ret.bind     = BindType::Local;
			ret.dbg_name = Common::PathToString(program->file_name);
			break;
		default: EXIT("unknown type: %d\n", (int)type);
	}

	return ret;
}

static bool RelocateRecord(uint32_t index, Elf64_Rela* r, Program* program, bool jmprela_table) {
	KYTY_PROFILER_FUNCTION();

	const auto ri      = GetRelocationInfo(r, program);
	auto       value   = ri.value;
	bool       stubbed = false;
	if (!ri.resolved) {
		const bool weak = ri.bind == BindType::Weak || !program->fail_if_global_not_resolved;
		if (!weak) {
			LOGF("Stubbed: %s\n",
			     fmt::format("[{:016x}] <- {:016x}, {}, {}, {}, {}", ri.vaddr, ri.value, ri.name,
			                 magic_enum::enum_name(ri.type), magic_enum::enum_name(ri.bind),
			                 ri.dbg_name).c_str());
		}
		if (ri.type == SymbolType::Object) {
			value = g_invalid_memory;
		} else {
			value   = RegisterStubbedImport(index, program, ri);
			stubbed = true;
		}
	}

	const bool patched = PatchGuestMemory64(ri.vaddr, value);
	if (patched && stubbed) {
		LOGF("Relocate: unresolved %s import patched to stub [%u] [%016" PRIx64 "] <- %016" PRIx64
		     ", %s, %s, %s, %s\n",
		     jmprela_table ? "PLT" : "non-PLT", index, ri.vaddr, value, ri.name.c_str(),
		     magic_enum::enum_name(ri.type), magic_enum::enum_name(ri.bind),
		     Common::PathToString(program->file_name).c_str());
	}

	if (program->dbg_print_reloc && patched && !ri.bind_self &&
	    (ri.bind == BindType::Global || ri.bind == BindType::Weak ||
	     ri.type == SymbolType::TlsModule)) {
		LOGF("Relocate: %s\n",
		     fmt::format("[{:016x}] <- {:016x}, {}, {}, {}, {}", ri.vaddr, ri.value, ri.name,
		                 magic_enum::enum_name(ri.type), magic_enum::enum_name(ri.bind),
		                 ri.dbg_name).c_str());
	}
	return ri.resolved;
}

static void ForEachRelocation(Program* program, auto&& func) {
	const auto& info = *program->dynamic_info;
	for (uint32_t i = 0; i < info.rela_table_total_size / sizeof(Elf64_Rela); ++i) {
		func(info.rela_table + i, i, false);
	}
	for (uint32_t i = 0; i < info.jmprela_table_size / sizeof(Elf64_Rela); ++i) {
		func(info.jmprela_table + i, i, true);
	}
}

static KYTY_MS_ABI uint8_t* TlsMainGetAddr() {
	EXIT_IF(g_tls_main_program == nullptr);

	if (g_tls_cached_main_program == g_tls_main_program && g_tls_cached_main_tcb != nullptr) {
		return g_tls_cached_main_tcb;
	}

	g_tls_cached_main_program = g_tls_main_program;
	g_tls_cached_main_tcb =
	    RuntimeLinker::TlsGetAddr(g_tls_main_program) + g_tls_main_program->tls.tcb_offset;
	return g_tls_cached_main_tcb;
}

static void PatchProgram(Program* program, uint64_t address, uint64_t size) {
	EXIT_IF(program == nullptr);
	EXIT_IF(program->elf == nullptr);

	if (size >= 12) {
		// Replace guest stack-canary/errno stores through fs:[0x28] with nops.
		// Windows x64 cannot host guest FS directly, and an unpatched shared-library access faults
		// at address 0x28.
		const uint8_t fs_store_pattern[8] = {0x64, 0xc7, 0x04, 0x25, 0x28, 0x00, 0x00, 0x00};
		auto*         start_ptr           = reinterpret_cast<uint8_t*>(address);
		auto*         end_ptr             = start_ptr + size - 12;

		for (auto* ptr = start_ptr; ptr <= end_ptr; ptr++) {
			if (memcmp(ptr, fs_store_pattern, sizeof(fs_store_pattern)) == 0) {
				LOGF("Patch fs:[0x28] store at addr: [%016" PRIx64 "]\n",
				     reinterpret_cast<uint64_t>(ptr));
				if (ptr + 16 < start_ptr + size && ptr[12] == 0xcd && ptr[13] == 0x45 &&
				    ptr[14] == 0x90 && ptr[15] == 0x0f && ptr[16] == 0x0b) {
					ptr[0] = 0x5d; // pop rbp
					ptr[1] = 0xc3; // ret
					std::memset(ptr + 2, 0x90, 15);
				} else {
					std::memset(ptr, 0x90, 12);
				}
			}
		}
	}

	if (!program->elf->IsShared() && program->tls.handler_vaddr != 0 &&
	    size >= Jit::Call9::GetSize()) {
		// Replace:
		//   66 66 66
		//   mov <reg>, qword ptr fs:[0x00]
		// with:
		//   call <handler>
		//   mov <reg>,rax
		//   nop ...
		const uint8_t tls_pattern[5]       = {0x64, 0x48, 0x8B, 0x00, 0x25};
		const uint8_t zero_displacement[4] = {};

		EXIT_IF(Jit::Call9::GetSize() != 9);

		auto* start_ptr = reinterpret_cast<uint8_t*>(address);
		auto* end_ptr   = start_ptr + size - Jit::Call9::GetSize();

		for (auto* ptr = start_ptr; ptr <= end_ptr; ptr++) {
			auto*  inst_ptr     = ptr;
			size_t prefix_count = 0;
			while (prefix_count < 3 && inst_ptr < start_ptr + size && *inst_ptr == 0x66) {
				inst_ptr++;
				prefix_count++;
			}

			if (inst_ptr + Jit::Call9::GetSize() > start_ptr + size) {
				break;
			}

			const uint8_t modrm = inst_ptr[3];
			if (memcmp(inst_ptr, tls_pattern, 3) == 0 && (modrm & 0xc7u) == 0x04u &&
			    inst_ptr[4] == tls_pattern[4] &&
			    memcmp(inst_ptr + 5, zero_displacement, sizeof(zero_displacement)) == 0) {
				LOGF("Patch tls at addr: [%016" PRIx64 "]\n", reinterpret_cast<uint64_t>(inst_ptr));

				const auto reg = (modrm >> 3u) & 7u;
				EXIT_NOT_IMPLEMENTED(reg == 4u);

				// A raw scan can encounter a 0x66 in the preceding instruction, so do not
				// overwrite it. Call9 starts with REX.W to neutralize genuine 0x66
				// prefixes on AMD processors (before it could turn E8 into callw 16bit).
				auto* code = new (inst_ptr) Jit::Call9;
				code->SetFunc(reg == 0
				                  ? program->tls.handler_vaddr
				                  : program->tls.handler_vaddr + Jit::TlsRegStub::GetOffset(reg));
				ptr += prefix_count + Jit::Call9::GetSize() - 1;
			}
		}
	}
}

uint64_t RuntimeLinker::GetEntry() {
	// EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	for (const auto* p: m_programs) {
		if (p->elf != nullptr && !p->elf->IsShared()) {
			return p->elf->GetEntry() + p->base_vaddr;
		}
	}
	return 0;
}

uint64_t RuntimeLinker::GetProcParam() {
	// EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	for (const auto* p: m_programs) {
		if (p->elf != nullptr && !p->elf->IsShared()) {
			return p->proc_param_vaddr;
		}
	}
	return 0;
}

void RuntimeLinker::DbgDump(const std::string& folder) {
	KYTY_PROFILER_FUNCTION();

	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	for (const auto* p: m_programs) {
		auto folder_str = Common::FixDirectorySlash(folder);
		folder_str += Common::FilenameWithoutDirectory(Common::PathToGenericString(p->file_name));

		EXIT_IF(p->elf == nullptr);

		p->elf->DbgDump(folder_str);

		if (p->dynamic_info != nullptr) {
			EXIT_NOT_IMPLEMENTED(p->dynamic_info->symbol_table_entry_size != 0 &&
			                     p->dynamic_info->symbol_table_entry_size != sizeof(Elf64_Sym));
			EXIT_NOT_IMPLEMENTED(p->dynamic_info->rela_table_entry_size != 0 &&
			                     p->dynamic_info->rela_table_entry_size != sizeof(Elf64_Rela));
			// EXIT_NOT_IMPLEMENTED(p->dynamic_info->jmprela_table == nullptr);
			// EXIT_NOT_IMPLEMENTED(p->dynamic_info->rela_table == nullptr);
			// EXIT_NOT_IMPLEMENTED(p->dynamic_info->symbol_table == nullptr);

			if (p->dynamic_info->symbol_table != nullptr) {
				DbgDumpSymbols(folder_str, p->dynamic_info->symbol_table,
				               p->dynamic_info->symbol_table_total_size,
				               p->dynamic_info->str_table);
			}
			if (p->dynamic_info->jmprela_table != nullptr) {
				DbgDumpRela(folder_str, p->dynamic_info->jmprela_table,
				            p->dynamic_info->jmprela_table_size, p->dynamic_info->str_table,
				            "jmprela_table.txt");
			}
			if (p->dynamic_info->rela_table != nullptr) {
				DbgDumpRela(folder_str, p->dynamic_info->rela_table,
				            p->dynamic_info->rela_table_total_size, p->dynamic_info->str_table,
				            "rela_table.txt");
			}
		}

		if (p->export_symbols != nullptr) {
			p->export_symbols->DbgDump(folder_str, "export_symbols.txt");
		}
		if (p->import_symbols != nullptr) {
			p->import_symbols->DbgDump(folder_str, "import_symbols.txt");
		}
	}
}

void RuntimeLinker::RelocateAll() {
	// EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	for (auto* p: m_programs) {
		Relocate(p);
	}
}

void RuntimeLinker::RelocateProgram(Program* program) {
	Common::LockGuard lock(m_mutex);

	EXIT_IF(program == nullptr);
	EXIT_IF(std::find(m_programs.begin(), m_programs.end(), program) == m_programs.end());

	RelocateAll();
	if (!GamePatch::ApplyPending(program)) {
		EXIT("Failed to apply pending game cheat\n");
	}
}

void RuntimeLinker::UnloadProgram(Program* program) {
	// EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	auto it = std::find(m_programs.begin(), m_programs.end(), program);
	EXIT_IF(it == m_programs.end());
	m_programs.erase(it);

	for (auto* importer: m_programs) {
		const auto& info = *importer->dynamic_info;
		const auto rela_count =
		    static_cast<uint32_t>(info.rela_table_total_size / sizeof(Elf64_Rela));
		ForEachRelocation(importer, [&](Elf64_Rela* r, uint32_t index, bool jmprela) {
			const auto bit_index = (jmprela ? rela_count : 0) + index;
			auto&      bits      = importer->rela_bits[bit_index >> 3u];
			const auto mask      = 1u << (bit_index & 7u);
			const auto type      = r->GetType();
			if ((bits & mask) == 0 || (type != R_X86_64_64 && type != R_X86_64_GLOB_DAT &&
			                           type != R_X86_64_JUMP_SLOT)) {
				return;
			}
			const auto& symbol = info.symbol_table[r->GetSymbol()];
			if (symbol.GetBind() != STB_GLOBAL && symbol.GetBind() != STB_WEAK) {
				return;
			}
			const auto value =
			    *reinterpret_cast<const uint64_t*>(importer->base_vaddr + r->r_offset);
			const auto address = value - (type == R_X86_64_64 ? r->r_addend : 0);
			if (address < program->base_vaddr ||
			    address >= program->base_vaddr + program->mapped_size) {
				return;
			}
			SymbolType symbol_type;
			switch (symbol.GetType()) {
				case STT_NOTYPE: symbol_type = SymbolType::NoType; break;
				case STT_FUNC: symbol_type = SymbolType::Func; break;
				case STT_OBJECT: symbol_type = SymbolType::Object; break;
				default: return;
			}
			const std::string name = info.str_table + symbol.st_name;
			if (program->export_symbols->FindByNid(name.substr(0, name.find('#')), symbol_type,
			                                       address) != nullptr) {
				bits &= ~mask;
				if (RelocateRecord(index, r, importer, jmprela)) {
					bits |= mask;
				}
			}
		});
	}
	DeleteProgram(program);
}

RuntimeLinker::RuntimeLinker(): m_symbols(std::make_unique<SymbolDatabase>()) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
}

RuntimeLinker::~RuntimeLinker() {
	Clear();
}

Program* RuntimeLinker::LoadProgram(const std::filesystem::path& elf_name) {
	KYTY_PROFILER_FUNCTION();

	Common::LockGuard lock(m_mutex);

	static int32_t id_seq = 0;

	LOGF("Loading: %s\n", Common::PathToString(elf_name).c_str());

	auto  program_owner = std::make_unique<Program>();
	auto* program       = program_owner.get();

	program->rt        = this;
	program->file_name = elf_name;
	program->unique_id = ++id_seq;

	program->elf = std::make_unique<Elf64>();
	program->elf->Open(elf_name);
	Common::StartMark("game load: file opened");

	if (program->elf->IsValid()) {
		LoadProgramToMemory(program);
		Common::StartMark("game load: in memory");
		ParseProgramDynamicInfo(program);
		Common::StartMark("game load: dynamic info");
		CreateSymbolDatabase(program);
		Common::StartMark("game load: symbols");
	} else {
		EXIT("elf is not valid: %s\n", Common::PathToString(elf_name).c_str());
	}

	m_programs.push_back(program_owner.release());

	if (!program->elf->IsShared()) {
		program->fail_if_global_not_resolved = false;
		Libs::LibKernel::SetProgName(elf_name.filename().string());
	}

	if (Common::ToLower(Common::DirectoryWithoutFilename(Common::PathToGenericString(elf_name)))
	        .ends_with("_module/")) {
		program->fail_if_global_not_resolved = false;
	}

	return program;
}

void RuntimeLinker::SaveMainProgram(const std::filesystem::path& elf_name) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	for (const auto* p: m_programs) {
		EXIT_IF(p->elf == nullptr);

		if (!p->elf->IsShared()) {
			p->elf->Save(elf_name);
			break;
		}
	}
}

void RuntimeLinker::SaveProgram(Program* program, const std::filesystem::path& elf_name) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	if (auto it = std::find(m_programs.begin(), m_programs.end(), program);
	    it != m_programs.end()) {
		EXIT_IF((*it)->elf == nullptr);

		(*it)->elf->Save(elf_name);
	} else {
		EXIT("program not found");
	}
}

void RuntimeLinker::Execute(const std::vector<std::filesystem::path>& game_patches) {
	KYTY_PROFILER_THREAD("Thread_Main");

	Libs::LibKernel::PthreadInitSelfForMainThread();
	auto* main_stack_top = Libs::LibKernel::PthreadCreateMainGuestStack();

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	// Guest code has no Windows stack probes and may jump over the guard page. Module
	// initializers execute on the host stack too, so grow it before calling any guest code.
	SysGrowStack(static_cast<size_t>(768) * 1024);
#endif

	// The runtime automatically loads libc; other PRXs are requested by the application.
	const auto libc_path = Libs::LibKernel::FileSystem::GetRealFilename("/app0/sce_module/libc.prx");
	auto* libc = Common::File::IsFileExisting(libc_path) ? LoadProgram(libc_path) : nullptr;
	if (libc == nullptr) {
		Common::FailedFiles::Record("module", "/app0/sce_module/libc.prx", Libs::LibKernel::KERNEL_ERROR_ENOENT);
	}
	RelocateAll();

	if (!game_patches.empty()) {
		if (!GamePatch::Apply(game_patches, m_programs.empty() ? nullptr : m_programs.front(),
		                      m_programs)) {
			EXIT("Failed to apply game cheat\n");
		}
	}
	NhlPatchChelIntroAnimations(m_programs.empty() ? 0 : m_programs.front()->base_vaddr);
	StartNhlResolutionScale(m_programs.empty() ? 0 : m_programs.front()->base_vaddr);
	NhlPatchOutputSize(m_programs.empty() ? 0 : m_programs.front()->base_vaddr);
	NhlPatchPoolLookup(m_programs.empty() ? 0 : m_programs.front()->base_vaddr);
	NhlPatchJobSpin(m_programs.empty() ? 0 : m_programs.front()->base_vaddr);
	NhlPatchBoardTeamNames(m_programs.empty() ? 0 : m_programs.front()->base_vaddr);
	NhlPatchCardSeasonStats(m_programs.empty() ? 0 : m_programs.front()->base_vaddr);
	NhlPatchCoachStats(m_programs.empty() ? 0 : m_programs.front()->base_vaddr);
	NhlPatchGoalieAverages(m_programs.empty() ? 0 : m_programs.front()->base_vaddr);
	NhlPatchFranchisePlayerEditor(m_programs.empty() ? 0 : m_programs.front()->base_vaddr);
	StartNhlSettings(m_programs.empty() ? 0 : m_programs.front()->base_vaddr);
	Libs::CrossCreaseLive::Start(m_programs.empty() ? 0 : m_programs.front()->base_vaddr);
	Libs::CrossCreaseSocial::Start(m_programs.empty() ? 0 : m_programs.front()->base_vaddr);
	Libs::Graphics::Fsr2Capture::SetEbootBase(m_programs.empty() ? 0 : m_programs.front()->base_vaddr);
	if (libc != nullptr && libc->dynamic_info->init_vaddr != 0) {
		StartModule(libc, 0, nullptr, nullptr);
	}

	LOGF_COLOR(Log::Color::BrightYellow, "---\n--- Execute: %s\n---\n", "Main");

	if (auto entry = GetEntry(); entry != 0) {
		const auto& arguments = Config::GetGuestArguments();
		const auto params_size = offsetof(EntryParams, argv) +
		                         (arguments.size() + 2) * sizeof(const char*);
		auto* params = reinterpret_cast<EntryParams*>(
		    (reinterpret_cast<uintptr_t>(main_stack_top) - params_size - 0x100u) &
		    ~static_cast<uintptr_t>(0x0f));
		std::memset(params, 0, params_size);
		for (const auto& argument: arguments) {
			params->argv[params->argc++] = argument.c_str();
		}

		LOGF("stack_addr = %" PRIx64 "\n", reinterpret_cast<uint64_t>(params));

		RunEntry(entry, params, ProgramExitHandler,
		         reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(params) - 0x1000u));
	}
}

void RuntimeLinker::Clear() {
	// EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);
	GamePatch::Clear();

	for (auto* p: m_programs) {
		DeleteProgram(p);
	}
	m_programs.clear();
	for (const auto page: g_unresolved_stub_thunk_pages) {
		EXIT_IF(!Libs::LibKernel::Memory::FreeGuestMemory(page, UNRESOLVED_STUB_PAGE_SIZE));
	}
	g_unresolved_stub_thunk_pages.clear();
	g_unresolved_stub_thunk_offset = 0;
	g_stubbed_imports.clear();
	g_unresolved_stub_call_log_count.store(0);
	if (g_invalid_memory != 0) {
		EXIT_IF(!Libs::LibKernel::Memory::FreeGuestMemory(g_invalid_memory, 4096));
		g_invalid_memory = 0;
	}
	g_tls_main_program        = nullptr;
	g_tls_cached_main_program = nullptr;
	g_tls_cached_main_tcb     = nullptr;
	g_desired_base_addr       = SYSTEM_RESERVED + CODE_BASE_OFFSET;
	m_symbols.reset();
}

void RuntimeLinker::Resolve(const std::string& name, SymbolType type, Program* program,
                            SymbolRecord* out_info, bool* bind_self) {
	KYTY_PROFILER_FUNCTION();

	Common::LockGuard lock(m_mutex);

	EXIT_IF(out_info == nullptr);

	auto ids = Common::Split(name, '#');

	if (bind_self != nullptr) {
		*bind_self = false;
	}

	if (ids.size() == 3) {
		const LibraryId* l = FindLibrary(*program, ids.at(1));
		const ModuleId*  m = FindModule(*program, ids.at(2));

		auto resolve_by_nid = [this, type](const std::string& nid, SymbolRecord* out) -> bool {
			EXIT_IF(out == nullptr);

			if (m_symbols != nullptr) {
				if (const auto* rec = m_symbols->FindByNid(nid, type); rec != nullptr) {
					*out = *rec;
					return true;
				}
			}

			for (auto* p: m_programs) {
				if (p != nullptr && p->export_symbols != nullptr) {
					if (const auto* rec = p->export_symbols->FindByNid(nid, type); rec != nullptr) {
						*out = *rec;
						return true;
					}
				}
			}

			return false;
		};

		if (l != nullptr && m != nullptr) {
			SymbolResolve sr {};
			sr.name                 = ids.at(0);
			sr.library              = l->name;
			sr.library_version      = l->version;
			sr.module               = m->name;
			sr.module_version_major = m->version_major;
			sr.module_version_minor = m->version_minor;
			sr.type                 = type;

			const SymbolRecord* rec = nullptr;

			if (m_symbols != nullptr) {
				rec = m_symbols->Find(sr);
			}

			if (rec == nullptr) {
				for (auto* p: m_programs) {
					const auto& libs = p->dynamic_info->export_libs;
					const auto& modules = p->dynamic_info->export_modules;
					if (p->export_symbols == nullptr ||
					    std::find(libs.begin(), libs.end(), *l) == libs.end() ||
					    std::find(modules.begin(), modules.end(), *m) == modules.end()) {
						continue;
					}
					rec = p->export_symbols->Find(sr);
					if (rec != nullptr) {
						if (bind_self != nullptr) {
							*bind_self = (p == program);
						}
						break;
					}
				}
			}

			if (rec == nullptr) {
				if (resolve_by_nid(sr.name, out_info)) {
					LOGF("PS5 NID fallback: %s -> %s\n", sr.name.c_str(), out_info->name.c_str());
					return;
				}
			}

			if (rec != nullptr) {
				*out_info = *rec;
			} else {
				out_info->vaddr    = 0;
				out_info->name     = SymbolDatabase::GenerateName(sr);
				out_info->dbg_name = "";
			}
		} else {
			if (resolve_by_nid(ids.at(0), out_info)) {
				LOGF("PS5 NID fallback: %s -> %s (missing lib/module metadata)\n",
				     ids.at(0).c_str(), out_info->name.c_str());
				return;
			}

			EXIT("l == nullptr || m == nullptr");
		}
	} else {
		out_info->vaddr    = 0;
		out_info->name     = name;
		out_info->dbg_name = "";
	}
}

uint64_t RuntimeLinker::ReadFromElf(Program* program, uint64_t vaddr) {
	EXIT_IF(program == nullptr);
	EXIT_IF(program->base_vaddr == 0 || program->base_size == 0);
	EXIT_IF(program->elf == nullptr);

	uint64_t ret = 0;

	const auto* ehdr = program->elf->GetEhdr();
	const auto* phdr = program->elf->GetPhdr();

	EXIT_IF(phdr == nullptr || ehdr == nullptr);

	for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
		if (phdr[i].p_memsz != 0 && (phdr[i].p_type == PT_LOAD || phdr[i].p_type == PT_OS_RELRO)) {
			uint64_t segment_addr      = phdr[i].p_vaddr + program->base_vaddr;
			uint64_t segment_file_size = phdr[i].p_filesz;

			if (vaddr >= segment_addr && vaddr < segment_addr + segment_file_size) {
				program->elf->LoadSegment(reinterpret_cast<uint64_t>(&ret),
				                          phdr[i].p_offset + vaddr - segment_addr, sizeof(ret));
				break;
			}
		}
	}

	return ret;
}

Program* RuntimeLinker::FindProgramById(int32_t id) {
	Common::LockGuard lock(m_mutex);

	// Id 0 is reserved for main program
	if (id == 0 && !m_programs.empty()) {
		return m_programs.front();
	}

	for (auto* p: m_programs) {
		if (p->unique_id == id) {
			return p;
		}
	}

	return nullptr;
}

	Program* RuntimeLinker::FindProgramByFileName(const std::filesystem::path& elf_name) {
	Common::LockGuard lock(m_mutex);

	auto fixed_name = Common::FixFilenameSlash(Common::PathToGenericString(elf_name));
	for (auto* p: m_programs) {
		if (Common::EqualNoCase(Common::FixFilenameSlash(Common::PathToGenericString(p->file_name)),
		                        fixed_name)) {
			return p;
		}
	}

	return nullptr;
}

Program* RuntimeLinker::FindProgramByAddr(uint64_t vaddr) {
	Common::LockGuard lock(m_mutex);

	for (auto* p: m_programs) {
		const auto* ehdr = p->elf->GetEhdr();
		const auto* phdr = p->elf->GetPhdr();

		EXIT_IF(phdr == nullptr || ehdr == nullptr);

		for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
			if (phdr[i].p_memsz != 0 &&
			    (phdr[i].p_type == PT_LOAD || phdr[i].p_type == PT_OS_RELRO)) {
				uint64_t segment_addr = phdr[i].p_vaddr + p->base_vaddr;
				uint64_t segment_size = GetAlignedSize(phdr + i);

				if (vaddr >= segment_addr && vaddr < segment_addr + segment_size) {
					return p;
				}
			}
		}
	}

	return nullptr;
}

void RuntimeLinker::StackTrace(uint64_t frame_ptr, uint64_t stack_ptr) {
	void* stack[20];
	int   depth = WalkGuestStack(frame_ptr, stack_ptr, stack, static_cast<int>(std::size(stack)));

	LOGF("Stack trace [thread = %d]:\n", Common::Thread::GetThreadIdUnique());

	for (int i = 0; i < depth; i++) {
		auto  vaddr = reinterpret_cast<uint64_t>(stack[i]);
		auto* p     = FindProgramByAddr(vaddr);
		LOGF("[%d] %016" PRIx64 ", off=%016" PRIx64 ", %s\n", i, vaddr,
		     (p == nullptr ? 0 : vaddr - p->base_vaddr),
		     (p == nullptr
		          ? "???"
		          : Common::FilenameWithoutDirectory(Common::PathToGenericString(p->file_name))
		                .c_str()));
	}
}

void RuntimeLinker::StopAllModules() {
	Common::LockGuard lock(m_mutex);

	for (auto* p: m_programs) {
		if (p->elf->IsShared() && p->dynamic_info->fini_vaddr != 0) {
			StopModule(p, 0, nullptr, nullptr);
		}
	}
}

int RuntimeLinker::StartModule(Program* program, size_t args, const void* argp,
                               module_func_t func) {
	EXIT_IF(program == nullptr);
	EXIT_IF(program->dynamic_info == nullptr);
	EXIT_IF(program->elf == nullptr);
	EXIT_IF(!program->elf->IsShared());

	EXIT_IF(std::find(m_programs.begin(), m_programs.end(), program) == m_programs.end());

	LOGF_COLOR(Log::Color::BrightYellow, "---\n--- Start module: %s\n---\n",
	           Common::PathToString(program->file_name).c_str());

	return reinterpret_cast<module_ini_fini_func_t>(program->dynamic_info->init_vaddr +
	                                                program->base_vaddr)(args, argp, func);
}

int RuntimeLinker::StopModule(Program* program, size_t args, const void* argp, module_func_t func) {
	EXIT_IF(program == nullptr);
	EXIT_IF(program->dynamic_info == nullptr);
	EXIT_IF(program->elf == nullptr);
	EXIT_IF(!program->elf->IsShared());

	EXIT_IF(std::find(m_programs.begin(), m_programs.end(), program) == m_programs.end());

	LOGF_COLOR(Log::Color::BrightYellow, "---\n--- Stop module: %s\n---\n",
	           Common::PathToString(program->file_name).c_str());

	int result = reinterpret_cast<module_ini_fini_func_t>(program->dynamic_info->fini_vaddr +
	                                                      program->base_vaddr)(args, argp, func);

	Libs::LibKernel::PthreadDeleteStaticObjects(program);

	return result;
}

uint8_t* RuntimeLinker::TlsGetAddr(Program* program) {
	EXIT_IF(program == nullptr);

	Common::LockGuard lock(program->tls.mutex);

	auto& tls = program->tls.tlss[Common::Thread::GetThreadIdUnique()];

	if (tls.ptr == nullptr) {
		constexpr uint64_t TCB_SIZE  = 0x40;
		constexpr uint64_t TCB_ALIGN = 0x20;

		const auto tcb_offset =
		    program->tls.tcb_offset != 0 ? program->tls.tcb_offset : program->tls.image_size;
		const auto alloc_size = AlignUp(tcb_offset, TCB_ALIGN) + TCB_SIZE;
		tls.ptr        = reinterpret_cast<uint8_t*>(Libs::LibKernel::Memory::AllocateRuntimeMemory(
		    0, alloc_size, Common::VirtualMemory::Mode::ReadWrite, "thread_local_storage"));
		tls.free_func  = nullptr;
		tls.vm_alloc   = true;
		tls.alloc_size = alloc_size;

		EXIT_IF(tls.ptr == nullptr);

		std::memset(tls.ptr, 0, alloc_size);

		if (!program->tls.init_image.empty()) {
			std::memcpy(tls.ptr, program->tls.init_image.data(), program->tls.init_image.size());
		} else {
			std::memcpy(tls.ptr, reinterpret_cast<void*>(program->tls.image_vaddr),
			            program->tls.init_size);
		}

		auto* tcb = reinterpret_cast<uint64_t*>(tls.ptr + tcb_offset);
		tcb[0]    = reinterpret_cast<uint64_t>(tcb);
	}

	return tls.ptr;
}

void RuntimeLinker::DeleteTls(Program* program, int thread_id) {
	EXIT_IF(program == nullptr);

	if (thread_id == Common::Thread::GetThreadIdUnique() && g_tls_cached_main_program == program) {
		g_tls_cached_main_program = nullptr;
		g_tls_cached_main_tcb     = nullptr;
	}

	Common::LockGuard lock(program->tls.mutex);

	if (auto it = program->tls.tlss.find(thread_id); it != program->tls.tlss.end()) {
		FreeTlsBlock(&it->second);
		program->tls.tlss.erase(it);
	}
}

static uint64_t CalcBaseSize(const Elf64_Ehdr* ehdr, const Elf64_Phdr* phdr) {
	uint64_t base_size = 0;
	for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
		if (phdr[i].p_memsz != 0 && (phdr[i].p_type == PT_LOAD || phdr[i].p_type == PT_OS_RELRO)) {
			uint64_t last_addr = phdr[i].p_vaddr + GetAlignedSize(phdr + i);
			if (last_addr > base_size) {
				base_size = last_addr;
			}
		}
	}
	return base_size;
}

// The AMD CPU compatibility log line's label. Out of line so LoadProgramToMemory keeps its PGO profile.
[[gnu::noinline]] static const char* AmdCompatibilityLabel() noexcept {
	return X64InstructionEmulator::ForceSse4aTrap() ? "AMD CPU compatibility (KYTY_FORCE_SSE4A_TRAP)"
	                                                : "AMD CPU compatibility";
}

// Workaround, the root cause is not known: on a PS5 the cloth is calm.
// NHL 27 v01.003.001: the update clears UseOverriddenPadding for the body in the cloth asset of the menu jersey
// (player_jersey_adidas_notuck_small_warp), so the body gets 18.5 mm thicker and the cloth shakes. The base game and
// the 20 other skater jerseys use the override, 0 mm. This uses it for this jersey again, which is found by its data.
// Other code is left alone. KYTY_NHL_JERSEY_PADDING=0: off.
[[gnu::noinline]] static void PatchNhlJerseyPadding(uint64_t base, uint64_t size) noexcept {
	constexpr uint64_t site = 0xaf873c3; // cmp byte [record + 0x1c], 1; jne default_padding
	constexpr uint64_t stub = 0xbfad900; // zeros behind the game's code
	constexpr uint8_t  game_code[] = {0x41, 0x80, 0x7d, 0x1c, 0x01, 0x0f, 0x85, 0x5c, 0xfc, 0xff, 0xff};
	constexpr uint8_t  jump[]      = {0xe9, 0x38, 0x65, 0x02, 0x01, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
	constexpr uint8_t  check[]     = {
	    0x41, 0x80, 0x7d, 0x1c, 0x01, 0x74, 0x17, // the flag is set: override
	    0x41, 0x83, 0xff, 0x01, 0x75, 0x16, // not the first record (the body): default
	    0x48, 0x83, 0xbd, 0x08, 0xf7, 0xff, 0xff, 0x03, 0x72, 0x0c, // fewer than 3 records: default
	    0x49, 0x83, 0x7d, 0x50, 0x00, 0x74, 0x05, // the third record has no padding map (goalies): default
	    0xe9, 0xab, 0x9a, 0xfd, 0xfe, // override
	    0xe9, 0x02, 0x97, 0xfd, 0xfe, // default
	};
	constexpr uint8_t zeros[sizeof(check)] = {};

	const char* value = std::getenv("KYTY_NHL_JERSEY_PADDING");
	if ((value != nullptr && value[0] == '0') || size < stub + sizeof(check) ||
	    std::memcmp(reinterpret_cast<const void*>(base + site), game_code, sizeof(game_code)) != 0 ||
	    std::memcmp(reinterpret_cast<const void*>(base + stub), zeros, sizeof(zeros)) != 0) {
		return;
	}
	std::memcpy(reinterpret_cast<void*>(base + stub), check, sizeof(check));
	std::memcpy(reinterpret_cast<void*>(base + site), jump, sizeof(jump));
	Common::VirtualMemory::FlushInstructionCache(base + stub, sizeof(check));
	Common::VirtualMemory::FlushInstructionCache(base + site, sizeof(jump));
	std::printf("NHL27JERSEY: padding correction on\n");
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
void RuntimeLinker::LoadProgramToMemory(Program* program) {
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(program == nullptr || program->base_vaddr != 0 || program->base_size != 0 ||
	        program->elf == nullptr);

	// static uint64_t desired_base_addr = DESIRED_BASE_ADDR;

	bool is_shared   = program->elf->IsShared();
	bool is_next_gen = program->elf->IsNextGen();

	EXIT_NOT_IMPLEMENTED(!is_shared && !is_next_gen);

	const auto* ehdr = program->elf->GetEhdr();
	const auto* phdr = program->elf->GetPhdr();

	EXIT_IF(phdr == nullptr || ehdr == nullptr);

	program->base_size                 = CalcBaseSize(ehdr, phdr);
	constexpr uint64_t GUEST_PAGE_SIZE = 0x4000;
	EXIT_IF(program->base_size > UINT64_MAX - (GUEST_PAGE_SIZE - 1));
	program->base_size_aligned = AlignUp(program->base_size, GUEST_PAGE_SIZE);

	uint64_t tls_handler_size = is_shared ? 0 : Jit::SafeCall::GetSize();
	EXIT_IF(tls_handler_size > UINT64_MAX - program->base_size_aligned);
	program->mapped_size = program->base_size_aligned + tls_handler_size;
	const bool emulate_amd = Config::AmdCpuEnabled();
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	const bool protect_memory_faults = Config::RedZoneProtectionEnabled();
#else
	const bool protect_memory_faults = false;
#endif
	// Plain bools and `|`, not `||` around the call, so this function keeps its PGO profile.
	const bool force_sse4a = X64InstructionEmulator::ForceSse4aTrap();
	const bool amd_sites   = emulate_amd | force_sse4a;
	const bool patch_guest_instructions = protect_memory_faults || amd_sites;

	constexpr uint64_t INSTRUCTION_TRAMPOLINE_SIZE = 8u * 1024u * 1024u;
	if (patch_guest_instructions) {
		EXIT_IF(INSTRUCTION_TRAMPOLINE_SIZE > UINT64_MAX - program->mapped_size);
		program->mapped_size += INSTRUCTION_TRAMPOLINE_SIZE;
	}

	program->base_vaddr = Libs::LibKernel::Memory::AllocateProgramMemory(
	    g_desired_base_addr, program->mapped_size, Common::VirtualMemory::Mode::ExecuteReadWrite,
	    Common::PathToString(program->file_name.filename()).c_str());
	EXIT_IF(program->base_vaddr == 0);

	if (patch_guest_instructions) {
		const auto trampoline_addr           = program->base_vaddr + program->base_size_aligned;
		program->instruction_trampoline_size = INSTRUCTION_TRAMPOLINE_SIZE;
		RegisterGuestInstructionPatchModule(
		    reinterpret_cast<void*>(program->base_vaddr), program->base_size_aligned,
		    reinterpret_cast<void*>(trampoline_addr), program->instruction_trampoline_size);
	}
	if (!is_shared) {
		program->tls.handler_vaddr =
		    program->base_vaddr + program->base_size_aligned + program->instruction_trampoline_size;
	}

	g_desired_base_addr += CODE_BASE_INCR * (1 + program->mapped_size / CODE_BASE_INCR);

	EXIT_IF(program->base_size_aligned < program->base_size);
	LOGF("base_vaddr             = 0x%016" PRIx64 "\n"
	     "base_size              = 0x%016" PRIx64 "\n"
	     "base_size_aligned      = 0x%016" PRIx64 "\n"
	     "mapped_size            = 0x%016" PRIx64 "\n",
	     program->base_vaddr, program->base_size, program->base_size_aligned, program->mapped_size);
	if (!is_shared) {
		LOGF("tls_handler_size       = 0x%016" PRIx64 "\n", tls_handler_size);
	}

	(void)NhlStreamGuard::Install();
	(void)NhlEmptyEntryGuard::Install();
	if (!Common::HostException::InstallHandler(KytyExceptionHandler)) {
		EXIT("Failed to install the required vectored exception handler\n");
	}

	std::vector<std::pair<uint64_t, uint64_t>> executable_segments;
	uint64_t                                   eh_frame_header_addr = 0;
	uint64_t                                   eh_frame_header_size = 0;
	// NHL27STARTTIME: where the load of a program spends its time.
	double     load_read_ms  = 0.0;
	double     load_scan_ms  = 0.0;
	double     load_guard_ms = 0.0;
	const auto load_ms       = [](double from) { return Common::StartClockMs() - from; };

	for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
		if (phdr[i].p_memsz != 0 && (phdr[i].p_type == PT_LOAD || phdr[i].p_type == PT_OS_RELRO)) {
			uint64_t segment_addr        = phdr[i].p_vaddr + program->base_vaddr;
			uint64_t segment_file_size   = phdr[i].p_filesz;
			uint64_t segment_memory_size = GetAlignedSize(phdr + i);
			auto     mode                = GetMode(phdr[i].p_flags);

			LOGF("[%d] addr        = 0x%016" PRIx64 "\n"
			     "[%d] file_size   = %" PRIu64 "\n"
			     "[%d] memory_size = %" PRIu64 "\n"
			     "[%d] mode        = %s\n",
			     i, segment_addr, i, segment_file_size, i, segment_memory_size, i,
			     magic_enum::enum_name(mode));

			const double read_begin = Common::StartClockMs();
			program->elf->LoadSegment(segment_addr, phdr[i].p_offset, segment_file_size);
			load_read_ms += load_ms(read_begin);

			bool skip_protect = (phdr[i].p_type == PT_LOAD && is_next_gen &&
			                     mode == Common::VirtualMemory::Mode::NoAccess);

			if (Common::VirtualMemory::IsExecute(mode)) {
				const double scan_begin = Common::StartClockMs();
				PatchProgram(program, segment_addr, segment_memory_size);
				load_scan_ms += load_ms(scan_begin);
				executable_segments.emplace_back(segment_addr, segment_file_size);
			}

			if (!skip_protect) {
				const double guard_begin = Common::StartClockMs();
				Libs::LibKernel::Memory::SetProgramMemoryProtection(segment_addr,
				                                                    segment_memory_size, mode);

				if (Common::VirtualMemory::IsExecute(mode)) {
					Common::VirtualMemory::FlushInstructionCache(segment_addr, segment_memory_size);
				}
				load_guard_ms += load_ms(guard_begin);
			}
		}

		if (phdr[i].p_type == PT_TLS) {
			EXIT_IF(phdr[i].p_vaddr >= program->base_size);

			program->tls.image_vaddr = phdr[i].p_vaddr + program->base_vaddr;
			program->tls.init_size   = std::min(phdr[i].p_filesz, GetAlignedSize(phdr + i));
			program->tls.image_size  = GetAlignedSize(phdr + i);
			program->tls.tcb_offset  = program->tls.image_size;

			LOGF("tls addr = 0x%016" PRIx64 "\n"
			     "tls init   = %" PRIu64 "\n"
			     "tls size   = %" PRIu64 "\n"
			     "tls offset = %" PRIu64 "\n",
			     program->tls.image_vaddr, program->tls.init_size, program->tls.image_size,
			     program->tls.tcb_offset);
		}

		if (phdr[i].p_type == PT_OS_PROCPARAM) {
			EXIT_IF(program->proc_param_vaddr != 0);
			EXIT_IF(phdr[i].p_vaddr >= program->base_size);

			program->proc_param_vaddr = phdr[i].p_vaddr + program->base_vaddr;
		}

		if (patch_guest_instructions && phdr[i].p_type == PT_GNU_EH_FRAME) {
			eh_frame_header_addr = phdr[i].p_vaddr + program->base_vaddr;
			eh_frame_header_size = phdr[i].p_memsz;
		}
	}

	const double load_patch_begin = Common::StartClockMs();
	if (patch_guest_instructions) {
		std::vector<uintptr_t> function_starts;
		const bool             have_function_starts =
		    DecodeEhFrameFunctionStarts(eh_frame_header_addr, eh_frame_header_size,
		                                &function_starts) &&
		    !function_starts.empty();
		const auto module_name = Common::PathToString(program->file_name.filename());
		if (!have_function_starts) {
			Log::WriteToConsoleAndLog(
			    fmt::format("{}: {} not patched (function boundaries unavailable)\n",
			                emulate_amd ? "AMD CPU compatibility" : "Guest red-zone protection",
			                module_name));
		}
		GuestInstructionPatchResult totals {};
		for (const auto& [segment_addr, segment_size]: executable_segments) {
			const auto result = PatchGuestInstructions(segment_addr, segment_size, function_starts,
			                                           protect_memory_faults, amd_sites);
			totals.reciprocal_sqrt += result.reciprocal_sqrt;
			totals.extrq += result.extrq;
			totals.insertq += result.insertq;
			totals.rdpid += result.rdpid;
			totals.clwb += result.clwb;
			if (protect_memory_faults) {
				LOGF("Windows guest red-zone patching: %s, functions=%" PRIu64 ", red_zone=%" PRIu64
				     ", memory=%" PRIu64 ", patched=%" PRIu64 ", short=%" PRIu64 ", stack=%" PRIu64
				     ", control=%" PRIu64 ", unrelocatable=%" PRIu64 "\n",
				     module_name.c_str(),
				     result.function_count, result.red_zone_function_count,
				     result.memory_instruction_count, result.patched_memory_instruction_count,
				     result.short_memory_instruction_count,
				     result.stack_dependent_memory_instruction_count,
				     result.control_flow_memory_instruction_count,
				     result.unrelocatable_memory_instruction_count);
			}
		}
		if (amd_sites && have_function_starts) {
			InstructionPatchCounts combined {};
			std::string            details;
			for (const auto& [name, counts]: {std::pair {"VRSQRTPS", totals.reciprocal_sqrt},
			                                  {"EXTRQ", totals.extrq},
			                                  {"INSERTQ", totals.insertq},
			                                  {"RDPID", totals.rdpid},
			                                  {"CLWB", totals.clwb}}) {
				combined += counts;
				if (!details.empty()) details += "; ";
				details += fmt::format("{}: native={}, trapped={}, skipped={}", name, counts.native,
				                       counts.trapped, counts.Skipped());
			}
			const auto  found   = combined.found;
			const auto  skipped = combined.Skipped();
			const char* status  = found == 0         ? "no matching instructions"
			                      : skipped == found ? "not patched"
			                      : skipped != 0     ? "partially patched"
			                                         : "patched";
			Log::WriteToConsoleAndLog(
			    fmt::format("{}: {} {} ({})\n", AmdCompatibilityLabel(), module_name, status, details));
		}
	}

	if (!is_shared) {
		PatchNhlJerseyPadding(program->base_vaddr, program->base_size_aligned);
		SetupTlsHandler(program);
	}
	std::printf("NHL27STARTTIME game load parts: read %.0f ms, fs/tls scan %.0f ms, page protection %.0f ms, "
	            "instruction patches %.0f ms (%s)\n",
	            load_read_ms, load_scan_ms, load_guard_ms, load_ms(load_patch_begin),
	            Common::PathToString(program->file_name.filename()).c_str());
	std::fflush(stdout);

	LOGF("entry = 0x%016" PRIx64 "\n", program->elf->GetEntry() + program->base_vaddr);
}

void RuntimeLinker::DeleteProgram(Program* p) {
	auto program = std::unique_ptr<Program>(p);
	if (g_tls_main_program == program.get()) {
		g_tls_main_program = nullptr;
	}
	if (g_tls_cached_main_program == program.get()) {
		g_tls_cached_main_program = nullptr;
		g_tls_cached_main_tcb     = nullptr;
	}
	for (auto& record: g_stubbed_imports) {
		if (record.patch_vaddr >= program->base_vaddr &&
		    record.patch_vaddr < program->base_vaddr + program->mapped_size) {
			record.patch_vaddr = 0;
		}
	}

	if (program->base_vaddr != 0 || program->mapped_size != 0) {
		EXIT_IF(program->base_vaddr == 0 || program->mapped_size == 0);
		if (program->instruction_trampoline_size != 0) {
			UnregisterGuestInstructionPatchModule(reinterpret_cast<void*>(program->base_vaddr));
		}
		EXIT_IF(
		    !Libs::LibKernel::Memory::FreeGuestMemory(program->base_vaddr, program->mapped_size));
	}
}

void RuntimeLinker::ParseProgramDynamicInfo(Program* program) {
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(program == nullptr);
	EXIT_IF(program->elf == nullptr);
	EXIT_IF(program->dynamic_info != nullptr);

	program->dynamic_info = std::make_unique<DynamicInfo>();

	auto* elf = program->elf.get();

	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_HASH) && elf->HasDynValue(DT_HASH));
	GetDynDataOs(elf, &program->dynamic_info->hash_table, DT_OS_HASH);
	GetDynData(elf, program->base_vaddr, &program->dynamic_info->hash_table, DT_HASH);
	GetDynValue(elf, &program->dynamic_info->hash_table_size, DT_OS_HASHSZ);

	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_STRTAB) && elf->HasDynValue(DT_STRTAB));
	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_STRSZ) && elf->HasDynValue(DT_STRSZ));
	GetDynDataOs(elf, &program->dynamic_info->str_table, DT_OS_STRTAB);
	GetDynData(elf, program->base_vaddr, &program->dynamic_info->str_table, DT_STRTAB);
	GetDynValue(elf, &program->dynamic_info->str_table_size, DT_OS_STRSZ);
	GetDynValue(elf, &program->dynamic_info->str_table_size, DT_STRSZ);

	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_SYMTAB) && elf->HasDynValue(DT_SYMTAB));
	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_SYMENT) && elf->HasDynValue(DT_SYMENT));
	GetDynDataOs(elf, &program->dynamic_info->symbol_table, DT_OS_SYMTAB);
	GetDynData(elf, program->base_vaddr, &program->dynamic_info->symbol_table, DT_SYMTAB);
	GetDynValue(elf, &program->dynamic_info->symbol_table_total_size, DT_OS_SYMTABSZ);
	GetDynValue(elf, &program->dynamic_info->symbol_table_entry_size, DT_OS_SYMENT);
	GetDynValue(elf, &program->dynamic_info->symbol_table_entry_size, DT_SYMENT);

	GetDynPtr(elf, &program->dynamic_info->init_vaddr, DT_INIT);
	GetDynPtr(elf, &program->dynamic_info->fini_vaddr, DT_FINI);
	GetDynPtr(elf, &program->dynamic_info->init_array_vaddr, DT_INIT_ARRAY);
	GetDynPtr(elf, &program->dynamic_info->fini_array_vaddr, DT_FINI_ARRAY);
	GetDynPtr(elf, &program->dynamic_info->preinit_array_vaddr, DT_PREINIT_ARRAY);
	GetDynValue(elf, &program->dynamic_info->init_array_size, DT_INIT_ARRAYSZ);
	GetDynValue(elf, &program->dynamic_info->fini_array_size, DT_FINI_ARRAYSZ);
	GetDynValue(elf, &program->dynamic_info->preinit_array_size, DT_PREINIT_ARRAYSZ);

	Elf64_Sxword jmprel_type = 0;
	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_PLTREL) && elf->HasDynValue(DT_PLTREL));
	GetDynValue(elf, &jmprel_type, DT_OS_PLTREL);
	GetDynValue(elf, &jmprel_type, DT_PLTREL);

	EXIT_NOT_IMPLEMENTED(jmprel_type != DT_RELA);
	if (jmprel_type == DT_RELA) {
		EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_JMPREL) && elf->HasDynValue(DT_JMPREL));
		EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_PLTRELSZ) && elf->HasDynValue(DT_PLTRELSZ));
		GetDynDataOs(elf, &program->dynamic_info->jmprela_table, DT_OS_JMPREL);
		GetDynData(elf, program->base_vaddr, &program->dynamic_info->jmprela_table, DT_JMPREL);
		GetDynValue(elf, &program->dynamic_info->jmprela_table_size, DT_OS_PLTRELSZ);
		GetDynValue(elf, &program->dynamic_info->jmprela_table_size, DT_PLTRELSZ);
	}

	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_RELA) && elf->HasDynValue(DT_RELA));
	GetDynDataOs(elf, &program->dynamic_info->rela_table, DT_OS_RELA);
	GetDynData(elf, program->base_vaddr, &program->dynamic_info->rela_table, DT_RELA);
	GetDynValue(elf, &program->dynamic_info->rela_table_total_size, DT_OS_RELASZ);
	GetDynValue(elf, &program->dynamic_info->rela_table_total_size, DT_RELASZ);
	GetDynValue(elf, &program->dynamic_info->rela_table_entry_size, DT_OS_RELAENT);
	GetDynValue(elf, &program->dynamic_info->rela_table_entry_size, DT_RELAENT);
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->rela_table_total_size % sizeof(Elf64_Rela) != 0 ||
	                     program->dynamic_info->jmprela_table_size % sizeof(Elf64_Rela) != 0);
	const auto rela_count = program->dynamic_info->rela_table_total_size / sizeof(Elf64_Rela);
	const auto jmprela_count = program->dynamic_info->jmprela_table_size / sizeof(Elf64_Rela);
	program->rela_bits.resize((rela_count + jmprela_count + 7u) / 8u);

	GetDynValue(elf, &program->dynamic_info->relative_count, DT_RELACOUNT);

	GetDynValue(elf, &program->dynamic_info->debug, DT_DEBUG);
	GetDynValue(elf, &program->dynamic_info->flags, DT_FLAGS);
	GetDynValue(elf, &program->dynamic_info->textrel, DT_TEXTREL);

	EXIT_NOT_IMPLEMENTED(program->dynamic_info->debug != 0);
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->textrel != 0);

	uint64_t so_name = 0;
	GetDynValue(elf, &so_name, DT_SONAME);
	program->dynamic_info->so_name = program->dynamic_info->str_table + so_name;

	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_NEEDED_MODULE) &&
	                     elf->HasDynValue(DT_OS_NEEDED_MODULE_1));
	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_MODULE_INFO) &&
	                     elf->HasDynValue(DT_OS_MODULE_INFO_1));
	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_IMPORT_LIB) &&
	                     elf->HasDynValue(DT_OS_IMPORT_LIB_1));
	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_EXPORT_LIB) &&
	                     elf->HasDynValue(DT_OS_EXPORT_LIB_1));
	GetDynModules(elf, &program->dynamic_info->import_modules, program->dynamic_info->str_table,
	              DT_OS_NEEDED_MODULE);
	GetDynModules(elf, &program->dynamic_info->import_modules, program->dynamic_info->str_table,
	              DT_OS_NEEDED_MODULE_1);
	GetDynModules(elf, &program->dynamic_info->export_modules, program->dynamic_info->str_table,
	              DT_OS_MODULE_INFO);
	GetDynModules(elf, &program->dynamic_info->export_modules, program->dynamic_info->str_table,
	              DT_OS_MODULE_INFO_1);
	GetDynLibs(elf, &program->dynamic_info->import_libs, program->dynamic_info->str_table,
	           DT_OS_IMPORT_LIB);
	GetDynLibs(elf, &program->dynamic_info->import_libs, program->dynamic_info->str_table,
	           DT_OS_IMPORT_LIB_1);
	GetDynLibs(elf, &program->dynamic_info->export_libs, program->dynamic_info->str_table,
	           DT_OS_EXPORT_LIB);
	GetDynLibs(elf, &program->dynamic_info->export_libs, program->dynamic_info->str_table,
	           DT_OS_EXPORT_LIB_1);
}

void RuntimeLinker::Relocate(Program* program) {
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(program == nullptr);

	if (g_invalid_memory == 0) {
		g_invalid_memory = Libs::LibKernel::Memory::AllocateRuntimeMemory(
		    INVALID_MEMORY, 4096, Common::VirtualMemory::Mode::NoAccess, "invalid_memory", true);
		EXIT_NOT_IMPLEMENTED(g_invalid_memory == 0);
	}

	LOGF_COLOR(Log::Color::White, "--- Relocate program: %s ---\n",
	           Common::PathToString(program->file_name).c_str());

	EXIT_NOT_IMPLEMENTED(program->dynamic_info->symbol_table_entry_size != sizeof(Elf64_Sym));
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->rela_table_entry_size != sizeof(Elf64_Rela));
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->jmprela_table == nullptr);
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->rela_table == nullptr);
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->symbol_table == nullptr);

	const auto rela_count = static_cast<uint32_t>(
	    program->dynamic_info->rela_table_total_size / sizeof(Elf64_Rela));

	ForEachRelocation(program, [&](Elf64_Rela* r, uint32_t index, bool jmprela) {
		const auto bit_index = (jmprela ? rela_count : 0) + index;
		if ((program->rela_bits[bit_index >> 3u] & (1u << (bit_index & 7u))) == 0 &&
		    RelocateRecord(index, r, program, jmprela)) {
			program->rela_bits[bit_index >> 3u] |= 1u << (bit_index & 7u);
		}
	});

	if (program->tls.image_vaddr != 0 && program->tls.init_size != 0 &&
	    program->tls.init_image.empty()) {
		const auto* src = reinterpret_cast<const uint8_t*>(program->tls.image_vaddr);
		program->tls.init_image.assign(src, src + program->tls.init_size);
	}
}

const ModuleId* RuntimeLinker::FindModule(const Program& program, const std::string& id) {
	const auto& import_modules = program.dynamic_info->import_modules;

	if (auto it = std::find_if(import_modules.begin(), import_modules.end(),
	                           [&id](const auto& module) { return module.id == id; });
	    it != import_modules.end()) {
		return &(*it);
	}

	const auto& export_modules = program.dynamic_info->export_modules;

	if (auto it = std::find_if(export_modules.begin(), export_modules.end(),
	                           [&id](const auto& module) { return module.id == id; });
	    it != export_modules.end()) {
		return &(*it);
	}

	return nullptr;
}

const LibraryId* RuntimeLinker::FindLibrary(const Program& program, const std::string& id) {
	const auto& import_libs = program.dynamic_info->import_libs;

	if (auto it = std::find_if(import_libs.begin(), import_libs.end(),
	                           [&id](const auto& lib) { return lib.id == id; });
	    it != import_libs.end()) {
		return &(*it);
	}

	const auto& export_libs = program.dynamic_info->export_libs;

	if (auto it = std::find_if(export_libs.begin(), export_libs.end(),
	                           [&id](const auto& lib) { return lib.id == id; });
	    it != export_libs.end()) {
		return &(*it);
	}

	return nullptr;
}

void RuntimeLinker::CreateSymbolDatabase(Program* program) {
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(program == nullptr);
	EXIT_IF(program->export_symbols != nullptr);
	EXIT_IF(program->import_symbols != nullptr);

	program->export_symbols = std::make_unique<SymbolDatabase>();
	program->import_symbols = std::make_unique<SymbolDatabase>();

	auto syms = [](Program* program, SymbolDatabase* symbols, bool is_export) {
		if (program->dynamic_info->symbol_table == nullptr ||
		    program->dynamic_info->str_table == nullptr) {
			return;
		}

		for (auto* sym = program->dynamic_info->symbol_table;
		     reinterpret_cast<uint8_t*>(sym) <
		     reinterpret_cast<uint8_t*>(program->dynamic_info->symbol_table) +
		         program->dynamic_info->symbol_table_total_size;
		     sym++) {
			std::string id   = std::string(program->dynamic_info->str_table + sym->st_name);
			auto        bind = sym->GetBind();
			auto        type = sym->GetType();
			auto        ids  = Common::Split(id, '#');

			if (ids.size() == 3) {
				const auto* l = FindLibrary(*program, ids.at(1));
				const auto* m = FindModule(*program, ids.at(2));

				if (l != nullptr && m != nullptr && (bind == STB_GLOBAL || bind == STB_WEAK) &&
				    (type == STT_FUNC || type == STT_OBJECT || type == STT_NOTYPE) &&
				    is_export == (sym->st_value != 0)) {
					SymbolResolve sr {};
					sr.name                 = ids.at(0);
					sr.library              = l->name;
					sr.library_version      = l->version;
					sr.module               = m->name;
					sr.module_version_major = m->version_major;
					sr.module_version_minor = m->version_minor;
					switch (type) {
						case STT_NOTYPE: sr.type = SymbolType::NoType; break;
						case STT_FUNC: sr.type = SymbolType::Func; break;
						case STT_OBJECT: sr.type = SymbolType::Object; break;
						default: sr.type = SymbolType::Unknown; break;
					}
					symbols->Add(sr, (is_export ? sym->st_value + program->base_vaddr : 0));
				}
			}
		}
	};

	syms(program, program->export_symbols.get(), true);
	syms(program, program->import_symbols.get(), false);
}

void RuntimeLinker::SetupTlsHandler(Program* program) {
	EXIT_IF(program == nullptr);
	EXIT_IF(g_tls_main_program != nullptr);
	EXIT_IF(program->elf == nullptr);
	EXIT_IF(program->elf->IsShared());
	EXIT_IF(program->tls.handler_vaddr == 0);

	g_tls_main_program = program;

	auto* code = new (reinterpret_cast<void*>(program->tls.handler_vaddr)) Jit::SafeCall;

	code->SetFunc(TlsMainGetAddr);

	for (uint8_t reg = 1; reg < 8; reg++) {
		if (reg == 4) {
			continue;
		}

		auto* stub = new (reinterpret_cast<void*>(program->tls.handler_vaddr +
		                                          Jit::TlsRegStub::GetOffset(reg))) Jit::TlsRegStub;
		stub->SetFunc(program->tls.handler_vaddr);
		stub->SetOutputReg(reg);
	}

	EXIT_IF(!Libs::LibKernel::Memory::ProtectGuestMemory(program->tls.handler_vaddr,
	                                                     Jit::SafeCall::GetSize(),
	                                                     Common::VirtualMemory::Mode::Execute));
	Common::VirtualMemory::FlushInstructionCache(program->tls.handler_vaddr,
	                                             Jit::SafeCall::GetSize());
}

void RuntimeLinker::DeleteTlss(int thread_id) {
	Common::LockGuard lock(m_mutex);

	for (auto* p: m_programs) {
		DeleteTls(p, thread_id);
	}
}

void RuntimeLinker::SetApplicationHeapApi(void* const api[10]) {
	Common::LockGuard lock(m_mutex);

	if (api == nullptr || api[0] == nullptr || api[1] == nullptr) {
		m_application_heap_malloc         = nullptr;
		m_application_heap_free           = nullptr;
		m_application_heap_posix_memalign = nullptr;
		return;
	}

	m_application_heap_malloc = reinterpret_cast<application_heap_malloc_func_t>(api[0]);
	m_application_heap_free   = reinterpret_cast<application_heap_free_func_t>(api[1]);
	m_application_heap_posix_memalign =
	    reinterpret_cast<application_heap_posix_memalign_func_t>(api[6]);
}

void* RuntimeLinker::ApplicationHeapMemalign(uint64_t alignment, uint64_t size) {
	Common::LockGuard lock(m_mutex);

	if (m_application_heap_posix_memalign != nullptr) {
		void* ptr = nullptr;
		return m_application_heap_posix_memalign(&ptr, alignment, size) == 0 ? ptr : nullptr;
	}

	return nullptr;
}

void* RuntimeLinker::ApplicationHeapMalloc(uint64_t size) {
	Common::LockGuard lock(m_mutex);

	return m_application_heap_malloc != nullptr ? m_application_heap_malloc(size) : nullptr;
}

} // namespace Loader
