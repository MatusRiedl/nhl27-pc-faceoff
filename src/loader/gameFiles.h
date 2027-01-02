#ifndef EMULATOR_SRC_LOADER_GAMEFILES_H_
#define EMULATOR_SRC_LOADER_GAMEFILES_H_

#include <array>
#include <string>
#include <string_view>
#include <vector>

namespace Loader {

// Files without which NHL 27 (PPSA34063) never got past its first seconds in 37 crash reports: without libc.prx it
// crashed 2 to 4 s after the start (16 reports), without the two main files of Data it ended itself (20), without the
// first data archive it crashed while it loaded (2). The game looks in Patch too, so a file with an or_path counts as
// missing only when neither folder has it. Data/layout.toc has none: with only the one in Patch the game crashed while
// it loaded (report 404). Scripts/BootIni/MemoryInit.ini was not there in 54 reports, which all ended in the first
// seconds, and a full copy without only that file crashed at once. No other file belongs here without such proof: a wrong entry would stop a game that works.
struct GameFile {
	std::string_view path;
	std::string_view or_path; // empty: no other place
};

inline constexpr std::array<GameFile, 5> NHL27_FILES {{
    {"sce_module/libc.prx", ""},
    {"Scripts/BootIni/MemoryInit.ini", ""},
    {"Data/layout.toc", ""},
    {"Data/initfs_Ps5", "Patch/initfs_Ps5"},
    {"Data/Ps5/superbundlelayout/nhl_installpackage_00/cas_01.cas",
     "Patch/Ps5/superbundlelayout/nhl_installpackage_00/cas_01.cas"},
}};

// exists(path): whether the game folder has the file, not empty and readable (path relative to it).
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

// The same from a game log: the files the game itself looked for and did not find ("NHL27FILE apr 0x80020002 x1
// /app0/Data/layout.toc"). A complete game never has such a line for them. For the watcher of the crash reports, in
// case the game ran without the check before the start.
[[nodiscard]] inline std::vector<std::string_view> MissingGameFilesInLog(std::string_view log) {
	return MissingGameFiles([log](std::string_view path) {
		const std::string name = " /app0/" + std::string(path);
		for (size_t at = log.find(name); at != std::string_view::npos; at = log.find(name, at + 1)) {
			const size_t start = log.rfind('\n', at) == std::string_view::npos ? 0 : log.rfind('\n', at) + 1;
			const size_t end   = at + name.size();
			if ((end == log.size() || log[end] == '\n' || log[end] == '\r') &&
			    log.substr(start, at - start).starts_with("NHL27FILE ") &&
			    log.substr(start, at - start).find(" 0x80020002 ") != std::string_view::npos) {
				return false;
			}
		}
		return true;
	});
}

} // namespace Loader

#endif
