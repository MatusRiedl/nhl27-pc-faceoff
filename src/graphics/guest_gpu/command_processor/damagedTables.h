#ifndef EMULATOR_SRC_GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_DAMAGEDTABLES_H_
#define EMULATOR_SRC_GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_DAMAGEDTABLES_H_

#include <array>
#include <cstddef>
#include <cstdint>

namespace Libs::Graphics {

// The indirect register tables that stayed damaged after the command processor waited for the GPU and read them again.
// The same table with the same words is skipped at once the next time: waiting cannot repair it, and a game uses it in
// every frame. Other words at the same address (the game filled it again) are a new table. One per thread, no locks.
class DamagedTables {
public:
	static constexpr size_t Capacity = 32;

	static uint64_t Hash(const uint32_t* words, size_t count) {
		uint64_t hash = 0xcbf29ce484222325ull;
		for (size_t i = 0; i < count; i++) {
			hash = (hash ^ words[i]) * 0x100000001b3ull;
		}
		return hash;
	}

	// How often the table was skipped with this call, 0 for a table that is not known.
	uint64_t Skip(uint64_t address, uint32_t count, uint64_t hash) {
		for (auto& entry: m_entries) {
			if (entry.count != 0 && entry.address == address && entry.count == count && entry.hash == hash) {
				return ++entry.skips;
			}
		}
		return 0;
	}

	void Add(uint64_t address, uint32_t count, uint64_t hash) {
		for (auto& entry: m_entries) {
			if (entry.count != 0 && entry.address == address && entry.count == count) {
				entry = {address, hash, 0, count};
				return;
			}
		}
		m_entries[m_next] = {address, hash, 0, count};
		m_next            = (m_next + 1) % Capacity;
	}

private:
	struct Entry {
		uint64_t address = 0;
		uint64_t hash    = 0;
		uint64_t skips   = 0;
		uint32_t count   = 0;
	};
	std::array<Entry, Capacity> m_entries {};
	size_t                      m_next = 0;
};

} // namespace Libs::Graphics

#endif /* EMULATOR_SRC_GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_DAMAGEDTABLES_H_ */
