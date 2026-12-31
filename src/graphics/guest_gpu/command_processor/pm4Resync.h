#ifndef EMULATOR_SRC_GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_PM4RESYNC_H_
#define EMULATOR_SRC_GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_PM4RESYNC_H_

#include "graphics/guest_gpu/pm4.h"

#include <cstdint>

namespace Libs::Graphics::Pm4 {

// Finds the next packet after a hole in a command buffer. The words behind a hole can be the rest of a packet that lost
// its header, and such a word can look like a header itself. So a place only counts when ChainLength packets follow each
// other from there, or when whole packets reach exactly the end of the buffer.
// read(i): the word at i. known(opcode): the command processor has a handler for it.
// Returns `total` when there is no such place: the rest of the buffer is lost.
template <class Read, class Known>
[[nodiscard]] uint32_t FindNextPacket(Read&& read, uint32_t from, uint32_t total, Known&& known) {
	constexpr uint32_t ChainLength = 4;
	const auto         chain       = [&](uint32_t at) {
		for (uint32_t packets = 0; at < total && packets < ChainLength;) {
			const uint32_t header = read(at);
			if (header == 0x80000000u || PacketSizeDw(header) == 1u) {
				at++; // a filler word says nothing about the place
				continue;
			}
			const uint32_t length = PacketSizeDw(header);
			if ((header >> 30u) != 3u || !known((header >> 8u) & 0xffu) || length > total - at) {
				return false;
			}
			at += length;
			packets++;
		}
		return true;
	};
	for (uint32_t at = from; at < total; at++) {
		if (chain(at)) {
			return at;
		}
	}
	return total;
}

} // namespace Libs::Graphics::Pm4

#endif
