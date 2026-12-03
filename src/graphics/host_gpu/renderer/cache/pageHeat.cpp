#include "graphics/host_gpu/renderer/cache/pageHeat.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <xxhash.h>

namespace Libs::Graphics {

namespace {

// One entry per page of a 512 MiB direct-mapped table: hash (40 bits), tag (16 bits), equal uploads (8 bits).
constexpr uint32_t IndexBits = 17;
constexpr uint64_t IndexMask = (uint64_t {1} << IndexBits) - 1;

std::array<std::atomic<uint64_t>, size_t {1} << IndexBits> g_pages {};

struct Stats {
	std::atomic<uint64_t> uploaded {0}, same {0}, touched {0}, trimmed {0}, released {0};
};
Stats g_stats;

struct Slot {
	std::atomic<uint64_t>* entry;
	uint64_t               tag;
};

Slot Find(uint64_t vaddr) noexcept {
	const uint64_t page = vaddr / PageHeat::PageBytes;
	return {&g_pages[page & IndexMask], (page >> IndexBits) & 0xffffu};
}

constexpr uint64_t Tag(uint64_t entry) noexcept { return (entry >> 8u) & 0xffffu; }
constexpr uint64_t Equal(uint64_t entry) noexcept { return entry & 0xffu; }

bool LogEnabled() noexcept {
	static const bool on = [] {
		const char* value = std::getenv("KYTY_PAGE_HEAT_LOG");
		return value != nullptr && value[0] != '0';
	}();
	return on;
}

void Report() noexcept {
	static auto last = std::chrono::steady_clock::now();
	const auto  now  = std::chrono::steady_clock::now();
	if (now - last < std::chrono::seconds(5)) {
		return;
	}
	last = now;
	const auto take = [](std::atomic<uint64_t>& value) {
		return static_cast<unsigned long long>(value.exchange(0, std::memory_order_relaxed));
	};
	const auto uploaded = take(g_stats.uploaded);
	const auto same     = take(g_stats.same);
	const auto touched  = take(g_stats.touched);
	const auto trimmed  = take(g_stats.trimmed);
	const auto released = take(g_stats.released);
	std::printf("NHL27PAGEHEAT 5s: pages uploaded %llu, of them unchanged %llu; write faults %llu (their windows: %llu pages "
	            "released, %llu cold pages left out)\n",
	            uploaded, same, touched, released, trimmed);
	std::fflush(stdout);
}

} // namespace

bool PageHeat::Enabled() noexcept {
	static const bool on = [] {
		const char* value = std::getenv("KYTY_PAGE_HEAT");
		return value == nullptr || value[0] != '0';
	}();
	return on;
}

void PageHeat::Learn(uint64_t vaddr, const void* source, size_t size) noexcept {
	const uint64_t end = vaddr + size;
	uint64_t       at  = (vaddr + PageBytes - 1) & ~(PageBytes - 1);
	uint64_t       n   = 0;
	uint64_t       eq  = 0;
	for (; at + PageBytes <= end; at += PageBytes) {
		const uint64_t hash = XXH3_64bits(static_cast<const uint8_t*>(source) + (at - vaddr), PageBytes) >> 24u;
		const auto     slot = Find(at);
		const uint64_t old  = slot.entry->load(std::memory_order_relaxed);
		const bool     same = old != 0 && Tag(old) == slot.tag && (old >> 24u) == hash;
		const uint64_t equal = same ? std::min<uint64_t>(Equal(old) + 1, 0xff) : 0;
		slot.entry->store((hash << 24u) | (slot.tag << 8u) | equal, std::memory_order_relaxed);
		n++;
		eq += same ? 1 : 0;
	}
	if (LogEnabled() && n != 0) {
		g_stats.uploaded.fetch_add(n, std::memory_order_relaxed);
		g_stats.same.fetch_add(eq, std::memory_order_relaxed);
		Report();
	}
}

void PageHeat::Touch(uint64_t vaddr) noexcept {
	const auto slot = Find(vaddr);
	const auto old  = slot.entry->load(std::memory_order_relaxed);
	if (Tag(old) == slot.tag && Equal(old) != 0) {
		slot.entry->store(old & ~uint64_t {0xff}, std::memory_order_relaxed);
	}
}

bool PageHeat::Cold(uint64_t vaddr) noexcept {
	const auto slot = Find(vaddr);
	const auto old  = slot.entry->load(std::memory_order_relaxed);
	return Tag(old) == slot.tag && Equal(old) >= ColdUploads;
}

void PageHeat::Trim(uint64_t fault_vaddr, uint64_t& begin, uint64_t& size) noexcept {
	const uint64_t end   = begin + size;
	const uint64_t fault = fault_vaddr & ~(PageBytes - 1);
	uint64_t       low   = fault;
	uint64_t       high  = fault;
	uint32_t       cold  = 0;
	for (uint64_t page = fault; page > begin && cold <= GapPages;) {
		page -= PageBytes;
		if (Cold(page)) {
			cold++;
		} else {
			cold = 0;
			low  = page;
		}
	}
	cold = 0;
	for (uint64_t page = fault + PageBytes; page < end && cold <= GapPages; page += PageBytes) {
		if (Cold(page)) {
			cold++;
		} else {
			cold = 0;
			high = page;
		}
	}
	if (LogEnabled()) {
		const uint64_t kept = (high + PageBytes - low) / PageBytes;
		g_stats.touched.fetch_add(1, std::memory_order_relaxed);
		g_stats.released.fetch_add(kept, std::memory_order_relaxed);
		g_stats.trimmed.fetch_add(size / PageBytes - kept, std::memory_order_relaxed);
	}
	begin = low;
	size  = high + PageBytes - low;
}

} // namespace Libs::Graphics
