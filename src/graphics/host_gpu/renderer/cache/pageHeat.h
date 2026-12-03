#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CACHE_PAGEHEAT_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CACHE_PAGEHEAT_H_

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Libs::Graphics {

// Learns which pages of the write-fault windows (KYTY_FAULT_COALESCE_PAGES) really change. A window releases many
// pages for one faulting write, and each released page is uploaded again. Most of them hold the same bytes as
// before: NHL 27 uploaded 16-29 MB a frame that way. The host copy thread hashes each page it copies for an upload;
// a page whose bytes were the same for ColdUploads uploads in a row is cold, and the windows leave it protected.
// A write to a cold page faults by itself and makes it warm again, so a wrong guess only costs one fault.
// KYTY_PAGE_HEAT=0 switches it off.
class PageHeat {
public:
	static constexpr uint32_t ColdUploads = 12;
	static constexpr uint64_t PageBytes   = 4096;
	// A run of more cold pages than this ends a window; shorter runs stay in it (one protection change).
	static constexpr uint32_t GapPages = 3;

	static bool Enabled() noexcept;
	// Host copy thread: `size` bytes at guest address vaddr were copied from source for an upload.
	static void Learn(uint64_t vaddr, const void* source, size_t size) noexcept;
	// The page holding vaddr takes a write.
	static void Touch(uint64_t vaddr) noexcept;
	[[nodiscard]] static bool Cold(uint64_t vaddr) noexcept;
	// The part of the window [begin, begin + size) to release for a write to fault_vaddr.
	static void Trim(uint64_t fault_vaddr, uint64_t& begin, uint64_t& size) noexcept;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CACHE_PAGEHEAT_H_
