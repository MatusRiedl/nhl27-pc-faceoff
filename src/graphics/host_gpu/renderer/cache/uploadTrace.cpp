#include "graphics/host_gpu/renderer/cache/uploadTrace.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace Libs::Graphics::UploadTrace {

namespace {

struct Total {
	Upload   last {};
	uint64_t bytes  = 0;
	uint32_t count  = 0;
	uint32_t buffer = 0;
	uint32_t cpu    = 0;
	uint32_t remade = 0;
};

std::mutex                            g_mutex;
std::unordered_map<uint64_t, Total>   g_totals;
std::unordered_map<uint64_t, uint64_t> g_images; // key -> the host image of the last upload
std::chrono::steady_clock::time_point g_start {};

// KYTY_UPLOAD_TRACE=2 prints up to 400 images per window, small ones (letter sheets) included.
size_t Rows() {
	static const size_t rows = [] {
		const char* v = std::getenv("KYTY_UPLOAD_TRACE");
		return v != nullptr && v[0] == '2' ? size_t {400} : size_t {30};
	}();
	return rows;
}

void Print(double seconds) {
	std::vector<const Total*> rows;
	uint64_t                  bytes = 0;
	uint64_t                  count = 0;
	for (const auto& [key, total]: g_totals) {
		rows.push_back(&total);
		bytes += total.bytes;
		count += total.count;
	}
	std::sort(rows.begin(), rows.end(), [](const Total* a, const Total* b) { return a->bytes > b->bytes; });
	std::printf("NHL27UPLOAD win=%.2f images=%zu uploads=%llu mb=%.1f\n", seconds, rows.size(),
	            static_cast<unsigned long long>(count), static_cast<double>(bytes) / 1048576.0);
	for (size_t i = 0; i < rows.size() && i < Rows(); i++) {
		const auto& t = *rows[i];
		std::printf("NHL27UPLOAD   addr=0x%llx %ux%u lv=%u la=%u fmt=%u bind=%u n=%u mb=%.1f buffer=%u cpu=%u remade=%u by=%c size=%llu writer=%llu\n",
		            static_cast<unsigned long long>(t.last.address), t.last.width, t.last.height, t.last.levels,
		            t.last.layers, t.last.format, t.last.binding, t.count, static_cast<double>(t.bytes) / 1048576.0,
		            t.buffer, t.cpu, t.remade, t.last.by, static_cast<unsigned long long>(t.last.bytes),
		            static_cast<unsigned long long>(t.last.writer_size));
	}
	std::fflush(stdout);
}

// KYTY_UPLOAD_TRACE=3 also prints a line when a full-size picture is loaded from game memory in a way not seen in the last
// second (address, size, format, reason): a finished 3D picture loaded again after the game reused its memory shows as
// tiled noise. The same pictures come every frame, so each repeat is only counted.
bool EachLarge() {
	static const bool each = [] {
		const char* v = std::getenv("KYTY_UPLOAD_TRACE");
		return v != nullptr && v[0] == '3';
	}();
	return each;
}

} // namespace

bool Enabled() {
	static const bool enabled = [] {
		const char* v = std::getenv("KYTY_UPLOAD_TRACE");
		return v != nullptr && v[0] >= '1' && v[0] <= '3';
	}();
	return enabled;
}

void Note(const Upload& upload) {
	const auto      now = std::chrono::steady_clock::now();
	std::lock_guard lock(g_mutex);
	if (g_start == std::chrono::steady_clock::time_point {}) {
		g_start = now;
	}
	struct Seen {
		std::chrono::steady_clock::time_point last {};
		uint32_t                              count = 0;
	};
	static std::unordered_map<uint64_t, Seen> seen;
	if (EachLarge() && upload.width >= 1280 && upload.height >= 700) {
		const auto kind = (upload.address >> 12u) ^ (static_cast<uint64_t>(upload.width) << 36u) ^
		                  (static_cast<uint64_t>(upload.format) << 50u) ^ (static_cast<uint64_t>(upload.by) << 57u) ^
		                  (upload.cpu_dirty ? uint64_t {1} << 35u : 0u) ^ (upload.buffer_modified ? uint64_t {1} << 34u : 0u);
		auto&      entry  = seen[kind];
		const bool repeat = entry.count != 0 && now - entry.last < std::chrono::seconds(1);
		entry.last        = now;
		entry.count++;
		if (!repeat) {
			const auto wall = std::chrono::system_clock::now().time_since_epoch();
			std::printf("NHL27UPLOADBIG ms=%lld seen=%u addr=0x%llx %ux%u fmt=%u bind=%u buffer=%u cpu=%u by=%c size=%llu writer=%llu\n",
			            static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(wall).count()), entry.count,
			            static_cast<unsigned long long>(upload.address), upload.width, upload.height, upload.format,
			            upload.binding, upload.buffer_modified ? 1u : 0u, upload.cpu_dirty ? 1u : 0u, upload.by,
			            static_cast<unsigned long long>(upload.bytes), static_cast<unsigned long long>(upload.writer_size));
			std::fflush(stdout);
		}
	}
	// Two images can share an address with another size or format.
	const auto key = upload.address ^ (static_cast<uint64_t>(upload.width) << 40u) ^
	                 (static_cast<uint64_t>(upload.height) << 52u) ^ (static_cast<uint64_t>(upload.format) << 32u) ^ (static_cast<uint64_t>(upload.by) << 24u);
	auto&      total = g_totals[key];
	total.last       = upload;
	total.bytes += upload.bytes;
	total.count++;
	total.buffer += upload.buffer_modified ? 1u : 0u;
	total.cpu += upload.cpu_dirty ? 1u : 0u;
	auto& image = g_images[key];
	total.remade += image != 0 && image != upload.image ? 1u : 0u;
	image = upload.image;
	const double seconds = std::chrono::duration<double>(now - g_start).count();
	if (seconds >= 5.0) {
		Print(seconds);
		g_totals.clear();
		g_start = now;
	}
}

} // namespace Libs::Graphics::UploadTrace
