#ifndef KYTY_COMMON_PAKOVERLAY_H_
#define KYTY_COMMON_PAKOVERLAY_H_

// Read-only overlay for game folders stored as an "AMPRZPK1" pak set: ampr_zstd.index plus ampr_zstd-NNN.pak.
// The game folder keeps its directories, but the files live inside the paks as 256 KiB zstd chunks. Files that
// exist on disk win; the overlay only answers for the files the index lists. See pakOverlay.cpp for the format.

#include "common/file.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

namespace Common {

class PakFile {
public:
	~PakFile();

	[[nodiscard]] uint64_t Size() const;
	[[nodiscard]] uint64_t Tell() const;
	bool                   Seek(uint64_t offset);
	void                   Read(void* data, uint32_t size, uint32_t* bytes_read);

	KYTY_CLASS_NO_COPY(PakFile);

private:
	struct Private;
	explicit PakFile(std::unique_ptr<Private> p);
	std::unique_ptr<Private> m_p;

	friend class PakOverlay;
};

class PakOverlay {
public:
	// Loads the index found in game_root, if any. Returns true when the overlay is active.
	// KYTY_PAK_OVERLAY=0 turns it off.
	static bool Init(const std::filesystem::path& game_root);
	[[nodiscard]] static bool Active();

	// host_path is a path under the game root. A file in the paks gives {true, size}; a directory that only exists
	// through the paks gives {false, 0}.
	[[nodiscard]] static std::optional<File::Info>     GetInfo(const std::filesystem::path& host_path);
	[[nodiscard]] static std::vector<File::DirEntry>   GetDirEntries(const std::filesystem::path& host_dir);
	[[nodiscard]] static std::unique_ptr<PakFile>      Open(const std::filesystem::path& host_path);
	// The host file whose timestamps stand in for a file that exists only in the paks.
	[[nodiscard]] static std::optional<std::filesystem::path> TimestampSource(const std::filesystem::path& host_path);
};

} // namespace Common

#endif /* KYTY_COMMON_PAKOVERLAY_H_ */
