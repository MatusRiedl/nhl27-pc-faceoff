// Read-only overlay for the "AMPRZPK1" pak sets (ampr_zstd.index + ampr_zstd-NNN.pak).
//
// Format (all little-endian), worked out from a game dump and checked against every pak byte:
//
//   ampr_zstd.index
//     0x00  char[8]  "AMPRZPK1"
//     0x08  u32      version (1)
//     0x0c  u32      header size (0x80)
//     0x14  u32      pak count
//     0x28  u64      file count
//     0x30  u64      chunk count
//     0x38  u64      offset of the file table   (32 bytes per file, sorted by hash)
//     0x40  u64      offset of the chunk table  (8 bytes per chunk, in file order)
//     0x48  u64      offset of the pak size table
//     file entry:  u64 FNV-1a-64 of the path relative to /app0 ("Data/Ps5/..."), u64 size, u32 first chunk,
//                  u32 + u64 (unused here)
//     chunk entry: bit 62 = zstd compressed, bits 44..61 = stored size - 1, bits 32..43 = pak number,
//                  bits 0..31 = offset in that pak
//   ampr_zstd-NNN.pak: a 0x40 byte "AMPRZDT1" header, then the chunks back to back.
//
// A chunk holds 256 KiB of the file; the last chunk of a file may be shorter (stored raw) or padded.
//
// ampr_emu.index ("AMPRIDX3") lists the paths (name offset/length, size per entry); it is only used for
// directory listings, since the file table is keyed by hash.

#include "common/pakOverlay.h"

#include "common/stringUtils.h"

#include <zstd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <list>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace Common {

namespace {

constexpr uint32_t ChunkSize      = 0x40000;
constexpr size_t   CacheCapacity  = 192; // chunks, 48 MiB

struct FileEntry {
	uint64_t size;
	uint32_t first_chunk;
};

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
using PakHandle                   = HANDLE;
const PakHandle      InvalidPak   = INVALID_HANDLE_VALUE;
#else
using PakHandle                   = int;
constexpr PakHandle  InvalidPak   = -1;
#endif

struct CacheNode {
	uint64_t                              chunk;
	std::shared_ptr<std::vector<uint8_t>> data;
};

struct State {
	bool                    active = false;
	std::filesystem::path   index_path;
	std::string             root_key; // lower-case generic path of the game root, no trailing '/'
	std::vector<uint8_t>    index;
	uint64_t                chunk_table = 0;
	uint64_t                chunk_count = 0;
	std::unordered_map<uint64_t, FileEntry>             files;
	std::map<std::string, std::map<std::string, bool>>  dirs; // relative dir -> name -> is_file
	std::vector<PakHandle>  paks;

	std::mutex                                                cache_mutex;
	std::list<CacheNode>                                      lru;
	std::unordered_map<uint64_t, std::list<CacheNode>::iterator> cache_map;
};

State& S() {
	static State state;
	return state;
}

uint64_t Fnv1a64(const std::string& s) {
	uint64_t h = 14695981039346656037ull;
	for (const unsigned char c: s) {
		h ^= c;
		h *= 1099511628211ull;
	}
	return h;
}

template <typename T>
T Load(const std::vector<uint8_t>& data, uint64_t offset) {
	T value {};
	std::memcpy(&value, data.data() + offset, sizeof(T));
	return value;
}

bool ReadWholeFile(const std::filesystem::path& path, std::vector<uint8_t>* out) {
	std::ifstream f(path, std::ios::binary | std::ios::ate);
	if (!f) {
		return false;
	}
	const auto size = static_cast<uint64_t>(f.tellg());
	out->resize(size);
	f.seekg(0);
	f.read(reinterpret_cast<char*>(out->data()), static_cast<std::streamsize>(size));
	return static_cast<bool>(f);
}

PakHandle OpenPak(const std::filesystem::path& path) {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	return CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
	                   FILE_FLAG_RANDOM_ACCESS, nullptr);
#else
	return ::open(path.c_str(), O_RDONLY);
#endif
}

