#ifndef EMULATOR_SRC_LOADER_NULLSLOTS_H_
#define EMULATOR_SRC_LOADER_NULLSLOTS_H_

#include <cstddef>
#include <cstdint>

namespace Loader {

// Crash diagnostics for a guest that read through an empty pointer: finds the list the pointer came from. A compiled loop
// over a list keeps its start in one register and the byte offset of the current entry in another, so the empty entry is
// at the sum of two registers.
struct NullSlot {
	int      base  = -1; // index of the register with the start of the list
	int      index = -1; // index of the register with the offset
	uint64_t address = 0;
	uint64_t empty_before = 0; // empty entries directly before this one
	uint64_t empty_after  = 0; // empty entries directly after it
	uint64_t filled_later = 0; // filled entries among the ones looked at after it
	uint64_t looked_at    = 0; // how many entries after it could be read
};

constexpr uint64_t NullSlotLowestList = 0x1000000000ull; // guest heaps
constexpr uint64_t NullSlotHighestList = 0x4000000000ull;
constexpr uint64_t NullSlotMaxOffset   = 0x1000000ull;
constexpr uint64_t NullSlotMaxEntries  = 8192;

// `read(address, value)` reads one aligned qword, false when it cannot. Returns how many of `slots` were filled.
template <typename Read>
size_t FindNullSlots(const uint64_t* regs, size_t reg_count, NullSlot* slots, size_t slot_count, Read&& read) {
	size_t found = 0;
	for (size_t b = 0; b < reg_count; b++) {
		if (regs[b] < NullSlotLowestList || regs[b] >= NullSlotHighestList || (regs[b] & 7u) != 0) {
			continue;
		}
		for (size_t x = 0; x < reg_count && found < slot_count; x++) {
			if (regs[x] < 8 || regs[x] >= NullSlotMaxOffset || (regs[x] & 7u) != 0) {
				continue;
			}
			NullSlot slot {static_cast<int>(b), static_cast<int>(x), regs[b] + regs[x], 0, 0, 0, 0};
			uint64_t value = 0;
			if (!read(slot.address, value) || value != 0) {
				continue;
			}
			for (uint64_t at = slot.address; at > regs[b] && read(at - 8, value) && value == 0; at -= 8) {
				slot.empty_before++;
			}
			bool run = true;
			for (uint64_t i = 1; i <= NullSlotMaxEntries && read(slot.address + i * 8, value); i++) {
				slot.looked_at++;
				run = run && value == 0;
				slot.empty_after += run ? 1u : 0u;
				slot.filled_later += value != 0 ? 1u : 0u;
			}
			slots[found++] = slot;
		}
	}
	return found;
}

} // namespace Loader

#endif /* EMULATOR_SRC_LOADER_NULLSLOTS_H_ */
