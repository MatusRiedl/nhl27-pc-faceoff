#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

// KYTY_DBG_DRAW_FROM=1, a test: which code of the game asks for the draws. Every draw or dispatch the game writes
// notes the chain of its callers; when the command thread runs it, the chain gets the count. Every 5 s the
// NHL27DRAWFROM lines: how many ran, how many the game wrote, and the return addresses (eboot+...), nearest first.
namespace Common::DrawCensus {

constexpr uint64_t GuestBase = 0x900000000ull;
constexpr uint64_t GuestCode = 0xbfb0000ull;
// The render module of the game (Engine.Render.Core2.PlatformPs5.prx) writes all draws.
constexpr uint64_t RenderBase = 0x930000000ull;
constexpr uint64_t RenderCode = 0x18da2cull;
constexpr size_t   Depth     = 12;
constexpr size_t   Chains    = 4096; // Entry 0 = not known.
constexpr size_t   Packets   = size_t {1} << 19u;

struct Chain {
	std::atomic<uint64_t>       key {0};
	std::atomic<uint64_t>       ran {0};
	std::atomic<uint64_t>       written {0};
	std::array<uint32_t, Depth> from {};
	const char*                 kind = "";
};
inline std::array<Chain, Chains>                  g_chains;
inline std::array<std::atomic<uint64_t>, Packets> g_packets;

inline std::atomic<uint64_t>                      g_calls {0};
inline std::atomic<uint64_t>                      g_refused {0};
inline std::atomic<uint64_t>                      g_refused_from {0};

[[nodiscard]] inline bool Enabled() noexcept {
	static const bool on = std::getenv("KYTY_DBG_DRAW_FROM") != nullptr;
	return on;
}

[[nodiscard]] inline size_t PacketSlot(uint64_t address) noexcept {
	return static_cast<size_t>(((address >> 2u) * 0x9e3779b97f4a7c15ull) >> 45u);
}

// slot = where the return address into the game stands on the stack.
__attribute__((noinline)) inline void Written(const uint32_t* packet, const uint64_t* slot, const char* kind) noexcept {
	const auto is_code = [](uint64_t v) { return (v > GuestBase && v < GuestBase + GuestCode) || (v > RenderBase && v < RenderBase + RenderCode); };
	std::array<uint32_t, Depth> from {};
	size_t                      n   = 0;
	uint64_t                    key = reinterpret_cast<uint64_t>(kind);
	const auto                  add = [&](uint64_t v) {
        from[n++] = static_cast<uint32_t>(v - GuestBase);
        key       = (key ^ v) * 0x100000001b3ull;
        key ^= key >> 29u;
	};
	g_calls.fetch_add(1, std::memory_order_relaxed);
	if (packet == nullptr || !is_code(*slot)) {
		g_refused.fetch_add(1, std::memory_order_relaxed);
		g_refused_from.store(*slot, std::memory_order_relaxed);
		return;
	}
	add(*slot);
	// The caller's own frame is the first pair of "older frame, return address" above; from there the chain is exact.
	const uint64_t* frame = nullptr;
	for (const uint64_t* p = slot + 1; p < slot + 512; ++p) {
		const uint64_t at = reinterpret_cast<uint64_t>(p);
		if (p[0] > at && p[0] < at + 0x20000 && (p[0] & 7u) == 0 && is_code(p[1])) {
			frame = p;
			break;
		}
	}
	while (frame != nullptr && n < Depth && is_code(frame[1])) {
		add(frame[1]);
		const uint64_t at   = reinterpret_cast<uint64_t>(frame);
		const uint64_t next = frame[0];
		frame = next > at && next < at + 0x20000 && (next & 7u) == 0 ? reinterpret_cast<const uint64_t*>(next) : nullptr;
	}
	key |= 1u;
	size_t id = 0;
	for (size_t i = 0; i < 64; ++i) {
		const size_t at   = 1 + (key >> 7u) % (Chains - 1);
		const size_t slot_id = 1 + (at - 1 + i) % (Chains - 1);
		uint64_t     old  = g_chains[slot_id].key.load(std::memory_order_acquire);
		if (old == 0 && g_chains[slot_id].key.compare_exchange_strong(old, key)) {
			g_chains[slot_id].from = from;
			g_chains[slot_id].kind = kind;
			old                    = key;
		}
		if (old == key) {
			id = slot_id;
			break;
		}
	}
	g_chains[id].written.fetch_add(1, std::memory_order_relaxed);
	const uint64_t address = reinterpret_cast<uint64_t>(packet);
	g_packets[PacketSlot(address)].store((address >> 2u) << 12u | id, std::memory_order_release);
}

// On the command thread only.
inline void Ran(const uint32_t* packet, uint64_t now_ns) {
	const uint64_t address = reinterpret_cast<uint64_t>(packet);
	const uint64_t value   = g_packets[PacketSlot(address)].load(std::memory_order_acquire);
	const size_t   id      = value >> 12u == (address >> 2u & ((uint64_t {1} << 52u) - 1)) ? value & 0xfffu : 0;
	g_chains[id].ran.fetch_add(1, std::memory_order_relaxed);
	static uint64_t printed = now_ns;
	if (now_ns - printed < 5000000000ull) {
		return;
	}
	printed = now_ns;
	struct Row {
		uint64_t ran, written;
		size_t   id;
	};
	std::vector<Row> rows;
	uint64_t         all = 0;
	for (size_t i = 0; i < Chains; ++i) {
		const uint64_t ran     = g_chains[i].ran.exchange(0, std::memory_order_relaxed);
		const uint64_t written = g_chains[i].written.exchange(0, std::memory_order_relaxed);
		all += ran;
		if (ran + written != 0) {
			rows.push_back({ran, written, i});
		}
	}
	std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.ran > b.ran; });
	std::printf("NHL27DRAWFROM: all=%" PRIu64 " chains=%zu calls=%" PRIu64 " refused=%" PRIu64 " last=0x%" PRIx64 " table=%p\n", all,
	            rows.size(), g_calls.exchange(0), g_refused.exchange(0), g_refused_from.load(), static_cast<void*>(&g_chains));
	for (size_t i = 0; i < rows.size() && i < 60; ++i) {
		const auto& chain = g_chains[rows[i].id];
		std::printf("NHL27DRAWFROM: ran=%" PRIu64 " written=%" PRIu64 " %s", rows[i].ran, rows[i].written,
		            rows[i].id == 0 ? "unknown" : chain.kind);
		for (const uint32_t from: chain.from) {
			std::printf(from != 0 ? " %x" : "", from);
		}
		std::printf("\n");
	}
}

} // namespace Common::DrawCensus
