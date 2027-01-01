#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_VRAMPOLICY_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_VRAMPOLICY_H_

// What happens when video memory runs out (NHL27VRAM lines). NHL 27 uses 6-8 GB of video memory in a match, so a
// 6 GB card fills up; the texture collector cannot free the textures the game keeps in its texture heaps.
//
// KYTY_VRAM_PAGEABLE (default 1): enable VK_EXT_pageable_device_local_memory (with VK_EXT_memory_priority, which it
// requires) when the driver offers both, so the driver moves idle video memory to system memory when VRAM is full
// instead of refusing allocations. 0 leaves both off.
// KYTY_DBG_VRAM_RESERVE_MB=N (tests only, default 0): hold N MB of video memory from start-up, at the highest memory
// priority, to reproduce a smaller card (10000 on a 16 GB card leaves about what a 6 GB card has).
// KYTY_DBG_VRAM_RESERVE_HIDE=1 (tests only, with the reserve): the block is taken out of the card size, the budget and
// the usage the emulator sees (vma.cpp), so the cleaners and the block sizes act as on the smaller card.
// Images that video memory refuses go to system memory (vma.cpp, CreateImageOrSpill) instead of ending the run.

#include <cstdint>
#include <vk_mem_alloc.h>

namespace Libs::Graphics::Vram {

[[nodiscard]] bool PageableWanted() noexcept;

// Device creation: VK_EXT_memory_priority's feature is on, so allocations may carry a priority.
void SetPriorityEnabled(bool enabled) noexcept;
[[nodiscard]] bool PriorityEnabled() noexcept;

// KYTY_VRAM_KEEP_WORK (default 1; needs KYTY_VRAM_PAGEABLE's extensions): on a full card, the memory that the card
// works in stays there and Windows moves idle textures out. Render targets and game buffers get the highest priority,
// and game buffers may go over the budget. 0 = as before: every block has the same priority, and a buffer made over the
// budget lives in system memory for good (6 GB card: 500 to 950 MB, read over PCIe in every frame).
[[nodiscard]] bool KeepWork() noexcept;

// A game buffer of this size may still go over the budget: 8 MiB or more always (the ice, 49 to 196 MB, is used in
// every frame: in system memory it halves the frame rate), a smaller one while the card is at most
// KYTY_VRAM_KEEP_OVER_MB (default 512) over.
[[nodiscard]] bool BufferMayExceedBudget(VmaAllocator allocator, uint64_t size) noexcept;

// The priority of the device memory that this thread allocates while it lives (only with KeepWork).
class PriorityScope {
public:
	explicit PriorityScope(bool high) noexcept;
	~PriorityScope();
	PriorityScope(const PriorityScope&)            = delete;
	PriorityScope& operator=(const PriorityScope&) = delete;

private:
	bool m_previous;
};

} // namespace Libs::Graphics::Vram

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_VRAMPOLICY_H_ */
