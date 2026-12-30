#pragma once

#include "common/abi.h"
#include "common/virtualMemory.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <intrin.h>
#include <mutex>
#include <vector>
#include <windows.h>

// KYTY_DBG_RENDER_OPS=1, a test: the render commands of the game. Its engine writes neutral command lists and one
// module (Engine.Render.Core2.PlatformPs5.prx, v01.003.001) turns them into PS5 packets, one handler for each kind of
// command. The two loops that call the handlers call Run() instead, which counts and times each command and then runs
// the game's own handler: the picture does not change. NHL27OPS lines every 5 s.
namespace Loader::NhlRenderOps {

struct Op {
	std::atomic<uint64_t> count {0};
	std::atomic<uint64_t> own {0};   // Cycles without the commands inside it.
	std::atomic<uint64_t> bytes {0};
};
struct PerThread {
	std::array<Op, 256> ops;
};
inline std::mutex                                  g_mutex;
inline std::vector<PerThread*>                     g_threads; // Kept to the end of the process.
inline std::atomic<uint64_t>                       g_next_print {0};
inline std::array<std::array<uint8_t, 96>, 256>    g_sample {};
inline std::array<std::atomic<uint32_t>, 256>      g_sample_size {};

inline uint64_t NowNs() {
	return static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

inline void Print(uint64_t now) {
	const std::lock_guard lock(g_mutex);
	static uint64_t       old_ns = 0;
	static uint64_t       old_tsc = 0;
	const uint64_t        tsc = __rdtsc();
	const double          per_ms = old_ns == 0 ? 0.0 : static_cast<double>(tsc - old_tsc) / (static_cast<double>(now - old_ns) / 1e6);
	std::array<std::array<uint64_t, 3>, 256> sum {};
	for (auto* t: g_threads) {
		for (size_t i = 0; i < 256; ++i) {
			sum[i][0] += t->ops[i].count.exchange(0, std::memory_order_relaxed);
			sum[i][1] += t->ops[i].own.exchange(0, std::memory_order_relaxed);
			sum[i][2] += t->ops[i].bytes.exchange(0, std::memory_order_relaxed);
		}
	}
	if (per_ms > 0.0) {
		std::printf("NHL27OPS: span_ms=%.0f threads=%zu\n", static_cast<double>(now - old_ns) / 1e6, g_threads.size());
		for (size_t i = 0; i < 256; ++i) {
			if (sum[i][0] != 0) {
				std::printf("NHL27OPS: op=%02zx count=%" PRIu64 " ms=%.3f bytes=%" PRIu64 "\n", i, sum[i][0],
				            static_cast<double>(sum[i][1]) / per_ms, sum[i][2]);
			}
		}
	}
	old_ns  = now;
	old_tsc = tsc;
	static std::array<bool, 256> shown {};
	for (size_t i = 0; i < 256; ++i) {
		const uint32_t size = g_sample_size[i].load(std::memory_order_acquire);
		if (size > 1 && !shown[i]) {
			shown[i] = true;
			std::printf("NHL27OPS: sample op=%02zx ", i);
			for (uint32_t b = 0; b < size - 1; ++b) {
				std::printf("%02x", g_sample[i][b]);
			}
			std::printf("\n");
		}
	}
}

// The encoder: +8 = the command, +0x48 = one handler for each kind of command. A handler moves +8 to the next command.
inline void KYTY_SYSV_ABI Run(uint8_t* encoder) {
	using Handler = void(KYTY_SYSV_ABI*)(uint8_t*, const uint8_t*);
	static thread_local PerThread* mine   = nullptr;
	static thread_local uint64_t   inside = 0;
	if (mine == nullptr) {
		mine = new PerThread;
		const std::lock_guard lock(g_mutex);
		g_threads.push_back(mine);
	}
	const uint8_t* command = nullptr;
	std::memcpy(&command, encoder + 8, sizeof(command));
	const uint8_t op      = *command;
	Handler       handler = nullptr;
	std::memcpy(&handler, encoder + 0x48 + size_t {op} * 8, sizeof(handler));

	const uint64_t outer = inside;
	inside               = 0;
	const uint64_t start = __rdtsc();
	handler(encoder, command);
	const uint64_t time = __rdtsc() - start;
	auto&          row  = mine->ops[op];
	row.count.fetch_add(1, std::memory_order_relaxed);
	row.own.fetch_add(time > inside ? time - inside : 0, std::memory_order_relaxed);
	inside = outer + time;

	const uint8_t* next = nullptr;
	std::memcpy(&next, encoder + 8, sizeof(next));
	const uint64_t length = next > command ? static_cast<uint64_t>(next - command) : 0;
	if (length < 0x10000) {
		row.bytes.fetch_add(length, std::memory_order_relaxed);
		uint32_t none = 0;
		if (length != 0 && g_sample_size[op].load(std::memory_order_relaxed) == 0 && g_sample_size[op].compare_exchange_strong(none, 1)) {
			const uint32_t size = static_cast<uint32_t>(length < 96 ? length : 96);
			std::memcpy(g_sample[op].data(), command, size);
			g_sample_size[op].store(size + 1, std::memory_order_release);
		}
	}
	if (op <= 1) { // End of a list: a quiet place to look at the clock.
		const uint64_t now  = NowNs();
		uint64_t       due  = g_next_print.load(std::memory_order_relaxed);
		if (now >= due && g_next_print.compare_exchange_strong(due, now + 5000000000ull)) {
			Print(now);
		}
	}
}

inline void Patch(uint64_t module_base) {
	if (std::getenv("KYTY_DBG_RENDER_OPS") == nullptr) {
		return;
	}
	// mov rsi, [rbx + 8]; mov rdi, rbx; movzx eax, byte ptr [rsi]; call [rbx + rax * 8 + 0x48]
	static constexpr uint8_t  Expected[14] = {0x48, 0x8b, 0x73, 0x08, 0x48, 0x89, 0xdf, 0x0f, 0xb6, 0x06, 0xff, 0x54, 0xc3, 0x48};
	static constexpr uint64_t Loops[2]     = {0x844f0, 0xdf300};
	static constexpr uint64_t Gap          = 0xba2; // 14 unused bytes (int3) between two functions.
	uint8_t                   gap[14];
	std::memset(gap, 0xcc, sizeof(gap));
	bool same = Common::VirtualMemory::IsReadable(module_base + Gap, sizeof(gap)) &&
	            std::memcmp(reinterpret_cast<const void*>(module_base + Gap), gap, sizeof(gap)) == 0;
	for (const uint64_t loop: Loops) {
		same = same && Common::VirtualMemory::IsReadable(module_base + loop, sizeof(Expected)) &&
		       std::memcmp(reinterpret_cast<const void*>(module_base + loop), Expected, sizeof(Expected)) == 0;
	}
	if (!same) {
		std::printf("NHL27OPS: not on: the bytes of the render module differ (other game version?)\n");
		return;
	}
	const auto write = [](uint64_t address, const uint8_t* bytes, size_t size) {
		auto* ptr = reinterpret_cast<void*>(address);
		DWORD old = 0;
		if (VirtualProtect(ptr, size, PAGE_EXECUTE_READWRITE, &old) == 0) {
			return false;
		}
		std::memcpy(ptr, bytes, size);
		(void)VirtualProtect(ptr, size, old, &old);
		Common::VirtualMemory::FlushInstructionCache(address, size);
		return true;
	};
	uint8_t        jump[14] = {0xff, 0x25, 0, 0, 0, 0}; // jmp [rip + 0]; address
	const uint64_t target   = reinterpret_cast<uint64_t>(&Run);
	std::memcpy(jump + 6, &target, sizeof(target));
	bool ok = write(module_base + Gap, jump, sizeof(jump));
	for (const uint64_t loop: Loops) {
		// mov rdi, rbx; 6 bytes of NOP; call the gap. The return address stays the same.
		uint8_t       code[14] = {0x48, 0x89, 0xdf, 0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00, 0xe8};
		const int32_t distance = static_cast<int32_t>(static_cast<int64_t>(Gap) - static_cast<int64_t>(loop + sizeof(code)));
		std::memcpy(code + 10, &distance, sizeof(distance));
		ok = ok && write(module_base + loop, code, sizeof(code));
	}
	std::printf("NHL27OPS: %s\n", ok ? "on" : "not on: VirtualProtect failed");
}

} // namespace Loader::NhlRenderOps
