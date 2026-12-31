#ifndef EMULATOR_SRC_LOADER_GAMEFILES_H_
#define EMULATOR_SRC_LOADER_GAMEFILES_H_

#include <array>
#include <string_view>
#include <vector>

namespace Loader {

// Files without which NHL 27 (PPSA34063) never got past its first seconds in 37 crash reports: without libc.prx it
// crashed 2 to 4 s after the start (16 reports), without the two main files of Data it ended itself (20), without the
// first data archive it crashed while it loaded (1). The game looks in Patch too, so a file counts as missing only when
// neither folder has it. No other file belongs here without such proof: a wrong entry would stop a game that works.
struct GameFile {
	std::string_view path;
	std::string_view or_path; // empty: no other place
};

inline constexpr std::array<GameFile, 4> NHL27_FILES {{
    {"sce_module/libc.prx", ""},
    {"Data/layout.toc", "Patch/layout.toc"},
    {"Data/initfs_Ps5", "Patch/initfs_Ps5"},
    {"Data/Ps5/superbundlelayout/nhl_installpackage_00/cas_01.cas",
     "Patch/Ps5/superbundlelayout/nhl_installpackage_00/cas_01.cas"},
}};

// exists(path): whether the game folder has the file (path relative to it).
template <class Exists>
[[nodiscard]] std::vector<std::string_view> MissingGameFiles(Exists&& exists) {
	std::vector<std::string_view> missing;
	for (const auto& file: NHL27_FILES) {
		if (!exists(file.path) && (file.or_path.empty() || !exists(file.or_path))) {
			missing.push_back(file.path);
		}
	}
	return missing;
}

} // namespace Loader

#endif
