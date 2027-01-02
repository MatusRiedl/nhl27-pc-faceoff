#ifndef KYTY_COMMON_NHLHEADLIST_H_
#define KYTY_COMMON_NHLHEADLIST_H_

// NHL 27 (PPSA34063 v01.003.001): the full list of heads for the player editor of Franchise Mode. See nhlHeadList.cpp.

#include <cstdint>
#include <filesystem>

namespace Common::NhlHeadList {

// Turns the list on. Call it before the game opens its files.
void Enable();

// Is this the game file with the editor's menu? Always false while the list is off.
[[nodiscard]] bool IsMenuFile(const std::filesystem::path& host_path);

// `data` was just read from the menu file at `offset`: puts the changed menu into it where the two overlap.
void PatchRead(const std::filesystem::path& host_path, uint64_t offset, void* data, uint32_t size);

} // namespace Common::NhlHeadList

#endif /* KYTY_COMMON_NHLHEADLIST_H_ */