bool PRead(PakHandle h, void* dst, uint64_t size, uint64_t offset) {
	auto* p = static_cast<uint8_t*>(dst);
	while (size != 0) {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		const DWORD want = static_cast<DWORD>(std::min<uint64_t>(size, 0x40000000u));
		OVERLAPPED  ov {};
		ov.Offset     = static_cast<DWORD>(offset & 0xffffffffu);
		ov.OffsetHigh = static_cast<DWORD>(offset >> 32u);
		DWORD got     = 0;
		if (ReadFile(h, p, want, &got, &ov) == 0 || got == 0) {
			return false;
		}
#else
		const auto got = ::pread(h, p, static_cast<size_t>(std::min<uint64_t>(size, 0x40000000u)),
		                         static_cast<off_t>(offset));
		if (got <= 0) {
			return false;
		}
#endif
		p += got;
		offset += static_cast<uint64_t>(got);
		size -= static_cast<uint64_t>(got);
	}
	return true;
}

// The path below the game root ("Data/Ps5/x.toc"), or nothing when host_path is outside it.
std::optional<std::string> Relative(const std::filesystem::path& host_path) {
	const auto& root = S().root_key;
	auto        s    = PathToGenericString(host_path);
	while (s.size() > 1 && s.back() == '/') {
		s.pop_back();
	}
	if (s.size() < root.size()) {
		return std::nullopt;
	}
	for (size_t i = 0; i < root.size(); i++) {
		auto c = static_cast<unsigned char>(s[i]);
		if (c >= 'A' && c <= 'Z') {
			c = static_cast<unsigned char>(c - 'A' + 'a');
		}
		if (static_cast<char>(c) != root[i]) {
			return std::nullopt;
		}
	}
	if (s.size() == root.size()) {
		return std::string();
	}
	if (s[root.size()] != '/') {
		return std::nullopt;
	}
	return s.substr(root.size() + 1);
}

void AddDirEntries(State& s, const std::string& rel) {
	size_t start = 0;
	std::string dir;
	while (start < rel.size()) {
		const auto slash   = rel.find('/', start);
		const bool is_file = slash == std::string::npos;
		const auto name    = rel.substr(start, is_file ? std::string::npos : slash - start);
		s.dirs[dir][name]  = is_file;
		if (is_file) {
			break;
		}
		dir   = rel.substr(0, slash);
		start = slash + 1;
	}
}

// Decodes one chunk into dst (ChunkSize bytes). *valid is how many bytes of it are data.
bool DecodeChunk(uint64_t index, uint8_t* dst, uint32_t* valid) {
	auto& s = S();
	if (index >= s.chunk_count) {
		return false;
	}
	const auto word       = Load<uint64_t>(s.index, s.chunk_table + index * 8);
	const bool compressed = ((word >> 62u) & 1u) != 0;
	const auto stored     = static_cast<uint32_t>(((word >> 44u) & 0x3ffffu) + 1u);
	const auto pak        = static_cast<size_t>((word >> 32u) & 0xfffu);
	const auto offset     = word & 0xffffffffull;
	if (pak >= s.paks.size() || s.paks[pak] == InvalidPak) {
		return false;
	}
	if (!compressed) {
		if (!PRead(s.paks[pak], dst, stored, offset)) {
			return false;
		}
		*valid = stored;
		return true;
	}
	thread_local std::vector<uint8_t> stored_data;
	stored_data.resize(stored);
	if (!PRead(s.paks[pak], stored_data.data(), stored, offset)) {
		return false;
	}
	const auto result = ZSTD_decompress(dst, ChunkSize, stored_data.data(), stored);
	if (ZSTD_isError(result) != 0) {
		return false;
	}
	*valid = static_cast<uint32_t>(result);
	return true;
}

std::shared_ptr<std::vector<uint8_t>> GetChunk(uint64_t index) {
	auto& s = S();
	{
		std::lock_guard lock(s.cache_mutex);
		if (const auto it = s.cache_map.find(index); it != s.cache_map.end()) {
			s.lru.splice(s.lru.begin(), s.lru, it->second);
			return it->second->data;
		}
	}
	auto     data  = std::make_shared<std::vector<uint8_t>>(ChunkSize);
	uint32_t valid = 0;
	if (!DecodeChunk(index, data->data(), &valid)) {
		return nullptr;
	}
	data->resize(valid);
	std::lock_guard lock(s.cache_mutex);
	if (const auto it = s.cache_map.find(index); it != s.cache_map.end()) {
		return it->second->data;
	}
	s.lru.push_front({index, data});
	s.cache_map[index] = s.lru.begin();
	while (s.lru.size() > CacheCapacity) {
		s.cache_map.erase(s.lru.back().chunk);
		s.lru.pop_back();
	}
	return data;
}

} // namespace

