#include "common/failedFiles.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace Common::FailedFiles {

namespace {

constexpr size_t PATH_MAX_CHARS = 200;
constexpr size_t API_MAX_CHARS  = 16;

struct Entry {
	uint64_t                         order = 0; // 0: free
	uint64_t                         count = 0;
	int                              result = 0;
	std::array<char, API_MAX_CHARS>  api {};
	std::array<char, PATH_MAX_CHARS> path {};
};

std::mutex                  g_mutex;
std::array<Entry, CAPACITY> g_entries;
uint64_t                    g_order = 0;
uint64_t                    g_total = 0;

// A long path keeps its end: the file name says more than the first folders.
// A host path (with a drive letter) keeps only its file name.
void CopyPath(const char* path, std::array<char, PATH_MAX_CHARS>* out) {
	out->fill(0);
	if (std::strchr(path, ':') != nullptr) {
		for (const char* c = path; *c != 0; c++) {
			if (*c == '\\' || *c == '/') {
				path = c + 1;
			}
		}
	}
	const size_t length = std::strlen(path);
	const size_t skip   = length > PATH_MAX_CHARS - 1 ? length - (PATH_MAX_CHARS - 1) : 0;
	std::memcpy(out->data(), path + skip, length - skip);
	for (auto& c: *out) {
		if (c != 0 && static_cast<unsigned char>(c) < 0x20) {
			c = '?';
		}
	}
}

} // namespace

void Record(const char* api, const char* guest_path, int result) {
	if (api == nullptr || guest_path == nullptr || guest_path[0] == 0) {
		return;
	}
	std::array<char, PATH_MAX_CHARS> path {};
	CopyPath(guest_path, &path);

	std::lock_guard lock(g_mutex);
	g_total++;
	Entry* slot = &g_entries[0];
	for (auto& entry: g_entries) {
		if (entry.order != 0 && entry.result == result && entry.path == path &&
		    std::strncmp(entry.api.data(), api, API_MAX_CHARS - 1) == 0) {
			entry.count++;
			entry.order = ++g_order;
			return;
		}
		if (entry.order < slot->order) {
			slot = &entry;
		}
	}
	slot->order  = ++g_order;
	slot->count  = 1;
	slot->result = result;
	slot->api.fill(0);
	std::strncpy(slot->api.data(), api, API_MAX_CHARS - 1);
	slot->path = path;
}

std::string Text() {
	std::unique_lock lock(g_mutex, std::try_to_lock);
	if (!lock.owns_lock()) {
		return "--- Game files that failed (list busy) ---\n";
	}
	std::array<const Entry*, CAPACITY> sorted {};
	size_t                             count = 0;
	for (const auto& entry: g_entries) {
		if (entry.order != 0) {
			sorted[count++] = &entry;
		}
	}
	if (count == 0) {
		return {};
	}
	std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(count),
	          [](const Entry* a, const Entry* b) { return a->order < b->order; });

	char line[PATH_MAX_CHARS + 96];
	std::snprintf(line, sizeof(line), "--- Game files that failed (last %zu of %llu, newest last) ---\n", count,
	              static_cast<unsigned long long>(g_total));
	std::string text = line;
	for (size_t i = 0; i < count; i++) {
		const Entry& e = *sorted[i];
		std::snprintf(line, sizeof(line), "NHL27FILE %s 0x%08x x%llu %s\n", e.api.data(),
		              static_cast<unsigned>(e.result), static_cast<unsigned long long>(e.count), e.path.data());
		text += line;
	}
	return text;
}

void Print() {
	const auto text = Text();
	if (!text.empty()) {
		std::fwrite(text.data(), 1, text.size(), stdout);
		std::fflush(stdout);
	}
}

void Clear() {
	std::lock_guard lock(g_mutex);
	g_entries = {};
	g_order   = 0;
	g_total   = 0;
}

} // namespace Common::FailedFiles