struct PakFile::Private {
	FileEntry entry {};
	uint64_t  pos = 0;
};

PakFile::PakFile(std::unique_ptr<Private> p): m_p(std::move(p)) {}

PakFile::~PakFile() = default;

uint64_t PakFile::Size() const {
	return m_p->entry.size;
}

uint64_t PakFile::Tell() const {
	return m_p->pos;
}

bool PakFile::Seek(uint64_t offset) {
	m_p->pos = offset;
	return true;
}

void PakFile::Read(void* data, uint32_t size, uint32_t* bytes_read) {
	auto*    out   = static_cast<uint8_t*>(data);
	uint32_t total = 0;
	auto&    e     = m_p->entry;
	while (size != 0 && m_p->pos < e.size) {
		const uint64_t chunk_index = e.first_chunk + m_p->pos / ChunkSize;
		const auto     in_chunk    = static_cast<uint32_t>(m_p->pos % ChunkSize);
		const auto     available   = static_cast<uint32_t>(std::min<uint64_t>(ChunkSize - in_chunk, e.size - m_p->pos));
		const auto     take        = std::min(available, size);
		if (in_chunk == 0 && take == ChunkSize) {
			// A whole chunk straight into the caller's buffer.
			uint32_t valid = 0;
			if (!DecodeChunk(chunk_index, out, &valid) || valid < take) {
				break;
			}
		} else {
			const auto chunk = GetChunk(chunk_index);
			if (chunk == nullptr || chunk->size() < in_chunk + take) {
				break;
			}
			std::memcpy(out, chunk->data() + in_chunk, take);
		}
		out += take;
		total += take;
		size -= take;
		m_p->pos += take;
	}
	if (bytes_read != nullptr) {
		*bytes_read = total;
	}
}

bool PakOverlay::Init(const std::filesystem::path& game_root) {
	auto& s = S();
	if (s.active) {
		return true;
	}
	if (const char* env = std::getenv("KYTY_PAK_OVERLAY"); env != nullptr && env[0] == '0') {
		return false;
	}
	const auto index_path = game_root / "ampr_zstd.index";
	std::error_code error;
	if (!std::filesystem::is_regular_file(index_path, error)) {
		return false;
	}
	std::vector<uint8_t> index;
	if (!ReadWholeFile(index_path, &index) || index.size() < 0x80 || std::memcmp(index.data(), "AMPRZPK1", 8) != 0) {
		std::printf("NHL27PAK: %s is not an AMPRZPK1 index\n", PathToString(index_path).c_str());
		return false;
	}
	const auto pak_count    = Load<uint32_t>(index, 0x14);
	const auto file_count   = Load<uint64_t>(index, 0x28);
	const auto chunk_count  = Load<uint64_t>(index, 0x30);
	const auto file_table   = Load<uint64_t>(index, 0x38);
	const auto chunk_table  = Load<uint64_t>(index, 0x40);
	const auto index_size   = static_cast<uint64_t>(index.size());
	if (pak_count == 0 || pak_count > 256 || file_table > index_size || chunk_table > index_size ||
	    file_count > (index_size - file_table) / 32 || chunk_count > (index_size - chunk_table) / 8) {
		std::printf("NHL27PAK: the index in %s has bad table offsets\n", PathToString(index_path).c_str());
		return false;
	}

	s.files.reserve(file_count);
	for (uint64_t i = 0; i < file_count; i++) {
		const auto base = file_table + i * 32;
		s.files[Load<uint64_t>(index, base)] = {Load<uint64_t>(index, base + 8), Load<uint32_t>(index, base + 16)};
	}

	uint32_t missing = 0;
	for (uint32_t p = 0; p < pak_count; p++) {
		char name[32];
		std::snprintf(name, sizeof(name), "ampr_zstd-%03u.pak", p);
		const auto handle = OpenPak(game_root / name);
		if (handle == InvalidPak) {
			std::printf("NHL27PAK: cannot open %s\n", name);
			missing++;
		}
		s.paks.push_back(handle);
	}

	// Directory listings come from the path list of the companion index.
	std::vector<uint8_t> names;
	if (ReadWholeFile(game_root / "ampr_emu.index", &names) && names.size() >= 0x30 &&
	    std::memcmp(names.data(), "AMPRIDX3", 8) == 0) {
		const auto entry_size = Load<uint32_t>(names, 0x0c);
		const auto count      = Load<uint64_t>(names, 0x10);
		const auto text_start = 0x30 + count * entry_size;
		if (entry_size >= 8 && count <= (names.size() - 0x30) / entry_size && text_start <= names.size()) {
			for (uint64_t i = 0; i < count; i++) {
				const auto base = 0x30 + i * entry_size;
				const auto off  = Load<uint32_t>(names, base);
				const auto len  = Load<uint32_t>(names, base + 4);
				if (text_start + off + len > names.size()) {
					continue;
				}
				std::string path(reinterpret_cast<const char*>(names.data()) + text_start + off, len);
				if (path.rfind("/app0/", 0) != 0) {
					continue;
				}
				path.erase(0, 6);
				if (s.files.count(Fnv1a64(path)) != 0) {
					AddDirEntries(s, path);
				}
			}
		}
	}

	auto root = PathToGenericString(game_root);
	while (root.size() > 1 && root.back() == '/') {
		root.pop_back();
	}
	for (auto& c: root) {
		if (c >= 'A' && c <= 'Z') {
			c = static_cast<char>(c - 'A' + 'a');
		}
	}
	s.root_key    = std::move(root);
	s.index_path  = index_path;
	s.chunk_table = chunk_table;
	s.chunk_count = chunk_count;
	s.index       = std::move(index);
	s.active      = true;
	std::printf("NHL27PAK: overlay active: %zu files, %llu chunks, %u paks (%u missing), %zu listed directories, %s\n",
	            s.files.size(), static_cast<unsigned long long>(chunk_count), pak_count, missing, s.dirs.size(),
	            PathToString(index_path).c_str());
	std::fflush(stdout);
	return true;
}

bool PakOverlay::Active() {
	return S().active;
}

std::optional<File::Info> PakOverlay::GetInfo(const std::filesystem::path& host_path) {
	auto& s = S();
	if (!s.active) {
		return std::nullopt;
	}
	const auto rel = Relative(host_path);
	if (!rel || rel->empty()) {
		return std::nullopt;
	}
	if (const auto it = s.files.find(Fnv1a64(*rel)); it != s.files.end()) {
		return File::Info {true, it->second.size};
	}
	if (s.dirs.count(*rel) != 0) {
		return File::Info {false, 0};
	}
	return std::nullopt;
}

std::vector<File::DirEntry> PakOverlay::GetDirEntries(const std::filesystem::path& host_dir) {
	std::vector<File::DirEntry> result;
	auto&                       s = S();
	if (!s.active) {
		return result;
	}
	const auto rel = Relative(host_dir);
	if (!rel) {
		return result;
	}
	if (const auto it = s.dirs.find(*rel); it != s.dirs.end()) {
		for (const auto& [name, is_file]: it->second) {
			result.push_back({name, is_file});
		}
	}
	return result;
}

std::unique_ptr<PakFile> PakOverlay::Open(const std::filesystem::path& host_path) {
	auto& s = S();
	if (!s.active) {
		return nullptr;
	}
	const auto rel = Relative(host_path);
	if (!rel || rel->empty()) {
		return nullptr;
	}
	const auto it = s.files.find(Fnv1a64(*rel));
	if (it == s.files.end()) {
		return nullptr;
	}
	auto p   = std::make_unique<PakFile::Private>();
	p->entry = it->second;
	return std::unique_ptr<PakFile>(new PakFile(std::move(p)));
}

std::optional<std::filesystem::path> PakOverlay::TimestampSource(const std::filesystem::path& host_path) {
	if (GetInfo(host_path)) {
		return S().index_path;
	}
	return std::nullopt;
}

} // namespace Common
