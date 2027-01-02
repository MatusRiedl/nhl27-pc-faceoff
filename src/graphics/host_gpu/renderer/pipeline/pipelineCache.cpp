#include "graphics/guest_gpu/stageStats.h"
#include "graphics/host_gpu/renderer/image/textureCommon.h"
#include "graphics/host_gpu/renderer/nhl27Wide.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/pageWriteSeq.h"

#include "common/assert.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/experiments.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/runtimeFlags.h"
#include "common/startClock.h"
#include "common/threads.h"
#include "graphics/guest_gpu/gpu_format.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/colorRenderTarget.h"
#include "graphics/host_gpu/renderer/debug.h"
#include "graphics/host_gpu/renderer/frameBreakdown.h"
#include "graphics/host_gpu/renderer/depthRenderTarget.h"
#include "graphics/host_gpu/renderer/image/imageView.h"
#include "graphics/host_gpu/renderer/pipeline/blendMapping.h"
#include "graphics/host_gpu/renderer/pipeline/compileQueue.h"
#include "graphics/host_gpu/renderer/pipeline/resourceMemo.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineRecord.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineStore.h"
#include "graphics/host_gpu/renderer/pipeline/programStore.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/backend/spirv/spirvHalfLanes.h"
#include "graphics/shader/shaderCompiler.h"
#include "kernel/memory.h"
#include "kytyGitVersion.h"
#include "loader/systemContent.h"

#include <xmmintrin.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cctype>
#include <chrono>
#include <condition_variable>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fmt/format.h>
#include <fstream>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <spirv-tools/libspirv.hpp>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>
#include <xxhash.h>

namespace Libs::Graphics {

namespace {

// How long after a driver-cache write a new pipeline may write it again from the thread that made it (draw or
// compute). That write (about 330 MB: get the data, hash it, write and flush the file) ran inside a frame and took
// 180-320 ms on a fast disk (2026-11-24 logs: C2, GT3, B5b). The save thread writes new pipelines every 60 s and
// Save() writes at exit, so this interval is one year: the frame never writes the cache. Only the value changes,
// not the code that uses it, so the PGO profile still matches.
constexpr auto DriverCacheSaveInterval = std::chrono::minutes {60 * 24 * 365};

uint8_t RemapSourceAlphaFactor(uint8_t factor) {
	switch (static_cast<Prospero::BlendFactor>(factor)) {
		case Prospero::BlendFactor::kSrcAlpha:
			return static_cast<uint8_t>(Prospero::BlendFactor::kSrc1Alpha);
		case Prospero::BlendFactor::kOneMinusSrcAlpha:
			return static_cast<uint8_t>(Prospero::BlendFactor::kOneMinusSrc1Alpha);
		default: return factor;
	}
}

vk::PolygonMode ResolvePolygonMode(const HW::ModeControl& mode, bool cull_front, bool cull_back) {
	// CxPrimitiveSetup::PolygonMode disables both per-face modes when it is zero.
	if (mode.poly_mode == 0) {
		return vk::PolygonMode::eFill;
	}
	EXIT_NOT_IMPLEMENTED(mode.poly_mode != 1);
	if (cull_front && cull_back) {
		return vk::PolygonMode::eFill;
	}
	if (!cull_front && !cull_back && mode.polymode_front_ptype != mode.polymode_back_ptype) {
		EXIT("Pipeline: different polygon modes for two visible faces are unsupported\n");
	}
	// Vulkan has one polygon mode. A culled face does not constrain that mode.
	const auto polygon_mode = cull_front ? mode.polymode_back_ptype : mode.polymode_front_ptype;
	switch (polygon_mode) {
		case 0: return vk::PolygonMode::ePoint;
		case 1: return vk::PolygonMode::eLine;
		case 2: return vk::PolygonMode::eFill;
		default: EXIT("Pipeline: invalid polygon mode %u\n", polygon_mode);
	}
}

std::string DriverCacheSignature(const vk::PhysicalDeviceProperties& properties) {
	constexpr char hex[] = "0123456789abcdef";
	std::string    uuid(VK_UUID_SIZE * 2, '0');
	for (size_t i = 0; i < VK_UUID_SIZE; i++) {
		uuid[i * 2]     = hex[properties.pipelineCacheUUID[i] >> 4u];
		uuid[i * 2 + 1] = hex[properties.pipelineCacheUUID[i] & 0xfu];
	}
	// The driver validates the data by pipelineCacheUUID and looks pipelines up by content, so
	// data from another emulator build is safe to reuse.
	return fmt::format("KytyPC2:{:08x}:{:08x}:{:08x}:{}\n", properties.vendorID,
	                   properties.deviceID, properties.driverVersion, uuid);
}

std::string PipelineCacheTitleId() {
	std::string title_id;
	if ((!Loader::SystemContentParamSfoGetString("TITLE_ID", &title_id) || title_id.empty()) &&
	    (!Loader::SystemContentParamSfoGetString("CONTENT_ID", &title_id) || title_id.empty())) {
		return {};
	}
	if (!std::ranges::all_of(title_id, [](unsigned char c) {
		    return std::isalnum(c) != 0 || c == '-' || c == '_';
	    })) {
		return {};
	}
	return title_id;
}

template <typename... Args>
void PipelineCacheLog(fmt::format_string<Args...> format, Args&&... args) {
	auto message = fmt::format(format, std::forward<Args>(args)...);
	message += '\n';
	Log::WriteToConsoleAndLog(message);
}

// NHL27SRTREADCB (KYTY_PERF_STATS): calls, words and time of the shader resource-table read
// callbacks (strict = ReadShaderGuestMemory, ordinary = ReadShaderOrdinaryBacking), every 5 s.
// Compare with NHL27MATERIALIZE flat= to see how much of the table refresh is memory reads.
struct ShaderReadProbe {
	std::atomic<uint64_t> calls[2] {};
	std::atomic<uint64_t> words[2] {};
	std::atomic<uint64_t> ns[2] {};
	std::atomic<int64_t>  last_print_ms {0};
};
ShaderReadProbe g_shader_read_probe;

struct ShaderReadTimer {
	int                                   kind;
	size_t                                count;
	bool                                  active = FrameBreakdown::Enabled();
	std::chrono::steady_clock::time_point start {};
	ShaderReadTimer(int k, size_t n): kind(k), count(n) {
		if (active) start = std::chrono::steady_clock::now();
	}
	~ShaderReadTimer() {
		if (!active) return;
		const auto now = std::chrono::steady_clock::now();
		auto&      p   = g_shader_read_probe;
		p.calls[kind].fetch_add(1, std::memory_order_relaxed);
		p.words[kind].fetch_add(count, std::memory_order_relaxed);
		p.ns[kind].fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - start).count()),
		                     std::memory_order_relaxed);
		if ((p.calls[kind].load(std::memory_order_relaxed) & 4095u) != 0) return;
		const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
		const auto last   = p.last_print_ms.load(std::memory_order_relaxed);
		if (last == 0) {
			p.last_print_ms.store(now_ms, std::memory_order_relaxed);
			return;
		}
		if (now_ms - last < 5000) return;
		p.last_print_ms.store(now_ms, std::memory_order_relaxed);
		uint64_t c[2], w[2], t[2];
		for (int i = 0; i < 2; i++) {
			c[i] = p.calls[i].exchange(0, std::memory_order_relaxed);
			w[i] = p.words[i].exchange(0, std::memory_order_relaxed);
			t[i] = p.ns[i].exchange(0, std::memory_order_relaxed);
		}
		std::printf("NHL27SRTREADCB: window=%.1fs strict_calls=%llu strict_words=%llu strict_ms=%.1f "
		            "ordinary_calls=%llu ordinary_words=%llu ordinary_ms=%.1f\n",
		            static_cast<double>(now_ms - last) / 1000.0, static_cast<unsigned long long>(c[0]),
		            static_cast<unsigned long long>(w[0]), static_cast<double>(t[0]) / 1e6,
		            static_cast<unsigned long long>(c[1]), static_cast<unsigned long long>(w[1]),
		            static_cast<double>(t[1]) / 1e6);
		std::fflush(stdout);
	}
};

bool ReadShaderGuestMemory(void*, uint64_t address, std::span<uint32_t> values) {
	// Scalar and unformatted buffer dependencies use the same backing as native raw loads.
	// Image synchronization belongs to formatted buffer bindings, not these reads.
	ShaderReadTimer probe(0, values.size());
	if (FrameBreakdown::g_spec_collect != nullptr) FrameBreakdown::SpecCollectRead(address, values.size_bytes());
	// Experiment GpuConditionsBothPaths: a branch condition on GPU-written bytes is left undecided.
	if (ShaderRecompiler::IR::ConditionReadsNonBlocking()) {
		return !values.empty() && Libs::LibKernel::Memory::TryReadCleanBufferBacking(
		                              address, values.data(), values.size_bytes());
	}
	// KYTY_DBG_STRICT_READS=1: strict reads of GPU-written bytes (each waits for the GPU's writer):
	// the shader, the address and the words read, at most 400 lines (NHL27STRICT).
	static const bool strict_debug = std::getenv("KYTY_DBG_STRICT_READS") != nullptr;
	const bool        dirty        = strict_debug && !values.empty() &&
	                    Libs::LibKernel::Memory::HasGpuDirtyBytesShared(address, values.size_bytes());
	const bool read = !values.empty() &&
	                  Libs::LibKernel::Memory::TryReadBufferBacking(address, values.data(), values.size_bytes());
	if (dirty) {
		static std::atomic<uint32_t> lines {0};
		if (lines.fetch_add(1, std::memory_order_relaxed) < 400) {
			char words[96] {};
			int  at = 0;
			for (size_t i = 0; i < values.size() && i < 8 && at < 80; i++) {
				at += std::snprintf(words + at, sizeof(words) - at, " %08x", values[i]);
			}
			std::printf("NHL27STRICT: shader=%016llx addr=0x%016llx dwords=%zu ok=%d values:%s\n",
			            static_cast<unsigned long long>(Libs::LibKernel::Memory::ReadContext()),
			            static_cast<unsigned long long>(address), values.size(), read ? 1 : 0, words);
			std::fflush(stdout);
		}
	}
	return read;
}

bool ReadShaderOrdinaryBacking(void*, uint64_t address, std::span<uint32_t> values) {
	// Ordinary scalar loads previously dereferenced the protected guest mapping.
	// Read only the requested bytes through its alias, synchronizing actual GPU
	// writes rather than unrelated bytes sharing the protection page. Non-backed
	// pointers retain the original memcpy/fault behavior; strict reads still fail.
	ShaderReadTimer probe(1, values.size());
	if (FrameBreakdown::g_spec_collect != nullptr) FrameBreakdown::SpecCollectRead(address, values.size_bytes());
	if (!values.empty() && Libs::LibKernel::Memory::TryReadBufferBacking(
	        address, values.data(), values.size_bytes())) {
		return true;
	}
	std::memcpy(values.data(), reinterpret_cast<const void*>(address), values.size_bytes());
	return true;
}

bool PeekShaderCleanSpan(void*, uint64_t address, std::span<uint32_t> values) {
	// This capability declines dirty or unavailable ranges without synchronizing
	// them. The walker then performs its original ordered scalar reads.
	if (FrameBreakdown::g_spec_collect != nullptr) FrameBreakdown::SpecCollectRead(address, values.size_bytes());
	return !values.empty() && Libs::LibKernel::Memory::TryReadCleanBufferBacking(
	    address, values.data(), values.size_bytes());
}

bool ReadShaderNativeSpan(void*, uint64_t address, std::span<uint32_t> values) {
	if (!GuestGpu::IsGpuThread() || values.empty() ||
	    !GuestRange{address, values.size_bytes()}.Valid()) return false;
	// This completes the original ordinary native reads; it does not certify the
	// range clean. Protected GPU-owned bytes follow existing fault/readback handling.
	if (FrameBreakdown::g_spec_collect != nullptr) FrameBreakdown::SpecCollectRead(address, values.size_bytes());
	// After access begins, failures keep native fault behavior rather than returning false.
	std::memcpy(values.data(), reinterpret_cast<const void*>(address), values.size_bytes());
	return true;
}

template <bool strict, bool native = false>
bool CaptureShaderSpan(void* data, uint64_t address, std::span<uint32_t> values) {
	const auto reader = native ? ReadShaderNativeSpan : PeekShaderCleanSpan;
	if (!reader(nullptr, address, values)) return false;
	auto& record = *static_cast<PipelineRecord::Program*>(data);
	auto& reads = strict ? record.reads : record.raw_reads;
	for (size_t index = 0; index < values.size(); ++index) {
		reads.push_back({address + index * sizeof(uint32_t), values[index], 1u});
	}
	return true;
}


bool ReplayRecordedWords(void* data, uint64_t address, std::span<uint32_t> values, bool strict) {
    const auto& record = *static_cast<const PipelineRecord::Program*>(data);
    return PipelineRecord::ReplayWords(record, address, values, strict);
}
bool ReplayRawWords(void* data, uint64_t address, std::span<uint32_t> values) {
    return ReplayRecordedWords(data, address, values, false);
}
bool ReplayCleanWords(void* data, uint64_t address, std::span<uint32_t> values) {
    return ReplayRecordedWords(data, address, values, true);
}
bool CaptureRecordedWords(void* data, uint64_t address, std::span<uint32_t> values, bool strict,
                          bool ordinary_backing = false) {
    auto& record = *static_cast<PipelineRecord::Program*>(data);
    const bool valid = strict ? ReadShaderGuestMemory(nullptr, address, values) : true;
    if (!strict) {
        if (ordinary_backing) ReadShaderOrdinaryBacking(nullptr, address, values);
        else std::memcpy(values.data(), reinterpret_cast<const void*>(address), values.size_bytes());
    }
    auto& reads = strict ? record.reads : record.raw_reads;
    for (size_t index = 0; index < values.size(); ++index)
        reads.push_back({address + index * 4, valid ? values[index] : 0u, valid ? 1u : 0u});
    return valid;
}
bool CaptureRawWords(void* data, uint64_t address, std::span<uint32_t> values) {
    return CaptureRecordedWords(data, address, values, false);
}
bool CaptureOrdinaryBackingWords(void* data, uint64_t address, std::span<uint32_t> values) {
    return CaptureRecordedWords(data, address, values, false, true);
}
bool CaptureCleanWords(void* data, uint64_t address, std::span<uint32_t> values) {
    return CaptureRecordedWords(data, address, values, true);
}

// NHL26 debugging: KYTY_DBG_DUMP_SHADERS=<hex>[,<hex>...] dumps just those shaders.
static bool ForceDumpShader(uint64_t shader_hash) {
	static const std::vector<uint64_t> hashes = [] {
		std::vector<uint64_t> list;
		if (const char* v = std::getenv("KYTY_DBG_DUMP_SHADERS"); v != nullptr) {
			for (const char* p = v; *p != '\0';) {
				char*      end   = nullptr;
				const auto value = std::strtoull(p, &end, 16);
				if (end == p) break;
				list.push_back(value);
				p = (*end == ',') ? end + 1 : end;
			}
		}
		return list;
	}();
	return std::find(hashes.begin(), hashes.end(), shader_hash) != hashes.end();
}
bool ReadAheadPlain(void* userdata, uint64_t address, std::span<uint32_t> values) {
	return !values.empty() && static_cast<GuestReadLog*>(userdata)->Read(
	                              address, values.data(), values.size_bytes(), false);
}

bool ReadAheadStrict(void* userdata, uint64_t address, std::span<uint32_t> values) {
	return !values.empty() && static_cast<GuestReadLog*>(userdata)->Read(address, values.data(),
	                                                                     values.size_bytes(), true);
}

bool ReadAheadShaderState(void* userdata, uint64_t address, void* data, uint64_t size) {
	return static_cast<GuestReadLog*>(userdata)->Read(address, data, size, false);
}

} // namespace

namespace AheadDiag {
// NHL27AHEAD counters (KYTY_PERF_STATS only).
struct Counters {
	std::atomic<uint64_t> ok {0}, fail_plain {0}, fail_strict {0}, fail_other {0};
	std::atomic<uint64_t> used {0}, none {0}, stale_flag {0}, stale_strict_gpu {0},
	    stale_strict_changed {0}, stale_plain {0};
};
Counters                                g;
std::mutex                              mutex;
std::unordered_map<uint64_t, uint64_t> fail_pages, stale_pages; // 4 KiB page -> count
std::atomic<int64_t>                    last_print {0};

void NotePage(std::unordered_map<uint64_t, uint64_t>& pages, uint64_t address) {
	std::scoped_lock lock {mutex};
	if (pages.size() < 4096) ++pages[address >> 12u];
}

void MaybePrint() {
	const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
	                        std::chrono::steady_clock::now().time_since_epoch()).count();
	int64_t last = last_print.load(std::memory_order_relaxed);
	if (last == 0) {
		last_print.compare_exchange_strong(last, now);
		return;
	}
	if (now - last < 5000 || !last_print.compare_exchange_strong(last, now)) return;
	const auto take = [](std::atomic<uint64_t>& v) {
		return static_cast<unsigned long long>(v.exchange(0, std::memory_order_relaxed));
	};
	std::printf("NHL27AHEAD: 5s resolved ok=%llu fail_plain_read=%llu fail_strict_read=%llu fail_other=%llu | "
	            "draws used=%llu none=%llu stale: flag=%llu strict_gpu_owned=%llu strict_changed=%llu plain_changed=%llu\n",
	            take(g.ok), take(g.fail_plain), take(g.fail_strict), take(g.fail_other), take(g.used),
	            take(g.none), take(g.stale_flag), take(g.stale_strict_gpu), take(g.stale_strict_changed),
	            take(g.stale_plain));
	std::vector<std::pair<uint64_t, uint64_t>> fails, stales;
	{
		std::scoped_lock lock {mutex};
		fails.assign(fail_pages.begin(), fail_pages.end());
		stales.assign(stale_pages.begin(), stale_pages.end());
		fail_pages.clear();
		stale_pages.clear();
	}
	const auto top = [](const char* what, std::vector<std::pair<uint64_t, uint64_t>>& pages) {
		std::ranges::sort(pages, [](const auto& a, const auto& b) { return a.second > b.second; });
		std::printf("NHL27AHEAD: %s pages:", what);
		for (size_t i = 0; i < std::min<size_t>(8, pages.size()); ++i) {
			std::printf(" 0x%llx=%llu", static_cast<unsigned long long>(pages[i].first << 12u),
			            static_cast<unsigned long long>(pages[i].second));
		}
		std::printf("\n");
	};
	top("fail_read", fails);
	top("stale", stales);
	std::fflush(stdout);
}
} // namespace AheadDiag

void GuestReadLog::NoteResolved(const GuestReadLog& log) {
	if (!FrameBreakdown::Enabled()) return;
	auto& g = AheadDiag::g;
	(!log.m_failed            ? g.ok
	 : log.m_fail_reason == 1 ? g.fail_plain
	 : log.m_fail_reason == 2 ? g.fail_strict
	                          : g.fail_other)
	    .fetch_add(1, std::memory_order_relaxed);
}

void GuestReadLog::NoteNoResolution() {
	if (!FrameBreakdown::Enabled()) return;
	AheadDiag::g.none.fetch_add(1, std::memory_order_relaxed);
	AheadDiag::MaybePrint();
}

bool GuestReadLog::Read(uint64_t address, void* data, uint64_t size, bool strict) {
	if (size == 0 || size > UINT32_MAX ||
	    !Libs::LibKernel::Memory::TryReadBacking(address, data, size)) {
		if (!m_failed) {
			m_fail_reason = strict ? 2 : 1;
			if (FrameBreakdown::Enabled()) AheadDiag::NotePage(AheadDiag::fail_pages, address);
		}
		m_failed = true;
		return false;
	}
	const auto offset = static_cast<uint32_t>(m_bytes.size());
	m_bytes.insert(m_bytes.end(), static_cast<const uint8_t*>(data),
	               static_cast<const uint8_t*>(data) + size);
	// Bytes the GPU may own (the backing holds older ones) are always checked; see StillValid. Looked
	// up per page (a page answer covers every read in it), for the last few pages of this log.
	bool       unsafe     = !m_base_valid;
	const auto first_page = address & ~uint64_t {0xfff};
	if (!unsafe && first_page == ((address + size - 1) & ~uint64_t {0xfff})) {
		size_t found = m_unsafe_pages.size();
		for (size_t i = 0; i < m_unsafe_pages.size(); i++) {
			if (m_unsafe_pages[i] == first_page) {
				found = i;
				break;
			}
		}
		if (found != m_unsafe_pages.size()) {
			unsafe = m_unsafe_values[found];
		} else {
			unsafe = Libs::LibKernel::Memory::IsGpuReadProtected(first_page, 0x1000) ||
			         Libs::LibKernel::Memory::HasGpuDirtyBytesShared(first_page, 0x1000);
			m_unsafe_pages[m_unsafe_next]  = first_page;
			m_unsafe_values[m_unsafe_next] = unsafe;
			m_unsafe_next                  = (m_unsafe_next + 1) % m_unsafe_pages.size();
		}
	} else if (!unsafe) {
		unsafe = Libs::LibKernel::Memory::IsGpuReadProtected(address, size) ||
		         Libs::LibKernel::Memory::HasGpuDirtyBytesShared(address, size);
	}
	// Contiguous reads of the same kind are checked as one (strict reads up to the size the
	// check reads at once).
	if (!m_entries.empty()) {
		auto& last = m_entries.back();
		if (last.strict == strict && last.address + last.size == address &&
		    last.offset + last.size == offset &&
		    (!strict || last.size + size <= StrictCheckBytes)) {
			last.size += static_cast<uint32_t>(size);
			last.unsafe = last.unsafe || unsafe;
			if (m_run_head != NoRun && !RunClean(last)) {
				// The run is checked entry by entry from now on.
				m_entries[m_run_head].run_count = 0;
				m_run_head                      = NoRun;
			}
			return true;
		}
	}
	m_entries.push_back({address, static_cast<uint32_t>(size), offset, strict, unsafe});
	auto& entry = m_entries.back();
	if (!RunClean(entry)) {
		m_run_head = NoRun;
	} else if (m_run_head != NoRun && (m_entries[m_run_head].address >> 12u) == (address >> 12u)) {
		m_entries[m_run_head].run_count++;
	} else {
		m_run_head      = static_cast<uint32_t>(m_entries.size() - 1);
		entry.run_count = 1;
	}
	return true;
}

// Most logged reads are a few dwords: compare those without a call.
static bool SameGuestBytes(const void* guest, const uint8_t* recorded, uint32_t size) {
	const auto load = [](const void* address, uint32_t offset, auto value) {
		std::memcpy(&value, static_cast<const uint8_t*>(address) + offset, sizeof(value));
		return value;
	};
	switch (size) {
		case 4: return load(guest, 0, uint32_t {}) == load(recorded, 0, uint32_t {});
		case 8: return load(guest, 0, uint64_t {}) == load(recorded, 0, uint64_t {});
		case 16:
			return ((load(guest, 0, uint64_t {}) ^ load(recorded, 0, uint64_t {})) |
			        (load(guest, 8, uint64_t {}) ^ load(recorded, 8, uint64_t {}))) == 0;
		case 32:
			return ((load(guest, 0, uint64_t {}) ^ load(recorded, 0, uint64_t {})) |
			        (load(guest, 8, uint64_t {}) ^ load(recorded, 8, uint64_t {})) |
			        (load(guest, 16, uint64_t {}) ^ load(recorded, 16, uint64_t {})) |
			        (load(guest, 24, uint64_t {}) ^ load(recorded, 24, uint64_t {}))) == 0;
		default: return std::memcmp(guest, recorded, size) == 0;
	}
}

// KYTY_EXEC_PREFETCH (port of pengui07 666766ce): the execution thread pulls the next resolutions in.
void GuestReadLog::Prefetch() const {
	const auto lines = [](const void* data, size_t bytes) {
		const auto* p = static_cast<const char*>(data);
		for (size_t at = 0; at < bytes && at < 4096; at += 64) {
			_mm_prefetch(p + at, _MM_HINT_T0);
		}
	};
	lines(m_entries.data(), m_entries.size() * sizeof(Entry));
	lines(m_bytes.data(), m_bytes.size());
}

void ProgramResolution::Prefetch(int step) const {
	if (step == 0) {
		const auto* p = reinterpret_cast<const char*>(this);
		for (size_t at = 0; at < sizeof(ProgramResolution); at += 64) {
			_mm_prefetch(p + at, _MM_HINT_T0);
		}
		return;
	}
	const auto lines = [](const void* data, size_t bytes) {
		const auto* p = static_cast<const char*>(data);
		for (size_t at = 0; at < bytes && at < 2048; at += 64) {
			_mm_prefetch(p + at, _MM_HINT_T0);
		}
	};
	for (uint32_t i = 0; i < stages && i < MaxStages; i++) {
		const auto& snapshot = resources[i];
		lines(snapshot.buffers.data(), snapshot.buffers.size() * sizeof(snapshot.buffers[0]));
		lines(snapshot.images.data(), snapshot.images.size() * sizeof(snapshot.images[0]));
		lines(snapshot.samplers.data(), snapshot.samplers.size() * sizeof(snapshot.samplers[0]));
		lines(snapshot.user_data.data(), snapshot.user_data.size() * sizeof(uint32_t));
		lines(snapshot.flattened_srt.data(), snapshot.flattened_srt.size() * sizeof(uint32_t));
	}
	reads.Prefetch();
}

bool GuestReadLog::StillValid(bool without_faults) const {
	const bool stats = FrameBreakdown::Enabled();
	const auto stale = [&](std::atomic<uint64_t>& counter, uint64_t address) {
		if (stats) {
			counter.fetch_add(1, std::memory_order_relaxed);
			if (address != 0) AheadDiag::NotePage(AheadDiag::stale_pages, address);
			AheadDiag::MaybePrint();
		}
		return false;
	};
	if (m_failed) {
		return stale(AheadDiag::g.stale_flag, 0);
	}
	std::array<uint8_t, StrictCheckBytes> buffer {};
	// Consecutive entries mostly lie on one page: its protection is looked up once.
	uint64_t   protected_page = ~uint64_t {0};
	bool       page_protected = false;
	const auto read_protected = [&](uint64_t address, uint64_t size) {
		const auto page = address & ~uint64_t {0xfff};
		if (page != ((address + size - 1) & ~uint64_t {0xfff})) {
			return Libs::LibKernel::Memory::IsGpuReadProtected(address, size);
		}
		if (page != protected_page) {
			protected_page = page;
			page_protected = Libs::LibKernel::Memory::IsGpuReadProtected(page, 0x1000);
		}
		return page_protected;
	};
	// The GPU-dirty checks of the entries too: once per page (two tree lookups per entry were a
	// third of this check; execution time per dispatch -14% in a paused A/B).
	std::array<uint64_t, 2> clean_page {~uint64_t {0}, ~uint64_t {0}};
	std::array<bool, 2>     page_clean {};
	const auto              known_clean = [&](uint64_t address, uint64_t size, bool gpu_images) {
		const auto page = address & ~uint64_t {0xfff};
		if (page != ((address + size - 1) & ~uint64_t {0xfff})) {
			return false;
		}
		const auto kind = gpu_images ? 1 : 0;
		if (page != clean_page[kind]) {
			clean_page[kind] = page;
			page_clean[kind] = Libs::LibKernel::Memory::IsGpuCleanRange(page, 0x1000, gpu_images);
		}
		return page_clean[kind];
	};
	// Reads that need no check: the resolve thread read them after the execution thread had
	// finished operation m_base, no later operation writes their pages from the emulator's side
	// (PageWriteSeq: noted command-processor writes, GPU-written buffer ranges, GPU data written
	// back), and their bytes were not GPU-owned then. The game itself does not rewrite memory
	// that submitted GPU work still reads before that work signals completion. Checking each
	// read was 12% of the execution thread's time per draw and 26% per dispatch. Specialization
	// (strict) reads are always checked. AbLegacy: every read is checked.
	// KYTY_DBG_VERIFY_SKIPS=1 checks the skipped reads too and reports any that changed.
	static const bool verify_skips = std::getenv("KYTY_DBG_VERIFY_SKIPS") != nullptr;
	const bool        skips        = m_base_valid && !Common::Experiments::Enabled(Common::Experiments::AbLegacy) &&
	                    m_base >= PageWriteSeq::g_floor.load(std::memory_order_acquire);
	// KYTY_DBG_STAGE_STATS: NHL27CHECKS (reads, bytes and page switches per check).
	const bool stage_stats = StageStats::Enabled();
	if (stage_stats) {
		const auto kind = without_faults ? 1 : 0;
		uint64_t   pages = 0, last = ~uint64_t {0};
		for (const auto& entry: m_entries) {
			pages += (entry.address >> 12u) != last ? 1u : 0u;
			last = (entry.address + entry.size - 1) >> 12u;
		}
		StageStats::g_check_calls[kind].fetch_add(1, std::memory_order_relaxed);
		StageStats::g_check_entries[kind].fetch_add(m_entries.size(), std::memory_order_relaxed);
		StageStats::g_check_bytes[kind].fetch_add(m_bytes.size(), std::memory_order_relaxed);
		StageStats::g_check_pages[kind].fetch_add(pages, std::memory_order_relaxed);
	}
	uint64_t   seq_page       = ~uint64_t {0};
	bool       seq_later      = false;
	const auto check_entry = [&](const Entry& entry) {
		const auto* recorded = m_bytes.data() + entry.offset;
		if (entry.strict) {
			// Under the rule of the plain reads below (no operation since the resolution wrote the
			// pages, the bytes were not GPU-owned then) and with no GPU-owned bytes on the page now
			// (image writes are not in PageWriteSeq), the bytes still hold without reading them:
			// the strict checks were most of a dispatch's (2% of the execution thread).
			if (skips && !entry.unsafe &&
			    PageWriteSeq::Last(entry.address, entry.size) <= m_base && known_clean(entry.address, entry.size, true)) {
				if (stage_stats) {
					StageStats::g_check_skipped[without_faults ? 1 : 0].fetch_add(1, std::memory_order_relaxed);
				}
				if (!verify_skips) {
					return true;
				}
				if (!SameGuestBytes(reinterpret_cast<const void*>(entry.address), recorded, entry.size)) {
					static std::atomic<uint32_t> reported {0};
					if (reported.fetch_add(1, std::memory_order_relaxed) < 32) {
						std::printf("NHL27SKIPBAD: strict read 0x%016llx+%u changed after resolve (base %llu, %s)\n",
						            static_cast<unsigned long long>(entry.address), entry.size,
						            static_cast<unsigned long long>(m_base), without_faults ? "dispatch" : "draw");
						std::fflush(stdout);
					}
				}
			}
			// As specialization memory is read on the execution thread: GPU-owned bytes fail.
			if (entry.size > buffer.size() ||
			    !(known_clean(entry.address, entry.size, true)
			          ? Libs::LibKernel::Memory::TryReadBacking(entry.address, buffer.data(), entry.size)
			          : Libs::LibKernel::Memory::TryReadGpuCleanBacking(entry.address, buffer.data(),
			                                                            entry.size))) {
				return stale(AheadDiag::g.stale_strict_gpu, entry.address);
			}
			if (std::memcmp(buffer.data(), recorded, entry.size) != 0) {
				return stale(AheadDiag::g.stale_strict_changed, entry.address);
			}
		} else {
			// Consecutive reads mostly lie on one page: its last write is looked up once.
			bool later;
			const auto page = entry.address >> 12u;
			if (page == ((entry.address + entry.size - 1) >> 12u)) {
				if (page != seq_page) {
					seq_page  = page;
					seq_later = PageWriteSeq::Last(entry.address, entry.size) > m_base;
				}
				later = seq_later;
			} else {
				later = PageWriteSeq::Last(entry.address, entry.size) > m_base;
			}
			const bool skippable = skips && !entry.unsafe && !later;
			if (stage_stats) {
				const auto kind = without_faults ? 1 : 0;
				(skippable      ? StageStats::g_check_skipped[kind]
				 : entry.unsafe ? StageStats::g_check_unsafe[kind]
				                : StageStats::g_check_later[kind])
				    .fetch_add(1, std::memory_order_relaxed);
			}
			if (skippable && !verify_skips) {
				return true;
			}
			if (skippable && !SameGuestBytes(reinterpret_cast<const void*>(entry.address), recorded, entry.size)) {
				static std::atomic<uint32_t> reported {0};
				if (reported.fetch_add(1, std::memory_order_relaxed) < 32) {
					std::printf("NHL27SKIPBAD: read 0x%016llx+%u changed after resolve (base %llu, page write %llu, %s)\n",
					            static_cast<unsigned long long>(entry.address), entry.size,
					            static_cast<unsigned long long>(m_base),
					            static_cast<unsigned long long>(PageWriteSeq::Last(entry.address, entry.size)),
					            without_faults ? "dispatch" : "draw");
					std::fflush(stdout);
				}
			}
			// Experiment FaultPageDirect: on a page that faulted before (the GPU wrote other
			// bytes of it), clean bytes are compared in the backing instead of faulting again.
			// Dispatch read-ahead checks never fault: their pages change every frame (ring
			// buffers), so the first read of each faulted (about 5 ms each, 15% of the thread).
			// Draw checks look at the page protection too: their plain loads of such pages took an
			// exception each (2.7% of the execution thread; the 16-page fault cache thrashes).
			if (Common::Experiments::Enabled(Common::Experiments::FaultPageDirect) &&
			    (without_faults || Libs::LibKernel::Memory::IsReadFaultPage(entry.address, entry.size) ||
			     read_protected(entry.address, entry.size))) {
				const auto compare =
				    known_clean(entry.address, entry.size, false)
				        ? Libs::LibKernel::Memory::CompareCleanBacking(entry.address, recorded, entry.size)
				        : Libs::LibKernel::Memory::TryValidateCleanBacking(entry.address, recorded, entry.size);
				if (compare == Libs::LibKernel::Memory::CleanBackingCompare::Equal) {
					return true;
				}
				if (compare == Libs::LibKernel::Memory::CleanBackingCompare::Different ||
				    (without_faults && compare == Libs::LibKernel::Memory::CleanBackingCompare::Dirty)) {
					return stale(AheadDiag::g.stale_plain, entry.address);
				}
			}
			// A plain load, as the execution thread's own resolution reads: GPU-owned pages
			// fault and read the GPU's bytes back.
			if (!SameGuestBytes(reinterpret_cast<const void*>(entry.address), recorded, entry.size)) {
				return stale(AheadDiag::g.stale_plain, entry.address);
			}
		}
		return true;
	};
	// A run of reads on one page that no later operation writes, none strict or possibly
	// GPU-owned, needs no check at all: one lookup instead of a pass over its reads.
	for (size_t i = 0; i < m_entries.size();) {
		const auto& entry = m_entries[i];
		if (entry.run_count != 0 && skips && !verify_skips &&
		    PageWriteSeq::Last(entry.address & ~uint64_t {0xfff}, 1) <= m_base) {
			if (stage_stats) {
				StageStats::g_check_skipped[without_faults ? 1 : 0].fetch_add(entry.run_count, std::memory_order_relaxed);
			}
			i += entry.run_count;
			continue;
		}
		if (!check_entry(entry)) return false;
		i++;
	}
	if (stats) {
		AheadDiag::g.used.fetch_add(1, std::memory_order_relaxed);
		AheadDiag::MaybePrint();
	}
	return true;
}

namespace {

class ProgramLockGuard {
public:
	explicit ProgramLockGuard(std::atomic_flag& flag): m_flag(flag) {
		if (!m_flag.test_and_set(std::memory_order_acquire)) {
			return;
		}
		const bool stats = StageStats::Enabled();
		const auto start = stats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
		do {
			while (m_flag.test(std::memory_order_relaxed)) {
				Common::SpinPause();
			}
		} while (m_flag.test_and_set(std::memory_order_acquire));
		if (stats && StageStats::ProgramLockCounter() != StageStats::CounterCount) {
			StageStats::Add(StageStats::ProgramLockCounter(), start);
		}
	}
	~ProgramLockGuard() { m_flag.clear(std::memory_order_release); }
	ProgramLockGuard(const ProgramLockGuard&)            = delete;
	ProgramLockGuard& operator=(const ProgramLockGuard&) = delete;

private:
	std::atomic_flag& m_flag;
};

void DumpShaderSpirv(const char* stage_name, uint64_t shader_hash,
                     const std::vector<uint32_t>& spirv) {
	// KYTY_DBG_DUMP_ALL_SPIRV=1: every shader's SPIR-V, nothing else (to validate code-gen changes
	// with spirv-val).
	static const bool all_spirv = std::getenv("KYTY_DBG_DUMP_ALL_SPIRV") != nullptr;
	if (!all_spirv && !Config::GraphicsDebugDumpEnabled() && !ForceDumpShader(shader_hash)) {
		return;
	}
	static std::atomic_int id = 0;
	const auto path = Config::GetShaderLogFolder() / fmt::format("{:04d}_new_shader_{}_{:016x}.spv",
	                                                             id++, stage_name, shader_hash);
	Common::File::CreateDirectories(path.parent_path());
	Common::File file(path);
	if (file.IsInvalid()) {
		const auto path_text = Common::PathToString(path);
		LOGF_COLOR(Log::Color::BrightRed, "Can't create file: %s\n", path_text.c_str());
		return;
	}
	file.Write(spirv.data(), spirv.size() * sizeof(uint32_t));
}

void DumpShaderOriginal(const char* stage_name, uint64_t shader_hash,
                        std::span<const uint32_t> code) {
	if (!Config::GraphicsDebugDumpEnabled() && !ForceDumpShader(shader_hash)) {
		return;
	}
	EXIT_IF(code.empty());
	static std::atomic_int id = 0;
	const auto path = Config::GetShaderLogFolder() / "original" /
	                  fmt::format("{:04d}_new_shader_{}_{:016x}.bin", id++, stage_name, shader_hash);
	Common::File::CreateDirectories(path.parent_path());
	Common::File file(path);
	if (file.IsInvalid()) {
		const auto path_text = Common::PathToString(path);
		LOGF_COLOR(Log::Color::BrightRed, "Can't create file: %s\n", path_text.c_str());
		return;
	}
	file.Write(code.data(), code.size_bytes());
}

bool ValidateShaderSpirv(const char* label, uint64_t shader_hash,
                         const std::vector<uint32_t>& spirv, bool maintenance8_enabled) {
	if (!Config::ShaderValidationEnabled()) {
		return true;
	}
	spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_3);
	std::string          messages;
	tools.SetMessageConsumer([&messages](spv_message_level_t, const char*,
	                                     const spv_position_t& position, const char* message) {
		messages += fmt::format("{}: {} ({}) {}\n", static_cast<int>(position.line),
		                        static_cast<int>(position.column), static_cast<int>(position.index),
		                        message);
	});
	spvtools::ValidatorOptions validator_options;
	validator_options.SetAllowOffsetTextureOperand(maintenance8_enabled);
	if (tools.Validate(spirv.data(), spirv.size(), validator_options)) {
		return true;
	}
	spvtools::SpirvTools disassembler(SPV_ENV_VULKAN_1_2);
	std::string          text;
	disassembler.Disassemble(spirv, &text,
	                         static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_NO_HEADER) |
	                             static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_FRIENDLY_NAMES) |
	                             static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_COMMENT) |
	                             static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_INDENT) |
	                             static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_COLOR));
	LOGF_COLOR(Log::Color::BrightRed, "%s SPIR-V validation failed hash=0x%016" PRIx64 ":\n%s",
	           label, shader_hash, messages.c_str());
	LOGF("%s\n", text.c_str());
	return false;
}

} // namespace

std::size_t PipelineCache::GraphicsPipelineKeyHash::operator()(const GraphicsPipelineKey& key) const {
	std::size_t hash = 0;
	PipelineKeyHash::Mix(hash, key.rendering.color_count);
	for (uint32_t i = 0; i < key.rendering.color_count; i++) {
		PipelineKeyHash::Mix(hash, static_cast<uint32_t>(key.rendering.color_formats[i]));
	}
	PipelineKeyHash::Mix(hash, static_cast<uint32_t>(key.rendering.depth_format));
	PipelineKeyHash::Mix(hash, static_cast<uint32_t>(key.rendering.stencil_format));
	for (const auto id: key.vertex_shader_ids) {
		PipelineKeyHash::Mix(hash, id);
	}
	PipelineKeyHash::Mix(hash, key.ps_shader_id);
	PipelineKeyHash::Mix(hash, key.vertex_input.binding_count);
	for (uint32_t i = 0; i < key.vertex_input.binding_count; i++) {
		PipelineKeyHash::Mix(hash, key.vertex_input.bindings[i].stride);
		PipelineKeyHash::Mix(hash, key.vertex_input.bindings[i].instance);
	}
	PipelineKeyHash::Mix(hash, key.vertex_input.attribute_count);
	for (uint32_t i = 0; i < key.vertex_input.attribute_count; i++) {
		PipelineKeyHash::Mix(hash, key.vertex_input.attributes[i].offset);
		PipelineKeyHash::Mix(hash, key.vertex_input.attributes[i].binding);
	}
	PipelineKeyHash::Mix(hash, XXH3_64bits(&key.static_params, sizeof(key.static_params)));
	return hash;
}

struct PipelineCache::ProgramCache {
	struct ProgramKey {
		ShaderType            stage           = ShaderType::Unknown;
		uint64_t              hash            = 0;
		uint32_t              user_data_count = 0;
		uint32_t              code_size       = 0;
		std::vector<uint32_t> static_state;

		bool operator==(const ProgramKey&) const = default;
	};

	struct Permutation {
		std::vector<uint32_t>                       function_code;
		ShaderRecompiler::IR::ResourceSpecialization specialization;
		ShaderRecompiler::IR::CompiledShaderInfo     program;
		ShaderProgram                                handle;
	};

	struct SourceEntry {
		SourceEntry(ShaderRecompiler::IR::ResourcePlan plan,
		            std::unique_ptr<ShaderRecompiler::ShaderSource> call_source)
		    : call_source(std::move(call_source)), resource_plan(std::move(plan)) {}

		std::span<const uint32_t> FunctionCode() const {
			return call_source
			    ? std::span<const uint32_t>(call_source->linked->code).subspan(call_source->code.size())
			    : std::span<const uint32_t>{};
		}

		bool RefreshCallSource(const ShaderRecompiler::IR::SrtRuntime& runtime) {
			const auto revision = call_source->revision;
			ShaderRecompiler::RefreshShaderSource(*call_source, runtime);
			resource_plan.source_reads = call_source->reads;
			return revision != call_source->revision;
		}

		std::unique_ptr<ShaderRecompiler::ShaderSource> call_source;
		ShaderRecompiler::IR::ResourcePlan           resource_plan;
		ShaderRecompiler::IR::ResourceSnapshot       resources;
		ShaderRecompiler::IR::ResourceSpecialization specialization;
		std::deque<Permutation>                    permutations;
		// Unsupported GPU-selected callable target: the dispatch is skipped (see Get()).
		bool                                       skip_dispatch = false;
		// The permutation the last resolution ahead took (resolve thread, under the program lock).
		size_t                                     ahead_permutation = 0;
		ResourceMemo                               resource_memo;
		ShaderRecompiler::IR::ResourceSpecializationCache specialization_cache;
		ShaderRecompiler::IR::ResourceDelta               delta; // KYTY_SRT_COMPILED: this program's previous outputs
		size_t                                     last_permutation = std::numeric_limits<size_t>::max();
		bool                                       native_plan_checked = false;
		bool                                       native_plan_allowed = false;
		// Experiments AheadUnlocked / ComputeUnlocked: a thread materializes this entry's plan
		// without the program lock (the plan's scratch is the entry's own); set and cleared
		// under the lock. The resolve thread skips a busy entry, the execution thread waits.
		std::atomic<bool>                          busy {false};
		uint64_t                                   refresh_ns = 0;
		uint64_t                                   refresh_calls = 0;
		uint64_t                                   refresh_hits = 0;
		// Held while a thread walks resource_plan: the plan keeps mutable walk state, so two
		// threads must not walk it at once. Taken under the program lock (KYTY_PROGRAM_LOCK_SPLIT:
		// the resolve thread then walks without the program lock).
		struct PlanBusy {
			std::atomic_flag flag;
			PlanBusy() = default;
			PlanBusy(PlanBusy&&) noexcept {}
			PlanBusy& operator=(PlanBusy&&) noexcept { return *this; }
		} plan_busy;
	};

	static void LockPlan(SourceEntry& source) {
		while (source.plan_busy.flag.test_and_set(std::memory_order_acquire)) {
			while (source.plan_busy.flag.test(std::memory_order_relaxed)) {
				Common::SpinPause();
			}
		}
	}
	static bool TryLockPlan(SourceEntry& source) {
		return !source.plan_busy.flag.test_and_set(std::memory_order_acquire);
	}
	static void UnlockPlan(SourceEntry& source) {
		source.plan_busy.flag.clear(std::memory_order_release);
	}
	struct PlanGuard {
		explicit PlanGuard(SourceEntry& source): source(source) { LockPlan(source); }
		~PlanGuard() { UnlockPlan(source); }
		PlanGuard(const PlanGuard&)            = delete;
		PlanGuard& operator=(const PlanGuard&) = delete;
		SourceEntry& source;
	};

	struct ProgramKeyHash {
		std::size_t operator()(const ProgramKey& key) const {
			std::size_t hash = static_cast<std::size_t>(key.stage);
			PipelineKeyHash::Mix(hash, static_cast<std::size_t>(key.hash));
			if constexpr (sizeof(std::size_t) < sizeof(uint64_t)) {
				PipelineKeyHash::Mix(hash, static_cast<std::size_t>(key.hash >> 32u));
			}
			PipelineKeyHash::Mix(hash, key.user_data_count);
			PipelineKeyHash::Mix(hash, key.code_size);
			PipelineKeyHash::Mix(hash, key.static_state.size());
			// Bucket same-shape static variants by source. ProgramKey equality performs the one
			// exact state comparison needed on a stable hit without hashing the full state first.
			return hash;
		}
	};

	static constexpr std::size_t MaxStaticKeyWords = 32 + ShaderVertexInputInfo::RES_MAX * 6;

	Permutation CompilePermutation(const char*                                  stage_name,
	                               const ShaderRecompiler::CompileOptions&      options,
	                               ShaderRecompiler::TranslateResult            translated,
	                               ShaderRecompiler::IR::ResourceSpecialization specialization,
	                               uint32_t push_data_start_dword,
	                               std::span<const uint32_t> function_code) {
		// KYTY_PERF_STATS: shader permutation compile time (SPIR-V generation and module creation).
		FrameBreakdown::Timer compile_timer(FrameBreakdown::g_counters.compile_ns);
		FrameBreakdown::Add(FrameBreakdown::g_counters.compile_count);
		Common::DebugCounters::ScopedTimer timer(Common::DebugCounters::Counter::ShadersCompiled,
		                                         Common::DebugCounters::Counter::ShaderCompileNs,
		                                         Common::DebugCounters::Peak::ShaderCompileNs);

		auto result = ShaderRecompiler::CompileProgram(std::move(translated), options,
		                                               specialization, push_data_start_dword);
		if (ShaderRecompiler::Spirv::HalfVectorEnabled()) {
			// KYTY_HALF_VECTOR=1: 16-bit lane reads/writes as f16vec2 operations (experiment).
			ShaderRecompiler::Spirv::HalfLaneStats half_stats;
			const auto rewrites = ShaderRecompiler::Spirv::RewriteHalfLanes(result.spirv, &half_stats);
			static std::atomic<uint32_t> half_shaders {0};
			if (rewrites != 0 && half_shaders.fetch_add(1, std::memory_order_relaxed) < 256u) {
				std::printf("NHL27HALF: %s 0x%016" PRIx64 " reads=%u shuffles=%u writes=%u\n",
				            stage_name, options.shader_hash, half_stats.reads, half_stats.shuffles,
				            half_stats.writes);
			}
		}
		if (ShaderRecompiler::Spirv::LaneRegionsEnabled() && std::strcmp(stage_name, "ps") != 0) {
			// KYTY_LANE_REGIONS=1: exec-guarded runs of work as real if-blocks merged with OpPhi.
			// Not for pixel shaders: the Oct 17 A/B made draw f2e5 ~2x slower with them.
			ShaderRecompiler::Spirv::LaneRegionStats region_stats;
			const auto regions = ShaderRecompiler::Spirv::RewriteLaneRegions(result.spirv, &region_stats);
			static std::atomic<uint32_t> region_shaders {0};
			if (regions != 0 && region_shaders.fetch_add(1, std::memory_order_relaxed) < 256u) {
				std::printf("NHL27REGION: %s 0x%016" PRIx64 " regions=%u moved=%u phis=%u\n", stage_name,
				            options.shader_hash, region_stats.regions, region_stats.moved, region_stats.phis);
			}
		}
		if (ShaderRecompiler::Spirv::LaneDemandEnabled()) {
			// KYTY_LANE_DEMAND=1: drop select(exec, new, old) whose old lanes are never observed.
			ShaderRecompiler::Spirv::LaneDemandStats lane_stats;
			const auto removed = ShaderRecompiler::Spirv::RewriteLaneDemand(result.spirv, &lane_stats);
			static std::atomic<uint32_t> lane_shaders {0};
			if (removed != 0 && lane_shaders.fetch_add(1, std::memory_order_relaxed) < 256u) {
				std::printf("NHL27LANE: %s 0x%016" PRIx64 " selects=%u removed=%u\n", stage_name,
				            options.shader_hash, lane_stats.selects, lane_stats.removed);
			}
		}
		if (!ValidateShaderSpirv(options.dump_label, options.shader_hash, result.spirv,
		                         options.profile->maintenance8)) {

			DumpShaderSpirv(stage_name, options.shader_hash, result.spirv);
			EXIT("%s failed hash=0x%016" PRIx64 ": SPIR-V validation failed\n", options.dump_label,
			     options.shader_hash);
		}
		DumpShaderSpirv(stage_name, options.shader_hash, result.spirv);
		// KYTY_DBG_DUMP_SHADERS: the guest disassembly and the IR next to the SPIR-V.
		if (ForceDumpShader(options.shader_hash) && !result.decoded_dump.empty()) {
			static std::atomic_int text_id = 0;
			const auto path = Config::GetShaderLogFolder() /
			                  fmt::format("{:04d}_ir_{}_{:016x}.txt", text_id++, stage_name, options.shader_hash);
			Common::File::CreateDirectories(path.parent_path());
			Common::File file(path);
			if (!file.IsInvalid()) {
				file.Write(result.decoded_dump.data(), result.decoded_dump.size());
				file.Write(result.ir_dump.data(), result.ir_dump.size());
			}
		}

		const auto module = CompileSPV(result.spirv, graphics.device);
		EXIT_IF(module == nullptr);
		const auto  spirv_bytes = static_cast<uint32_t>(result.spirv.size() * sizeof(uint32_t));
		const auto* kept        = options.stage == ShaderType::Pixel && KeepPixelSpirv(graphics)
		                              ? new std::vector<uint32_t>(result.spirv)
		                              : nullptr;
		if (options.dump_ir) {
			LOGF("%s SPIR-V words=%" PRIu64 " wave_size=%u\n", options.dump_label,
			     static_cast<uint64_t>(result.spirv.size()), options.wave_size);
		}
		return {
		    .function_code  = {function_code.begin(), function_code.end()},
		    .specialization = std::move(specialization),
		    .program        = std::move(result.program).TakeCompiledInfo(),
		    .handle         = {.id          = next_shader_id.fetch_add(1) + 1,
		                       .module      = module,
		                       .spirv_bytes = spirv_bytes,
		                       .spirv       = kept},
		};
	}

	template <typename InputInfo>
	static std::pair<ShaderRecompiler::CompileOptions, const char*>
	MakeCompileOptions(ShaderType stage, const ShaderParams& params, InputInfo& input_info) {
		const auto           user_data = std::span(params.user_data).first(params.user_data_count);
		ShaderStageInputInfo stage_input {};
		if constexpr (std::is_same_v<InputInfo, ShaderVertexInputInfo>) {
			stage_input.vertex = &input_info;
		} else if constexpr (std::is_same_v<InputInfo, ShaderPixelInputInfo>) {
			stage_input.pixel = &input_info;
		} else {
			stage_input.compute = &input_info;
		}
		const char* label      = nullptr;
		const char* stage_name = nullptr;
		switch (stage) {
			case ShaderType::Vertex:
				label      = "ShaderRecompiler VS";
				stage_name = "vs";
				break;
			case ShaderType::Mesh:
				label      = "ShaderRecompiler MS";
				stage_name = "ms";
				break;
			case ShaderType::Local:
				label      = "ShaderRecompiler LS";
				stage_name = "ls";
				break;
			case ShaderType::TessellationControl:
				label      = "ShaderRecompiler HS";
				stage_name = "hs";
				break;
			case ShaderType::TessellationEvaluation:
				label      = "ShaderRecompiler DS";
				stage_name = "ds";
				break;
			case ShaderType::Pixel:
				label      = "ShaderRecompiler PS";
				stage_name = "ps";
				break;
			case ShaderType::Compute:
				label      = "ShaderRecompiler CS";
				stage_name = "cs";
				break;
			default: EXIT("invalid pipeline shader stage\n");
		}
		ShaderRecompiler::CompileOptions options;
		options.stage       = stage;
		options.shader_hash = params.hash;
		options.user_data   = user_data;
		options.back_code   = params.back_code;
		options.dump_ir     = Config::GetShaderLogDirection() != Config::LogDirection::Silent ||
		                      ForceDumpShader(params.hash);
		options.early_dump  = Config::GetShaderLogDirection() != Config::LogDirection::Silent;
		const char* scalar = std::getenv("KYTY_GPU_SCALAR_DATA");
		options.gpu_scalar_data = scalar != nullptr && scalar[0] == '1' && scalar[1] == 0;
		options.dump_label  = label;
		options.input_info  = stage_input;

		if constexpr (std::is_same_v<InputInfo, ShaderVertexInputInfo>) {
			options.user_data_base = 8;
			options.wave_size      = input_info.wave_size;
			if (stage == ShaderType::Mesh || stage == ShaderType::TessellationControl) {
				options.user_data_base = 0;
				options.wave_size = stage == ShaderType::Mesh ? input_info.mesh.wave_size : 64u;
			}
		} else {
			options.wave_size = input_info.wave_size;
		}
		return {options, stage_name};
	}

	// Resolves a stage ahead of execution: only programs and permutations that exist, into the
	// storage of the resolution, reading guest memory through its log.
	template <typename InputInfo>
	ShaderProgram GetAhead(const ShaderParams& params, InputInfo& input_info,
	                       uint32_t& push_data_cursor, ProgramResolution& ahead) {
		ShaderType stage;
		constexpr bool compute = std::is_same_v<InputInfo, ShaderComputeInputInfo>;
		if constexpr (std::is_same_v<InputInfo, ShaderVertexInputInfo>) {
			stage = input_info.logical_stage;
		} else if constexpr (compute) {
			stage = ShaderType::Compute;
		} else {
			static_assert(std::is_same_v<InputInfo, ShaderPixelInputInfo>);
			stage = ShaderType::Pixel;
		}
		lookup_key.stage           = stage;
		lookup_key.hash            = params.hash;
		lookup_key.user_data_count = params.user_data_count;
		lookup_key.code_size       = static_cast<uint32_t>(params.code.size());
		BuildStageStaticKey(input_info, lookup_key.static_state);
		const auto entry = programs.find(lookup_key);
		// Compute programs are compiled by the execution thread itself, unless
		// KYTY_ASYNC_COMPUTE_PIPELINES=1 queues them (QueueAllowed).
		if (entry == programs.end() && ahead.stages != ProgramResolution::MaxStages &&
		    QueueAllowed(input_info, ahead.indirect_dispatch)) {
			QueueCompile(stage, params, input_info, push_data_cursor, nullptr);
		}
		// Experiment DrawResolver: the other draw resolver materializes this program; wait for it
		// without the lock (a busy entry would leave the draw to the execution thread).
		if constexpr (!compute) {
			if (program_lock != nullptr && entry != programs.end() &&
			    entry->second.busy.load(std::memory_order_acquire) &&
			    Common::Experiments::Enabled(Common::Experiments::DrawResolver)) {
				const auto& waited = entry->second;
				UnlockPrograms();
				while (waited.busy.load(std::memory_order_acquire)) {
					Common::SpinPause();
				}
				LockPrograms();
				return GetAhead(params, input_info, push_data_cursor, ahead);
			}
		}
		// SWAPPC programs link the functions they call from guest memory: the execution thread
		// resolves them.
		if (entry == programs.end() || ahead.stages == ProgramResolution::MaxStages ||
		    entry->second.call_source || entry->second.busy.load(std::memory_order_acquire)) {
			ahead.reads.Fail();
			return {};
		}
		const auto                             stage_index    = ahead.stages++;
		auto&                                  resources      = ahead.resources[stage_index];
		auto&                                  specialization = ahead.specializations[stage_index];
		ShaderRecompiler::IR::SrtRuntime runtime {
		    .user_data                  = std::span(params.user_data).first(params.user_data_count),
		    .shader_base                = params.Base(),
		    .read_memory                = ReadAheadPlain,
		    .userdata                   = &ahead.reads,
		    .read_specialization_memory = ReadAheadStrict,
		};
		if constexpr (compute) {
			runtime.workgroup_counts = input_info.workgroup_counts;
		}
		// Contiguous resource-table words are read with one call, as the execution thread reads them
		// (the resolve thread read each dword with its own call chain, 25% of the thread; and each
		// switch between the two rebuilt the plan's read runs).
		runtime.batch_reads = env_batch_reads || Common::Experiments::Enabled(Common::Experiments::SrtBatchReads);
		auto& source = entry->second;
		bool  materialized = false;
		// Experiment AheadUnlocked: the execution thread may take the lock meanwhile; it keeps
		// off this entry until the materialization is done.
		if (program_lock != nullptr && Common::Experiments::Enabled(Common::Experiments::AheadUnlocked)) {
			source.busy.store(true, std::memory_order_release);
			UnlockPrograms();
			{
				const PlanGuard plan_guard(source);
				materialized = ShaderRecompiler::IR::MaterializeResources(source.resource_plan, runtime, resources,
				                                                          specialization);
			}
			LockPrograms();
			source.busy.store(false, std::memory_order_release);
			// The other thread may have used the shared lookup key meanwhile.
			lookup_key.stage           = stage;
			lookup_key.hash            = params.hash;
			lookup_key.user_data_count = params.user_data_count;
			lookup_key.code_size       = static_cast<uint32_t>(params.code.size());
			BuildStageStaticKey(input_info, lookup_key.static_state);
		} else {
			const PlanGuard plan_guard(source);
			materialized =
			    ShaderRecompiler::IR::MaterializeResources(source.resource_plan, runtime, resources, specialization);
		}
		if (!materialized) {
			ahead.reads.Fail();
			return {};
		}
		const auto matches = [&](const Permutation& candidate) {
			const auto& layout = candidate.program.bindings;
			return layout.push_data_start_dword ==
			           ShaderRecompiler::IR::PushData::StartFor(push_data_cursor, layout.ShaderDataDwords()) &&
			       candidate.specialization == specialization;
		};
		// Consecutive draws of a program mostly take the same permutation: try it first.
		auto permutation = source.permutations.end();
		if (source.ahead_permutation < source.permutations.size() &&
		    matches(source.permutations[source.ahead_permutation])) {
			permutation = source.permutations.begin() + static_cast<ptrdiff_t>(source.ahead_permutation);
		} else {
			permutation = std::ranges::find_if(source.permutations, matches);
			if (permutation != source.permutations.end()) {
				source.ahead_permutation = static_cast<size_t>(permutation - source.permutations.begin());
			}
		}
		if (permutation == source.permutations.end()) {
			if (QueueAllowed(input_info, ahead.indirect_dispatch)) {
				QueueCompile(stage, params, input_info, push_data_cursor, &specialization);
			}
			ahead.reads.Fail();
			return {};
		}
		input_info.stage = {.program = &permutation->program, .resources = &resources};
		permutation->program.bindings.AdvancePushData(push_data_cursor);
		return permutation->handle;
	}

	// KYTY_PROGRAM_LOCK_SPLIT: GetAhead that takes the program lock itself (called without it)
	// and releases it while it walks the shader tables, so the execution thread does not spin
	// on the lock while the resolve thread walks. The walk holds only the program's plan lock;
	// when the execution thread walks the same plan at that moment, the stage is left to it.
	template <typename InputInfo>
	ShaderProgram GetAheadUnlocked(const ShaderParams& params, InputInfo& input_info,
	                               uint32_t& push_data_cursor, ProgramResolution& ahead) {
		ShaderType stage;
		if constexpr (std::is_same_v<InputInfo, ShaderVertexInputInfo>) {
			stage = input_info.logical_stage;
		} else {
			static_assert(std::is_same_v<InputInfo, ShaderPixelInputInfo>);
			stage = ShaderType::Pixel;
		}
		// Resolve thread only: its own key, so the walk does not need lookup_key.
		ahead_key.stage           = stage;
		ahead_key.hash            = params.hash;
		ahead_key.user_data_count = params.user_data_count;
		ahead_key.code_size       = static_cast<uint32_t>(params.code.size());
		BuildStageStaticKey(input_info, ahead_key.static_state);
		struct ProgramsScope {
			ProgramCache& cache;
			bool          locked = false;
			void Lock() { cache.LockPrograms(); locked = true; }
			void Unlock() { cache.UnlockPrograms(); locked = false; }
			~ProgramsScope() { if (locked) Unlock(); }
		} programs_scope {*this};
		programs_scope.Lock();
		const auto entry = programs.find(ahead_key);
		if (entry == programs.end() && ahead.stages != ProgramResolution::MaxStages) {
			lookup_key = ahead_key;
			QueueCompile(stage, params, input_info, push_data_cursor, nullptr);
		}
		// SWAPPC programs link the functions they call from guest memory: the execution thread
		// resolves them.
		if (entry == programs.end() || ahead.stages == ProgramResolution::MaxStages ||
		    entry->second.call_source || entry->second.busy.load(std::memory_order_acquire) ||
		    !TryLockPlan(entry->second)) {
			ahead.reads.Fail();
			return {};
		}
		// Map nodes keep their address; programs are never erased while the cache runs.
		SourceEntry& source = entry->second;
		programs_scope.Unlock();
		const auto                             stage_index    = ahead.stages++;
		auto&                                  resources      = ahead.resources[stage_index];
		auto&                                  specialization = ahead.specializations[stage_index];
		ShaderRecompiler::IR::SrtRuntime runtime {
		    .user_data                  = std::span(params.user_data).first(params.user_data_count),
		    .shader_base                = params.Base(),
		    .read_memory                = ReadAheadPlain,
		    .userdata                   = &ahead.reads,
		    .read_specialization_memory = ReadAheadStrict,
		};
		runtime.batch_reads = env_batch_reads || Common::Experiments::Enabled(Common::Experiments::SrtBatchReads);
		bool materialized = false;
		{
			struct PlanRelease {
				SourceEntry& source;
				~PlanRelease() { UnlockPlan(source); }
			} plan_release {source};
			materialized = ShaderRecompiler::IR::MaterializeResources(
			    source.resource_plan, runtime, resources, specialization);
		}
		if (!materialized) {
			ahead.reads.Fail();
			return {};
		}
		programs_scope.Lock();
		const auto permutation =
		    std::ranges::find_if(source.permutations, [&](const Permutation& candidate) {
			    const auto& layout = candidate.program.bindings;
			    return layout.push_data_start_dword ==
			               ShaderRecompiler::IR::PushData::StartFor(push_data_cursor,
			                                                        layout.ShaderDataDwords()) &&
			           candidate.specialization == specialization;
		    });
		if (permutation == source.permutations.end()) {
			lookup_key = ahead_key;
			QueueCompile(stage, params, input_info, push_data_cursor, &specialization);
			ahead.reads.Fail();
			return {};
		}
		input_info.stage = {.program = &permutation->program, .resources = &resources};
		permutation->program.bindings.AdvancePushData(push_data_cursor);
		return permutation->handle;
	}

	template <typename InputInfo>
	ShaderProgram Get(const ShaderParams& params, InputInfo& input_info,
	                  uint32_t& push_data_cursor) {
		ShaderType stage;
		if constexpr (std::is_same_v<InputInfo, ShaderVertexInputInfo>) {
			stage = input_info.logical_stage;
		} else if constexpr (std::is_same_v<InputInfo, ShaderPixelInputInfo>) {
			stage = ShaderType::Pixel;
		} else {
			static_assert(std::is_same_v<InputInfo, ShaderComputeInputInfo>);
			stage = ShaderType::Compute;
		}

		// NHL debugging: shaders whose CFG build failed under KYTY_DBG_SKIP_BAD_SHADERS=1.
		if (!failed_shaders.empty()) {
			if (const auto failed = failed_shaders.find(params.hash); failed != failed_shaders.end()) {
				if (failed->second++ < 4u) {
					std::printf("NHL26DBG: skipping use of shader 0x%016" PRIx64
					            " (CFG build failed)\n", params.hash);
					std::fflush(stdout);
				}
				return {};
			}
		}

		ApplyExperiments();
		BufferCache::NoteReadbackShader(params.hash);
		const auto user_data = std::span(params.user_data).first(params.user_data_count);
		lookup_key.stage           = stage;
		lookup_key.hash            = params.hash;
		// Diagnostics (KYTY_SPECULATE_DIRTY_READS stats): which shader the following guest reads serve.
		Libs::LibKernel::Memory::SetReadContext(params.hash);
		lookup_key.user_data_count = params.user_data_count;
		lookup_key.code_size       = static_cast<uint32_t>(params.code.size());
		BuildStageStaticKey(input_info, lookup_key.static_state);
		static const bool reuse_enabled = [] {
			const char* value = std::getenv("KYTY_PROGRAM_RESOURCE_CACHE");
			return value != nullptr && value[0] == '1' && value[1] == 0;
		}();
		++lookups;
		auto& last = last_sources[static_cast<size_t>(stage)];
		SourceEntry* entry = nullptr;
		if (reuse_enabled && last.key != nullptr && *last.key == lookup_key) {
			entry = last.source;
			++source_hits;
		} else if (auto found = programs.find(lookup_key); found != programs.end()) {
			entry = &found->second;
			last = {&found->first, entry};
		}
		// Experiments AheadUnlocked / ComputeUnlocked: another thread materializes this entry
		// without the lock; wait without it, then look up again.
		if (entry != nullptr && entry->busy.load(std::memory_order_acquire)) {
			UnlockPrograms();
			while (entry->busy.load(std::memory_order_acquire)) {
				Common::SpinPause();
			}
			LockPrograms();
			return Get(params, input_info, push_data_cursor);
		}
		const auto runtime_flags = Common::RuntimeFlags::Current();
		ShaderRecompiler::IR::SrtRuntime             runtime {
		    .user_data                  = user_data,
		    .shader_base                = params.Base(),
		    .read_memory = runtime_flags.shader_clean_reads
		                       ? ReadShaderOrdinaryBacking : nullptr,
		    .read_specialization_memory = ReadShaderGuestMemory,
		    .try_read_memory_span = runtime_flags.srt_scalar_batch
		                                ? (runtime_flags.shader_clean_reads
		                                       ? PeekShaderCleanSpan : ReadShaderNativeSpan) : nullptr,
		    .try_read_specialization_span = runtime_flags.srt_scalar_batch
		                                        ? PeekShaderCleanSpan : nullptr,
		    .image_heap                 = image_heap,

		};
		if constexpr (std::is_same_v<InputInfo, ShaderComputeInputInfo>) {
			runtime.workgroup_counts = input_info.workgroup_counts;
			runtime.indirect_args_address = input_info.indirect_args_address;
		}
		if (replaying != nullptr) {
            runtime.read_memory = ReplayRawWords;
            runtime.read_specialization_memory = ReplayCleanWords;
            runtime.userdata = const_cast<PipelineRecord::Program*>(replaying);
            // Frozen PipelineRecords replay through their domain readers. Never
            // retain a live-memory capability after replacing its userdata.
            runtime.try_read_memory_span = nullptr;
            runtime.try_read_specialization_span = nullptr;
        }
        const bool memo_enabled = reuse_enabled && replaying == nullptr && !runtime_flags.resource_memo_bypass;
		runtime.batch_reads = batch_reads;
        const auto refresh = [&](SourceEntry& source, bool& reused) {
            const PlanGuard plan_guard(source);
            const auto begin = resource_timing ? std::chrono::steady_clock::now()
                                               : std::chrono::steady_clock::time_point {};
            auto observed_runtime = runtime;
            observed_runtime.specialization_cache = runtime_flags.resource_spec_cache
                ? &source.specialization_cache : nullptr;
            // Frozen pipeline-record readers see single-dword requests only; never merge there.
            observed_runtime.allow_compiled = replaying == nullptr;
            observed_runtime.delta = runtime_flags.srt_compiled && replaying == nullptr ? &source.delta : nullptr;
            bool ok = source.resource_memo.Refresh(source.resource_plan, observed_runtime,
                source.resources, source.specialization, memo_enabled, reused);
            if (!ok && replaying == nullptr) {
                // Port diagnostic: name the shader, then retry on the pre-port reference walker
                // without the memo, delta or specialization cache. A failed Refresh already
                // dropped the memo's entries.
                auto reference                 = runtime;
                reference.allow_compiled       = false;
                reference.delta                = nullptr;
                reference.specialization_cache = nullptr;
                ok = ShaderRecompiler::IR::MaterializeResources(source.resource_plan, reference,
                    source.resources, source.specialization);
                reused = false;
                static std::atomic<uint32_t> logged {0};
                if (logged.fetch_add(1, std::memory_order_relaxed) < 32u) {
                    std::printf("NHL27GTAPORT: materialization failed shader=0x%016" PRIx64
                                " stage=%u user_data=%u reference_walker=%s\n",
                                params.hash, static_cast<unsigned>(stage), params.user_data_count,
                                ok ? "ok" : "failed");
                    std::fflush(stdout);
                }
            }
            if (resource_timing) {
                source.refresh_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - begin).count();
                ++source.refresh_calls;
                source.refresh_hits += reused;
            }
            if (!ok && replaying == nullptr) EXIT("Resource materialization failed\n");
            return ok;
        };
        const auto native_plan_safe = [&](const ShaderRecompiler::IR::ResourcePlan& plan) {
			if constexpr (std::is_same_v<InputInfo, ShaderVertexInputInfo>) {
				if (input_info.native_draw.Enabled()) {
					for (const auto& value: plan.value_storage) {
						if (value.GetOpcode() != ShaderRecompiler::IR::ValueOpcode::GetUserData) continue;
						const auto reg = ShaderRecompiler::IR::RegIndex(value.Arg(0).ScalarRegister());
						if (std::ranges::find(input_info.native_draw.registers, reg) != input_info.native_draw.registers.end()) return false;
					}
				}
			}
			return true;
		};
		const auto check_native_plan = [&](SourceEntry& source) {
			if (reuse_enabled && source.native_plan_checked) return source.native_plan_allowed;
			const bool allowed = native_plan_safe(source.resource_plan);
			if (reuse_enabled) {
				// Native SGPR mappings belong to ProgramKey; the plan graph is immutable.
				source.native_plan_checked = true;
				source.native_plan_allowed = allowed;
			}
			return allowed;
		};
		// A permutation matches the push-data slot, the specialization and, for shaders with a
		// SWAPPC call, the callee code it was linked against.
		const auto permutation_matches = [&](const SourceEntry& source, const Permutation& candidate) {
			const auto& layout = candidate.program.bindings;
			return layout.push_data_start_dword ==
			           ShaderRecompiler::IR::PushData::StartFor(push_data_cursor,
			                                                    layout.ShaderDataDwords()) &&
			       candidate.specialization == source.specialization &&
			       (!source.call_source ||
			        std::ranges::equal(candidate.function_code, source.FunctionCode()));
		};
		bool source_changed = false;
		if (entry != nullptr && entry->call_source) {
			// The callee lives in guest memory; a changed callee retranslates the program below.
			source_changed = entry->RefreshCallSource(runtime);
		}
		if (entry != nullptr && !source_changed) {
			// Unsupported callable target (remembered below): skip without materializing.
			if (entry->skip_dispatch) return {};
			if (!check_native_plan(*entry)) return {};
			bool reused    = false;
			bool refreshed = false;
			// Experiment ComputeUnlocked: the resolve thread may look up graphics programs while
			// the execution thread materializes a compute program (the entry is marked busy).
			if (std::is_same_v<InputInfo, ShaderComputeInputInfo> && program_lock != nullptr &&
			    replaying == nullptr && Common::Experiments::Enabled(Common::Experiments::ComputeUnlocked)) {
				entry->busy.store(true, std::memory_order_release);
				UnlockPrograms();
				refreshed = refresh(*entry, reused);
				LockPrograms();
				entry->busy.store(false, std::memory_order_release);
				lookup_key.stage           = stage;
				lookup_key.hash            = params.hash;
				lookup_key.user_data_count = params.user_data_count;
				lookup_key.code_size       = static_cast<uint32_t>(params.code.size());
				BuildStageStaticKey(input_info, lookup_key.static_state);
			} else {
				refreshed = refresh(*entry, reused);
			}
			if (!refreshed) return {};
			resource_hits += reused;
			materializations += !reused;
			if (memo_enabled && !reused) ++resource_misses[static_cast<size_t>(entry->resource_memo.LastMiss())];
			if (reuse_enabled && entry->last_permutation < entry->permutations.size()) {
				const auto& candidate = entry->permutations[entry->last_permutation];
				if (permutation_matches(*entry, candidate)) {
					++permutation_hits;
					input_info.stage = {.program = &candidate.program, .resources = &entry->resources};
					candidate.program.bindings.AdvancePushData(push_data_cursor);
					PrintStats(reuse_enabled);
					return candidate.handle;
				}
			}
			if (const auto permutation = std::ranges::find_if(
			        entry->permutations,
			        [&](const Permutation& candidate) { return permutation_matches(*entry, candidate); });
			    permutation != entry->permutations.end()) {
				entry->last_permutation = static_cast<size_t>(permutation - entry->permutations.begin());
				input_info.stage = {.program   = &permutation->program,
				                    .resources = &entry->resources};
				permutation->program.bindings.AdvancePushData(push_data_cursor);
				PrintStats(reuse_enabled);
				return permutation->handle;
			}
		}

		// A worker may be compiling this program: use it once it is there.
		if (WaitForCompile()) {
			return Get(params, input_info, push_data_cursor);
		}
		auto [options, stage_name] = MakeCompileOptions(stage, params, input_info);
		// The profile selects the SPIR-V validator rules (maintenance8 allows offset textures).
		options.profile = &profile;
		DumpShaderOriginal(stage_name, options.shader_hash, params.code);
		const auto push_data_start = push_data_cursor;
		ShaderRecompiler::ShaderSource source;
		if (entry == nullptr) source = ShaderRecompiler::PrepareShaderSource(params.code, options);
		// Unsupported GPU-selected callable targets cannot translate: skip the dispatch and
		// remember it, so later draws skip it without retranslating.
		if (source.unsupported_call_pc != UINT32_MAX) {
			PipelineCacheLog("!!! TEMPORARY COMPUTE DISPATCH SKIP !!! shader=0x{:016x} pc=0x{:08x} "
			                 "reason=unsupported GPU-selected callable target; rendering is incomplete",
			                 params.hash, source.unsupported_call_pc);
			programs.try_emplace(lookup_key, ShaderRecompiler::IR::ResourcePlan{}, nullptr)
			    .first->second.skip_dispatch = true;
			return {};
		}
		auto* current = entry == nullptr ? &source : entry->call_source.get();

		ShaderRecompiler::TranslateResult translated;
		if (current != nullptr && !current->calls.empty()) {
			if (entry == nullptr) ShaderRecompiler::RefreshShaderSource(*current, runtime);
			translated = ShaderRecompiler::TranslateProgram(current->linked->decoded, options);
			translated.program.source_reads = current->reads;
		} else if (current != nullptr) {
			translated = ShaderRecompiler::TranslateProgram(current->decoded, options);
		} else {
			translated = ShaderRecompiler::TranslateProgram(params.code, options);
		}
		if (translated.build_failed) {
			// NHL debugging: KYTY_DBG_SKIP_BAD_SHADERS=1 turned the CFG failure into a skipped draw.
			failed_shaders.emplace(params.hash, 0u);
			return {};
		}
		if (entry == nullptr) {
			auto retained = !source.calls.empty()
			                    ? std::make_unique<ShaderRecompiler::ShaderSource>(std::move(source))
			                    : nullptr;
			const auto found = programs.try_emplace(lookup_key,
			    ShaderRecompiler::IR::ExtractResourcePlan(translated.program), std::move(retained)).first;
			entry = &found->second;
			last = {&found->first, entry};
			if (!check_native_plan(*entry)) return {};
			bool reused = false;
			if (!refresh(*entry, reused)) return {};
			++materializations;
		} else if (source_changed) {
			// New callee: the plan's reads changed, so every plan-derived memo starts over.
			entry->resource_plan        = ShaderRecompiler::IR::ExtractResourcePlan(translated.program);
			entry->resource_memo        = ResourceMemo {};
			entry->specialization_cache = {};
			entry->delta                = {};
			entry->native_plan_checked  = false;
			entry->last_permutation     = std::numeric_limits<size_t>::max();
			if (!check_native_plan(*entry)) return {};
			bool reused = false;
			if (!refresh(*entry, reused)) return {};
			++materializations;
			if (const auto permutation = std::ranges::find_if(
			        entry->permutations,
			        [&](const Permutation& candidate) { return permutation_matches(*entry, candidate); });
			    permutation != entry->permutations.end()) {
				entry->last_permutation = static_cast<size_t>(permutation - entry->permutations.begin());
				input_info.stage = {.program = &permutation->program, .resources = &entry->resources};
				permutation->program.bindings.AdvancePushData(push_data_cursor);
				return permutation->handle;
			}
		}

        PipelineRecord::Program recorded;
        bool recording = record != nullptr && record->IsOpen() && replaying == nullptr &&
                         PipelineRecord::IsRecordableStage(stage) &&
                         !entry->call_source;
        if (recording) {
            recorded.stage = stage; recorded.hash = params.hash;
            recorded.shader_base = params.Base(); recorded.push_data_cursor = push_data_cursor;
            recorded.code.assign(params.code.begin(), params.code.end());
            recorded.back_code.assign(params.back_code.begin(), params.back_code.end());
            recorded.user_data.assign(user_data.begin(), user_data.end());
            if constexpr (std::is_same_v<InputInfo, ShaderVertexInputInfo>) recorded.vertex = input_info;
            else if constexpr (std::is_same_v<InputInfo, ShaderPixelInputInfo>) recorded.pixel = input_info;
            else recorded.compute = input_info;
            auto capture_runtime = runtime;
            capture_runtime.userdata = &recorded;
            capture_runtime.read_memory = runtime.read_memory == ReadShaderOrdinaryBacking
                ? CaptureOrdinaryBackingWords : CaptureRawWords;
            capture_runtime.read_specialization_memory = CaptureCleanWords;
            capture_runtime.try_read_memory_span = runtime.try_read_memory_span != nullptr
                ? (runtime.try_read_memory_span == ReadShaderNativeSpan
                       ? CaptureShaderSpan<false, true> : CaptureShaderSpan<false>) : nullptr;
            capture_runtime.try_read_specialization_span = runtime.try_read_specialization_span != nullptr
                ? CaptureShaderSpan<true> : nullptr;
            ShaderRecompiler::IR::ResourceSnapshot captured;
            ShaderRecompiler::IR::ResourceSpecialization captured_specialization;
            const PlanGuard plan_guard(*entry);
            recording = ShaderRecompiler::IR::MaterializeResources(entry->resource_plan, capture_runtime,
                                                                  captured, captured_specialization) &&
                        captured_specialization == entry->specialization;
        }
        entry->permutations.push_back(CompilePermutation(
		    stage_name, options, std::move(translated), entry->specialization, push_data_cursor,
		    entry->FunctionCode()));
		entry->last_permutation = entry->permutations.size() - 1;
		const auto& permutation = entry->permutations.back();
        if (recording) ordinals[permutation.handle.id] = record->AppendProgram(recorded);
		Store(lookup_key, params, input_info, push_data_start, permutation.specialization);
		// A program that links callees from guest memory gets no name: its code can differ per session.
		if (!entry->call_source) {
			uids[permutation.handle.id] = PermutationUid(lookup_key, permutation);
		}
		input_info.stage = {.program = &permutation.program, .resources = &entry->resources};
		permutation.program.bindings.AdvancePushData(push_data_cursor);

		std::array<size_t, static_cast<size_t>(ShaderType::TessellationEvaluation) + 1> counts {};
		for (const auto& [key, source]: programs) {
			counts[static_cast<size_t>(key.stage)] += source.permutations.size();
		}
		// Guest geometry shaders are compiled through the host mesh stage.
		std::printf("Shaders: VS %zu | PS %zu | CS %zu | GS %zu | LS %zu | HS %zu | TES %zu\n",
		            counts[static_cast<size_t>(ShaderType::Vertex)],
		            counts[static_cast<size_t>(ShaderType::Pixel)],
		            counts[static_cast<size_t>(ShaderType::Compute)],
		            counts[static_cast<size_t>(ShaderType::Mesh)],
		            counts[static_cast<size_t>(ShaderType::Local)],
		            counts[static_cast<size_t>(ShaderType::TessellationControl)],
		            counts[static_cast<size_t>(ShaderType::TessellationEvaluation)]);
		return permutation.handle;
	}
	void PrintStats(bool enabled) {
		static const bool stats = [] {
			const char* value = std::getenv("KYTY_PERF_STATS");
			return value != nullptr && value[0] == '1';
		}();
		if ((!stats && !resource_timing) || (lookups & 16383u) != 0) return;
		const auto now = std::chrono::steady_clock::now();
		if (now - last_stats < std::chrono::seconds(5)) return;
		if (stats) std::printf("NHL27PROGRAM: cache=%d lookups=%llu source_hits=%llu resource_hits=%llu materialize=%llu perm_hits=%llu\n",
		    enabled, static_cast<unsigned long long>(lookups), static_cast<unsigned long long>(source_hits),
		    static_cast<unsigned long long>(resource_hits), static_cast<unsigned long long>(materializations),
		    static_cast<unsigned long long>(permutation_hits));
		if (stats) {
			const auto spec = ShaderRecompiler::IR::GetResourceSpecializationCacheStats();
			std::printf("NHL27SPECCACHE: enabled=%d calls=%llu buffers=%llu/%llu images=%llu/%llu indirect_uncached=%llu\n",
			    Common::RuntimeFlags::Current().resource_spec_cache,
			    static_cast<unsigned long long>(spec.calls),
			    static_cast<unsigned long long>(spec.buffer_hits), static_cast<unsigned long long>(spec.buffer_misses),
			    static_cast<unsigned long long>(spec.image_hits), static_cast<unsigned long long>(spec.image_misses),
			    static_cast<unsigned long long>(spec.indirect_uncached));
		}
		if (stats && enabled) {
			std::printf("NHL27PROGRAMMISS: cold=%llu base=%llu regs=%llu groups=%llu read_failed=%llu memory_changed=%llu\n",
			    static_cast<unsigned long long>(resource_misses[static_cast<size_t>(ResourceMemo::Miss::Cold)]),
			    static_cast<unsigned long long>(resource_misses[static_cast<size_t>(ResourceMemo::Miss::ShaderBase)]),
			    static_cast<unsigned long long>(resource_misses[static_cast<size_t>(ResourceMemo::Miss::Registers)]),
			    static_cast<unsigned long long>(resource_misses[static_cast<size_t>(ResourceMemo::Miss::Workgroups)]),
			    static_cast<unsigned long long>(resource_misses[static_cast<size_t>(ResourceMemo::Miss::ReadFailed)]),
			    static_cast<unsigned long long>(resource_misses[static_cast<size_t>(ResourceMemo::Miss::MemoryChanged)]));
			if (ResourceMissDiag::Enabled()) {
				auto& d = ResourceMissDiag::Get();
				const auto get = [](const std::atomic<uint64_t>& v) {
					return static_cast<unsigned long long>(v.load(std::memory_order_relaxed));
				};
				std::printf("NHL27MISSDIAG: misses=%llu changed=1:%llu,2:%llu,3-4:%llu,5+:%llu same: images=%llu samplers=%llu "
				            "buffers=%llu buffers_ignoring_base=%llu flat_srt=%llu spec=%llu fill=%llu "
				            "all_but_buffer_base=%llu identical=%llu first_reg:",
				    get(d.misses), get(d.changed[0]), get(d.changed[1]), get(d.changed[2]), get(d.changed[3]),
				    get(d.same_images), get(d.same_samplers), get(d.same_buffers), get(d.same_buffers_masked),
				    get(d.same_flat), get(d.same_spec), get(d.same_fill), get(d.all_but_buffer_base), get(d.identical));
				for (size_t i = 0; i < d.first_index.size(); ++i) {
					if (get(d.first_index[i]) != 0) std::printf(" %zu=%llu", i, get(d.first_index[i]));
				}
				std::printf("\n");
			}
			const auto reuse_trace = GetResourceReuseTraceStats();
			if (reuse_trace.checked != 0 || reuse_trace.evictions != 0) {
				std::printf("NHL27REUSETRACE: evictions=%llu checked=%llu register_recur=%llu distance16=%llu distance32=%llu distance64=%llu distance128=%llu\n",
				    static_cast<unsigned long long>(reuse_trace.evictions), static_cast<unsigned long long>(reuse_trace.checked),
				    static_cast<unsigned long long>(reuse_trace.matched), static_cast<unsigned long long>(reuse_trace.distance16),
				    static_cast<unsigned long long>(reuse_trace.distance32), static_cast<unsigned long long>(reuse_trace.distance64),
				    static_cast<unsigned long long>(reuse_trace.distance128));
			}
			const auto tape = ShaderRecompiler::IR::GetSrtTapeStats();
			const auto filter = GetResourceHashFilterStats();
			if (filter.eligible != 0) {
				std::printf("NHL27RESOURCEFILTER: eligible=%llu rejected=%llu hash_match=%llu\n",
				    static_cast<unsigned long long>(filter.eligible),
				    static_cast<unsigned long long>(filter.rejected),
				    static_cast<unsigned long long>(filter.matched));
			}
			std::printf("NHL27SRTTAPE: runs=%llu failed=%llu walker=%llu built=%llu unsupported=%llu ops=%llu cfg_roots=%llu cfg_fallback=%llu cfg_checked=%llu cfg_matched=%llu cfg_mismatch=%llu cfg_inconclusive=%llu trace_hits=%llu trace_misses=%llu trace_recorded=%llu\n",
			    static_cast<unsigned long long>(tape.runs),
			    static_cast<unsigned long long>(tape.failed),
			    static_cast<unsigned long long>(tape.walker),
			    static_cast<unsigned long long>(tape.built),
			    static_cast<unsigned long long>(tape.unsupported),
			    static_cast<unsigned long long>(tape.ops),
			    static_cast<unsigned long long>(tape.cfg_runs),
			    static_cast<unsigned long long>(tape.cfg_fallback),
			    static_cast<unsigned long long>(tape.cfg_checked),
			    static_cast<unsigned long long>(tape.cfg_matched),
			    static_cast<unsigned long long>(tape.cfg_mismatch),
			    static_cast<unsigned long long>(tape.cfg_inconclusive),
			    static_cast<unsigned long long>(tape.cfg_trace_hits),
			    static_cast<unsigned long long>(tape.cfg_trace_misses),
			    static_cast<unsigned long long>(tape.cfg_trace_recorded));
		}
		if (resource_timing) {
			std::vector<std::pair<const ProgramKey*, SourceEntry*>> measured;
			uint64_t total_ns = 0;
			for (auto& [key, source]: programs) {
				total_ns += source.refresh_ns;
				if (source.refresh_calls != 0) measured.emplace_back(&key, &source);
			}
			std::ranges::sort(measured, {}, [](const auto& item) {
				return UINT64_MAX - item.second->refresh_ns;
			});
			std::printf("NHL27RESOURCE: window=%.2f s refresh=%.2f ms sources=%zu\n",
			    std::chrono::duration<double>(now - last_stats).count(), total_ns / 1e6, measured.size());
			for (size_t i = 0; i < std::min<size_t>(15, measured.size()); ++i) {
				const auto& [key, source] = measured[i];
				const auto& plan = source->resource_plan;
				const auto batches = std::ranges::count_if(plan.srt_batch_counts, [](uint32_t count) { return count > 1; });
				std::printf("NHL27RESOURCE: hash=%016llx stage=%u ms=%.2f n=%llu hits=%llu avg=%.2f us values=%zu srt=%zu sources=%zu flat=%zu batch_starts=%zu\n",
				    static_cast<unsigned long long>(key->hash), static_cast<unsigned>(key->stage),
				    source->refresh_ns / 1e6, static_cast<unsigned long long>(source->refresh_calls),
				    static_cast<unsigned long long>(source->refresh_hits),
				    source->refresh_ns / 1e3 / source->refresh_calls, plan.value_storage.size(),
				    plan.srt_reads.size(), plan.descriptor_sources.size(), source->resources.flattened_srt.size(), static_cast<size_t>(batches));
			}
			for (const auto& item: measured) {
				item.second->refresh_ns = item.second->refresh_calls = item.second->refresh_hits = 0;
			}
			// Diagnostic A/B control runs on the sole cache-owning GPU thread. Changing
			// policy invalidates memo states and retains compiled shaders/pipelines.
			if (!cache_control_file.empty()) {
				unsigned capacity = 0;
				std::ifstream control(cache_control_file);
				if (control >> capacity && (capacity == 1 || capacity == 16)) {
					if (capacity != cache_control_capacity) {
						size_t changed = 0;
						// The merged resource memo keeps one state per shader; capacity is informational.
						cache_control_capacity = capacity;
						std::printf("NHL27RESOURCE: cache_capacity=%u changed=%zu\n", capacity, changed);
					}
					unsigned batch = 0;
					if (control >> batch && batch <= 1 && (batch != batch_reads || !batch_policy_reported)) {
						batch_reads = batch != 0;
						batch_policy_reported = true;
						std::printf("NHL27RESOURCE: batch_reads=%u\n", batch);
					}
				}
			}
		}
		last_stats = now;
		std::fflush(stdout);
	}

	// Runtime experiment SrtBatchReads (KYTY_EXPERIMENT_FILE) switches scalar read batching inside
	// one match; compiled shaders and pipelines are kept.
	void ApplyExperiments() {
		constexpr uint32_t Bits = Common::Experiments::SrtBatchReads;
		const uint32_t mask = static_cast<uint32_t>(Common::Experiments::Mask() & Bits);
		if (mask == applied_experiments) return;
		applied_experiments = mask;
		batch_reads = env_batch_reads || (mask & Common::Experiments::SrtBatchReads) != 0;
		std::printf("NHL27RESOURCE: experiments batch_reads=%d\n", batch_reads ? 1 : 0);
	}

	ProgramCache(GraphicContext& graphics, ShaderRecompiler::IR::ImageHeapSource* image_heap)
	    : graphics(graphics), image_heap(image_heap),
	      // AMD GPUs (vendor 0x1002) run NMin/NMax as v_min/v_max, which give the guest's NaN and
	      // signed-zero results; GLSL.std.450 alone does not order -0 below +0.
	      profile {.maintenance8 = graphics.maintenance8_enabled,
		           .native_float_min_max =
		               graphics.physical_device_properties.vendorID == 0x1002u,
		           .fence_joins_workgroup = graphics.fence_joins_workgroup} {
		lookup_key.static_state.reserve(MaxStaticKeyWords);
		ahead_key.static_state.reserve(MaxStaticKeyWords);
		const char* timing = std::getenv("KYTY_PERF_RESOURCE_TIMING");
		resource_timing = timing != nullptr && timing[0] == '1';
		// Default on: only an explicit KYTY_SRT_BATCH_READS=0 disables it. env_batch_reads (an
		// explicit 1) keeps it on when a KYTY_EXPERIMENT_FILE mask turns the bit off.
		const char* batch = std::getenv("KYTY_SRT_BATCH_READS");
		batch_reads = Common::Experiments::Enabled(Common::Experiments::SrtBatchReads);
		env_batch_reads = batch != nullptr && batch[0] == '1';
		if (resource_timing) {
			if (const char* path = std::getenv("KYTY_RESOURCE_CACHE_CONTROL_FILE")) cache_control_file = path;
		}
	}
	~ProgramCache() {
		StopWorkers();
		for (const auto& [key, entry]: programs) {
			(void)key;
			for (const auto& permutation: entry.permutations) {
				graphics.device.destroyShaderModule(permutation.handle.module, nullptr);
				delete permutation.handle.spirv;
			}
		}
	}

	std::unordered_map<ProgramKey, SourceEntry, ProgramKeyHash> programs;
	ProgramKey                                                  lookup_key;
	ProgramKey                                                  ahead_key; // resolve thread (GetAheadUnlocked)
	struct LastSource { const ProgramKey* key = nullptr; SourceEntry* source = nullptr; };
	std::array<LastSource, static_cast<size_t>(ShaderType::TessellationEvaluation) + 1> last_sources {};
	uint64_t lookups = 0, source_hits = 0, resource_hits = 0, materializations = 0, permutation_hits = 0;
	bool resource_timing = false;
	bool batch_reads = false;
	bool env_batch_reads = false;
	uint32_t applied_experiments = 0;
	bool batch_policy_reported = false;
	std::string cache_control_file;
	unsigned cache_control_capacity = 0;
	std::array<uint64_t, static_cast<size_t>(ResourceMemo::Miss::Count)> resource_misses {};
	std::chrono::steady_clock::time_point last_stats = std::chrono::steady_clock::now();
    PipelineRecord::RecordFile* record = nullptr;
    const PipelineRecord::Program* replaying = nullptr;
    std::unordered_map<uint64_t, uint32_t> ordinals;
    uint32_t Ordinal(uint64_t id) const {
        const auto found = ordinals.find(id);
        return found == ordinals.end() ? PipelineRecord::NoProgram : found->second;
    }

	// Pipeline store: the name of a permutation in every session, by handle id (handle ids are
	// per session). Under the program lock.
	std::unordered_map<uint64_t, uint64_t> uids;

	template <typename... Fields>
	static void PutUidFields(std::vector<uint8_t>& out, const Fields&... fields) {
		const auto put = [&out](const auto& field) {
			using Field = std::remove_cvref_t<decltype(field)>;
			static_assert(std::is_arithmetic_v<Field> || std::is_enum_v<Field>);
			if constexpr (std::is_same_v<Field, bool>) {
				out.push_back(field ? 1 : 0);
			} else {
				const auto* bytes = reinterpret_cast<const uint8_t*>(&field);
				out.insert(out.end(), bytes, bytes + sizeof(Field));
			}
		};
		(put(fields), ...);
	}

	// Hashes what makes a permutation this permutation: the program key, where its push data
	// starts and its specialization (what the lookups compare). Member by member, because the
	// structures have padding. Each structured binding names every member, so a member added
	// later does not compile until it is hashed here.
	static uint64_t PermutationUid(const ProgramKey& key, const Permutation& permutation) {
		std::vector<uint8_t> bytes;
		PutUidFields(bytes, key.stage, key.hash, key.user_data_count, key.code_size,
		             static_cast<uint32_t>(key.static_state.size()));
		for (const auto word: key.static_state) {
			PutUidFields(bytes, word);
		}
		PutUidFields(bytes, permutation.program.bindings.push_data_start_dword);
		const auto& specialization = permutation.specialization;
		PutUidFields(bytes, static_cast<uint32_t>(specialization.buffers.size()),
		             static_cast<uint32_t>(specialization.images.size()),
		             static_cast<uint32_t>(specialization.samplers.size()));
		for (const auto& buffer: specialization.buffers) {
			const auto& [stride, format, swizzle, zero_stride_oob, scalar_empty, root, offset,
			             iterations] = buffer;
			PutUidFields(bytes, stride, format, swizzle, zero_stride_oob, scalar_empty, root, offset,
			             iterations);
		}
		for (const auto& image: specialization.images) {
			const auto& [numeric_class, dimension, mip_count, conversion_format, swizzle, root,
			             offset, iterations, table, table_capacity, table_offset, table_mask, cube,
			             fmask, heap] = image;
			PutUidFields(bytes, numeric_class, dimension, mip_count, conversion_format, swizzle, root,
			             offset, iterations, table, table_capacity, table_offset, table_mask, cube,
			             fmask, heap);
		}
		for (const auto& sampler: specialization.samplers) {
			const auto& [root, offset, iterations] = sampler;
			PutUidFields(bytes, root, offset, iterations);
		}
		return XXH3_64bits(bytes.data(), bytes.size());
	}
	// NHL debugging: shader hash -> number of skip warnings printed.
	std::unordered_map<uint64_t, uint32_t>                      failed_shaders;
	std::atomic_uint64_t                                        next_shader_id {0};

	// Graphics programs compiled on worker threads: the resolve thread queues the programs and
	// permutations its draws miss, so the shaders of a new area compile in parallel instead of
	// one after another on the execution thread. Workers only add programs; the execution
	// thread still resolves every draw itself and compiles what they did not add.
	struct CompileJob {
		ProgramKey                                                  key;
		ShaderType                                                  stage = ShaderType::Vertex;
		ShaderParams                                                params;
		std::unique_ptr<ShaderVertexInputInfo>                      vertex;
		std::unique_ptr<ShaderPixelInputInfo>                       pixel;
		std::unique_ptr<ShaderComputeInputInfo>                     compute;
		uint32_t                                                    push_data_cursor = 0;
		std::optional<ShaderRecompiler::IR::ResourceSpecialization> specialization;
		// A program of an earlier session: params.code points here, and it is not stored again.
		std::vector<uint32_t>                                       code;
		std::vector<uint32_t>                                       back_code;
		bool                                                        stored = false;
		// A program of the shader record (QueueReplay): its guest reads come from the record.
		const PipelineRecord::Program*                              replay = nullptr;
	};
	// Common::Thread::CompileWorkerCount gives the number of workers (6 up to 8 cores).

	// KYTY_ASYNC_COMPUTE_PIPELINES=1 (default off; 2026-11-19): the resolve thread also queues the
	// compute programs and permutations its direct dispatches miss, and the worker that compiles
	// one creates its pipeline too (owner->CreateComputePipelineOnWorker), so a new area's compute
	// pipelines build in parallel instead of one after another on the execution thread, which
	// waits for them in WaitForCompile. Off: exactly the earlier path.
	//
	// Indirect dispatches (2026-12-30; KYTY_ASYNC_INDIRECT_COMPUTE=0 turns it off) are queued too.
	// Their group counts are not known ahead, so the worker materializes with zero counts, as the
	// execution thread does for an indirect dispatch: a program whose resources need a count
	// fails to materialize there and stays with the execution thread, every other program gets
	// the same specialization. Before, a new area's chain of indirect dispatches (20 and more
	// new programs in one frame while a game loads) compiled one by one on the execution thread,
	// about a second each with the other cores idle: no picture for over 20 s, and the game's
	// own Heartbeat watchdog fired (crash reports 221, 223, 230, 235).
	PipelineCache* owner          = nullptr;
	bool           async_compute  = false;
	bool           async_indirect = true;

	template <typename InputInfo>
	[[nodiscard]] bool QueueAllowed(const InputInfo& input_info, bool indirect_dispatch = false) const {
		if constexpr (std::is_same_v<InputInfo, ShaderComputeInputInfo>) {
			if (!async_compute) {
				return false;
			}
			if (std::ranges::find(input_info.workgroup_counts, 0u) == std::end(input_info.workgroup_counts)) {
				return true;
			}
			// An indirect dispatch: only a shader that sizes a table by its group counts needs them to
			// compile. That compile ends without a permutation, and the program is not queued again.
			return async_indirect && (indirect_dispatch || s_ahead_mode == 2) && !indirect_failed.contains(lookup_key);
		} else {
			(void)input_info;
			(void)indirect_dispatch;
			return true;
		}
	}

	std::atomic_flag* program_lock = nullptr;
	// Under the program lock: programs a worker is compiling, with their number of jobs.
	std::unordered_map<ProgramKey, uint32_t, ProgramKeyHash> in_flight;
	// Under the program lock: compute programs that cannot be compiled without their group counts.
	std::unordered_set<ProgramKey, ProgramKeyHash> indirect_failed;
	// KYTY_COMPILE_URGENT_FIRST=1 (default off; 2026-11-19): the workers take the jobs of draws the
	// resolve thread has just seen before the start-up backlog of the store, and the execution
	// thread no longer waits behind queued jobs (WaitForCompile). Off: one first-in-first-out
	// queue, as before.
	CompileQueue<ProgramKey, CompileJob, ProgramKeyHash> queue;
	bool                                           urgent_first = false;
	// Jobs of the store (LoadStore) not finished yet: the late graphics pipelines wait for them
	// (KYTY_ASYNC_GRAPHICS_PIPELINES), with either queue mode.
	std::atomic<size_t>                            stored_pending {0};
	// Start-up diagnosis (NHL27WARMUPJOBS): the time of the compile jobs and the slowest ones.
	struct SlowJob {
		uint64_t ns    = 0;
		uint64_t hash  = 0;
		int      stage = 0;
	};
	std::atomic<uint64_t>  job_ns_total {0};
	std::atomic<uint64_t>  job_count_total {0};
	std::mutex             slow_jobs_mutex;
	std::array<SlowJob, 6> slow_jobs {};
	void NoteJobTime(uint64_t ns, uint64_t hash, int stage) {
		job_ns_total.fetch_add(ns, std::memory_order_relaxed);
		job_count_total.fetch_add(1, std::memory_order_relaxed);
		if (ns < 20'000'000) {
			return;
		}
		const std::lock_guard lock(slow_jobs_mutex);
		auto&                 least = *std::ranges::min_element(slow_jobs, {}, &SlowJob::ns);
		if (ns > least.ns) {
			least = {.ns = ns, .hash = hash, .stage = stage};
		}
	}
	std::vector<std::jthread>                      workers;
	// Start-up only: extra threads that take compile jobs until the shader start-up has ended
	// (KYTY_STARTUP_HELPERS). The start-up is CPU work (46 CPU-seconds for 2484 jobs, 2026-12-13);
	// in play the workers alone stay, so the game keeps its CPU time.
	std::vector<std::jthread>                      startup_helpers;
	std::atomic_bool                               startup_done {false};
	// Execution thread (NHL27COMPILEQ).
	uint64_t                                       waited_running = 0;
	uint64_t                                       queue_events   = 0;
	std::chrono::steady_clock::time_point          queue_logged {};

	void LockPrograms() {
		if (!program_lock->test_and_set(std::memory_order_acquire)) {
			return;
		}
		const bool stats = StageStats::Enabled();
		const auto start = stats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
		do {
			while (program_lock->test(std::memory_order_relaxed)) {
				Common::SpinPause();
			}
		} while (program_lock->test_and_set(std::memory_order_acquire));
		if (stats && StageStats::ProgramLockCounter() != StageStats::CounterCount) {
			StageStats::Add(StageStats::ProgramLockCounter(), start);
		}
	}
	void UnlockPrograms() { program_lock->clear(std::memory_order_release); }

	// Resolve threads: the program the draw being resolved queued (AwaitAheadPrograms).
	inline static thread_local std::optional<ProgramKey> ahead_queued;

	// Under the program lock (resolve thread).
	template <typename InputInfo>
	void QueueCompile(ShaderType stage, const ShaderParams& params, const InputInfo& input_info,
	                  uint32_t                                            push_data_cursor,
	                  const ShaderRecompiler::IR::ResourceSpecialization* specialization) {
		ahead_queued = lookup_key;
		if (in_flight.contains(lookup_key)) {
			// A draw needs a program of the store that still waits in the backlog: compile it
			// before the rest of the backlog (nothing happens with one queue class).
			if (urgent_first) {
				queue.Promote(lookup_key, CompileLevel::Live);
			}
			return;
		}
		auto job              = std::make_unique<CompileJob>();
		job->key              = lookup_key;
		job->stage            = stage;
		job->params           = params;
		job->push_data_cursor = push_data_cursor;
		if (specialization != nullptr) {
			job->specialization = *specialization;
		}
		if constexpr (std::is_same_v<InputInfo, ShaderVertexInputInfo>) {
			job->vertex = std::make_unique<ShaderVertexInputInfo>(input_info);
		} else if constexpr (std::is_same_v<InputInfo, ShaderComputeInputInfo>) {
			job->compute = std::make_unique<ShaderComputeInputInfo>(input_info);
			job->compute->stage = {};
		} else {
			job->pixel = std::make_unique<ShaderPixelInputInfo>(input_info);
		}
		in_flight[lookup_key]++;
		queue.Push(lookup_key, std::move(job), CompileClass::Live);
	}

	// Execution thread (NHL27COMPILEQ): the first 20 events, then at most every 2 s.
	void LogCompileQueue() {
		const auto now = std::chrono::steady_clock::now();
		if (++queue_events > 20 && now - queue_logged < std::chrono::seconds(2)) {
			return;
		}
		queue_logged     = now;
		const auto stats = queue.Stats();
		std::printf("NHL27COMPILEQ: taken=%llu promoted=%llu waited_running=%llu live_max=%zu live_left=%zu "
		            "stored_left=%zu\n",
		            static_cast<unsigned long long>(stats.taken), static_cast<unsigned long long>(stats.promoted),
		            static_cast<unsigned long long>(waited_running), stats.live_max, stats.live_left,
		            stats.stored_left);
	}

	// Execution thread, under the program lock: waits without the lock until no worker compiles
	// the program of lookup_key. False when none did (the caller then compiles it).
	bool WaitForCompile() {
		if (!in_flight.contains(lookup_key)) {
			return false;
		}
		const auto key = lookup_key;
		if (urgent_first) {
			// The job still waits for a free worker: this thread compiles the program itself
			// (the caller's own path, with the state of the draw it has in hand) instead of
			// waiting behind the jobs in front of it. A live job is the only job of its key
			// (QueueCompile queues none for a key in flight), so the key leaves in_flight. The
			// job is not run here: it reads guest memory as the resolve thread does (ahead) and
			// may then wait for this thread.
			if (const auto job = queue.Take(key); job != nullptr) {
				if (const auto job_count = in_flight.find(key); --job_count->second == 0) {
					in_flight.erase(job_count);
				}
				LogCompileQueue();
				return false;
			}
			// Jobs of the store are never dropped (several share a program, and compiling one
			// here would store its record again): they go in front of every other job.
			if (queue.Promote(key, CompileLevel::Urgent) == 0) {
				waited_running++;
			}
			LogCompileQueue();
		}
		const Common::HitchWhy::Span hitch_span(Common::HitchWhy::Cause::CompileWait);
		do {
			UnlockPrograms();
			// A worker that faults on a GPU-written page of the shader code waits for this
			// thread to read the page back (a menu deadlock on NHL 27).
			GuestGpu::ServiceUrgentCommands();
			std::this_thread::yield();
			LockPrograms();
		} while (in_flight.contains(key));
		return true;
	}

	template <typename InputInfo>
	void RunCompileJob(CompileJob& job, InputInfo& input_info) {
		const auto job_begin = std::chrono::steady_clock::now();
		std::optional<ShaderRecompiler::IR::ResourceSpecialization> stored_specialization;
		std::optional<Permutation>                        permutation;
		std::optional<ShaderRecompiler::IR::ResourcePlan> plan;
		try {
			Common::SoftExitScope soft_exit(true);
			auto [options, stage_name] = MakeCompileOptions(job.stage, job.params, input_info);
			options.profile              = &profile;
			// SWAPPC programs link the functions they call from guest memory: the execution
			// thread compiles them.
			auto source = ShaderRecompiler::PrepareShaderSource(job.params.code, options);
			if (!source.calls.empty()) {
				throw Common::SoftExitError("SWAPPC program");
			}
			// The execution thread marks such a compute program to skip its dispatches; a
			// permutation added here would run them instead (KYTY_ASYNC_COMPUTE_PIPELINES).
			if constexpr (std::is_same_v<InputInfo, ShaderComputeInputInfo>) {
				if (source.unsupported_call_pc != UINT32_MAX) {
					throw Common::SoftExitError("unsupported GPU-selected callable target");
				}
			}
			auto translated = ShaderRecompiler::TranslateProgram(source.decoded, options);
			if (translated.build_failed) {
				throw Common::SoftExitError("shader CFG build failed");
			}
			plan                = ShaderRecompiler::IR::ExtractResourcePlan(translated.program);
			auto specialization = job.specialization;
			if (!specialization) {
				GuestReadLog                           reads;
				ShaderRecompiler::IR::ResourceSnapshot resources;
				specialization.emplace();
				ShaderRecompiler::IR::SrtRuntime runtime {
				    .user_data =
				        std::span(job.params.user_data).first(job.params.user_data_count),
				    .shader_base                = job.params.Base(),
				    .read_memory                = ReadAheadPlain,
				    .userdata                   = &reads,
				    .read_specialization_memory = ReadAheadStrict,
				};
				// As the execution thread materializes compute programs. An indirect dispatch has
				// zero counts here and there: a program that needs one is left to that thread.
				if constexpr (std::is_same_v<InputInfo, ShaderComputeInputInfo>) {
					runtime.workgroup_counts = input_info.workgroup_counts;
				}
				if (job.replay != nullptr) {
					// As Get reads with `replaying` set.
					runtime.read_memory                = ReplayRawWords;
					runtime.read_specialization_memory = ReplayCleanWords;
					runtime.userdata       = const_cast<PipelineRecord::Program*>(job.replay);
					runtime.allow_compiled = false;
					if constexpr (std::is_same_v<InputInfo, ShaderComputeInputInfo>) {
						runtime.indirect_args_address = input_info.indirect_args_address;
					}
				}
				if (!ShaderRecompiler::IR::MaterializeResources(*plan, runtime, resources,
				                                                *specialization)) {
					specialization.reset();
				}
			}
			if (specialization) {
				permutation =
				    CompilePermutation(stage_name, options, std::move(translated),
				                       std::move(*specialization), job.push_data_cursor, {});
			}
		} catch (const Common::SoftExitError&) {
			// The execution thread compiles the program itself and reports the error.
			permutation.reset();
		}
		// KYTY_ASYNC_COMPUTE_PIPELINES: the pipeline of a new compute permutation, created before
		// the program is published, so the execution thread's WaitForCompile covers both. Programs
		// of the store (job.stored) are left to PrebuildPipelines. A failed create leaves the
		// pipeline to the execution thread, which reports the error.
		std::unique_ptr<PipelineCache::Pipeline> compute_pipeline;
		if constexpr (std::is_same_v<InputInfo, ShaderComputeInputInfo>) {
			if (permutation && async_compute && !job.stored && owner != nullptr) {
				static const ShaderRecompiler::IR::ResourceSnapshot no_resources {};
				ShaderComputeInputInfo pipeline_info = input_info;
				pipeline_info.stage = {.program = &permutation->program, .resources = &no_resources};
				compute_pipeline    = owner->CreateComputePipelineOnWorker(pipeline_info, permutation->handle.module);
			}
		}
		const uint64_t uid = permutation ? PermutationUid(job.key, *permutation) : 0;
		LockPrograms();
		if (permutation) {
			auto entry = programs.find(job.key);
			if (entry == programs.end()) {
				entry = programs.try_emplace(job.key, std::move(*plan), nullptr).first;
			}
			auto&       permutations = entry->second.permutations;
			const auto& layout       = permutation->program.bindings;
			const bool  known = std::ranges::any_of(permutations, [&](const Permutation& other) {
				return other.specialization == permutation->specialization &&
				       other.program.bindings.push_data_start_dword == layout.push_data_start_dword;
			});
			if (known) {
				graphics.device.destroyShaderModule(permutation->handle.module, nullptr);
				delete permutation->handle.spirv;
			} else {
				if (store != nullptr && !job.stored) {
					stored_specialization = permutation->specialization;
				}
				permutations.push_back(std::move(*permutation));
				uids[permutations.back().handle.id] = uid;
				// Published before in_flight lets the execution thread look for it.
				if (compute_pipeline != nullptr) {
					owner->PublishComputePipeline(permutations.back().handle.id, std::move(compute_pipeline));
				}
			}
		}
		if constexpr (std::is_same_v<InputInfo, ShaderComputeInputInfo>) {
			if (uid == 0 && !job.stored && input_info.workgroup_counts[0] == 0) {
				indirect_failed.insert(job.key);
			}
		}
		if (const auto job_count = in_flight.find(job.key); --job_count->second == 0) {
			in_flight.erase(job_count);
		}
		UnlockPrograms();
		if (compute_pipeline != nullptr) {
			// The permutation was known already (its module is destroyed above).
			owner->DestroyPipeline(*compute_pipeline);
		}
		if (stored_specialization) {
			Store(job.key, job.params, input_info, job.push_data_cursor, *stored_specialization);
		}
		NoteJobTime(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
		                                      std::chrono::steady_clock::now() - job_begin)
		                                      .count()),
		            job.params.hash, static_cast<int>(job.stage));
		if (job.stored) {
			stored_pending.fetch_sub(1, std::memory_order_release);
		}
	}

	void CompileWorker(const std::stop_token& stop) {
		KYTY_PROFILER_THREAD("Thread_ShaderCompile");
		for (;;) {
			// Stop() wakes every worker; the stop token is not used.
			(void)stop;
			const auto job = queue.Pop();
			if (job == nullptr) {
				return;
			}
			if (job->vertex != nullptr) {
				RunCompileJob(*job, *job->vertex);
			} else if (job->pixel != nullptr) {
				RunCompileJob(*job, *job->pixel);
			} else {
				RunCompileJob(*job, *job->compute);
			}
		}
	}

	// A start-up helper: as a worker, but it never sleeps in the queue and it ends with the start-up.
	void StartupHelper() {
		KYTY_PROFILER_THREAD("Thread_ShaderStartup");
		for (;;) {
			const auto job = queue.TryPop();
			if (job == nullptr) {
				if (startup_done.load(std::memory_order_acquire)) {
					return;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
				continue;
			}
			if (job->vertex != nullptr) {
				RunCompileJob(*job, *job->vertex);
			} else if (job->pixel != nullptr) {
				RunCompileJob(*job, *job->pixel);
			} else {
				RunCompileJob(*job, *job->compute);
			}
		}
	}

	// The shader start-up has ended (or the cache closes): the helpers finish their job and end.
	void EndStartup() {
		startup_done.store(true, std::memory_order_release);
		startup_helpers.clear();
	}

	// Start-up: true once the workers have compiled every queued program (the store's).
	bool WaitIdle(std::chrono::milliseconds limit) {
		const auto end = std::chrono::steady_clock::now() + limit;
		for (;;) {
			bool idle = queue.Empty();
			if (idle) {
				LockPrograms();
				idle = in_flight.empty();
				UnlockPrograms();
			}
			if (idle) {
				return true;
			}
			if (std::chrono::steady_clock::now() >= end) {
				return false;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
	}

	std::unique_ptr<ProgramStore> store;

	template <typename InputInfo>
	void Store(const ProgramKey& key, const ShaderParams& params, const InputInfo& input_info,
	           uint32_t                                            push_data_cursor,
	           const ShaderRecompiler::IR::ResourceSpecialization& specialization) {
		if (store == nullptr || replaying != nullptr) {
			return;
		}
		StoredProgram program;
		program.stage           = key.stage;
		program.hash            = key.hash;
		program.user_data_count = key.user_data_count;
		program.code_size       = key.code_size;
		program.static_state    = key.static_state;
		program.code.assign(params.code.begin(), params.code.end());
		program.back_code.assign(params.back_code.begin(), params.back_code.end());
		program.user_data        = params.user_data;
		program.push_data_cursor = push_data_cursor;
		program.specialization   = specialization;
		auto info                = input_info;
		info.stage               = {};
		program.input_info.resize(sizeof(info));
		std::memcpy(program.input_info.data(), &info, sizeof(info));
		store->Append(program);
	}

	template <typename InputInfo>
	static std::unique_ptr<InputInfo> LoadInputInfo(const std::vector<uint8_t>& bytes) {
		if (bytes.size() != sizeof(InputInfo)) {
			return nullptr;
		}
		auto info = std::make_unique<InputInfo>();
		std::memcpy(info.get(), bytes.data(), sizeof(InputInfo));
		info->stage = {};
		return info;
	}

	// Start-up: true when the permutation of this record program is compiled already (most are,
	// from the program store). It makes the match Get makes. A wrong "false" costs a second
	// compile on a worker; a wrong "true" leaves the program to the warm-up's Get.
	template <typename InputInfo>
	bool ReplayKnown(const PipelineRecord::Program& source, ShaderType stage, const ShaderParams& params,
	                 const InputInfo& input_info) {
		ProgramKey key;
		key.stage           = stage;
		key.hash            = params.hash;
		key.user_data_count = params.user_data_count;
		key.code_size       = static_cast<uint32_t>(params.code.size());
		BuildStageStaticKey(input_info, key.static_state);
		bool known = false;
		LockPrograms();
		if (const auto entry = programs.find(key); entry != programs.end() && !entry->second.call_source) {
			ShaderRecompiler::IR::ResourceSnapshot       resources;
			ShaderRecompiler::IR::ResourceSpecialization specialization;
			ShaderRecompiler::IR::SrtRuntime             runtime {
			    .user_data                  = std::span(params.user_data).first(params.user_data_count),
			    .shader_base                = params.Base(),
			    .read_memory                = ReplayRawWords,
			    .userdata                   = const_cast<PipelineRecord::Program*>(&source),
			    .read_specialization_memory = ReplayCleanWords,
			};
			runtime.allow_compiled = false;
			if constexpr (std::is_same_v<InputInfo, ShaderComputeInputInfo>) {
				runtime.workgroup_counts      = input_info.workgroup_counts;
				runtime.indirect_args_address = input_info.indirect_args_address;
			}
			try {
				Common::SoftExitScope soft_exit(true);
				if (ShaderRecompiler::IR::MaterializeResources(entry->second.resource_plan, runtime, resources,
				                                                specialization)) {
					known = std::ranges::any_of(entry->second.permutations, [&](const Permutation& candidate) {
						const auto& layout = candidate.program.bindings;
						return layout.push_data_start_dword ==
						           ShaderRecompiler::IR::PushData::StartFor(source.push_data_cursor,
						                                                    layout.ShaderDataDwords()) &&
						       candidate.specialization == specialization;
					});
				}
			} catch (const Common::SoftExitError&) {
				known = false;
			}
		}
		UnlockPrograms();
		return known;
	}

	// Start-up: queues a program of the shader record (the warm-up) to the workers, as LoadStore
	// queues the stored programs. The key is the one Get builds for the same record, so the
	// warm-up's Get finds the program compiled. It is not stored (Get does not store a replay).
	template <typename InputInfo>
	void QueueReplay(const PipelineRecord::Program& source, ShaderType stage, const ShaderParams& params,
	                 const InputInfo& input_info) {
		auto job                 = std::make_unique<CompileJob>();
		job->key.stage           = stage;
		job->key.hash            = params.hash;
		job->key.user_data_count = params.user_data_count;
		job->key.code_size       = static_cast<uint32_t>(params.code.size());
		BuildStageStaticKey(input_info, job->key.static_state);
		job->stage            = stage;
		job->params           = params;
		job->push_data_cursor = source.push_data_cursor;
		job->replay           = &source;
		job->stored           = true;
		if constexpr (std::is_same_v<InputInfo, ShaderVertexInputInfo>) {
			job->vertex        = std::make_unique<ShaderVertexInputInfo>(input_info);
			job->vertex->stage = {};
		} else if constexpr (std::is_same_v<InputInfo, ShaderComputeInputInfo>) {
			job->compute        = std::make_unique<ShaderComputeInputInfo>(input_info);
			job->compute->stage = {};
		} else {
			job->pixel        = std::make_unique<ShaderPixelInputInfo>(input_info);
			job->pixel->stage = {};
		}
		LockPrograms();
		in_flight[job->key]++;
		UnlockPrograms();
		const auto& key = job->key;
		stored_pending.fetch_add(1, std::memory_order_relaxed);
		queue.Push(key, std::move(job), CompileClass::Stored);
	}

	// Queues the programs of earlier sessions to the workers (before any draw runs).
	void LoadStore(const std::filesystem::path& path) {
		store = std::make_unique<ProgramStore>();
		auto programs = store->Open(path);
		size_t queued = 0;
		for (auto& program: programs) {
			auto job   = std::make_unique<CompileJob>();
			job->key   = {.stage           = program.stage,
			              .hash            = program.hash,
			              .user_data_count = program.user_data_count,
			              .code_size       = program.code_size,
			              .static_state    = std::move(program.static_state)};
			job->stage = program.stage;
			switch (program.stage) {
				case ShaderType::Pixel:
					job->pixel = LoadInputInfo<ShaderPixelInputInfo>(program.input_info);
					break;
				case ShaderType::Compute:
					job->compute = LoadInputInfo<ShaderComputeInputInfo>(program.input_info);
					break;
				case ShaderType::Vertex:
				case ShaderType::Mesh:
				case ShaderType::Local:
				case ShaderType::TessellationControl:
				case ShaderType::TessellationEvaluation:
					job->vertex = LoadInputInfo<ShaderVertexInputInfo>(program.input_info);
					break;
				default: break;
			}
			if (job->vertex == nullptr && job->pixel == nullptr && job->compute == nullptr) {
				continue;
			}
			// The input info must give the stored key (and be in range for building it).
			if ((job->vertex != nullptr &&
			     (job->vertex->resources_num < 0 ||
			      job->vertex->resources_num > ShaderVertexInputInfo::RES_MAX ||
			      job->vertex->buffers_num < 0 ||
			      job->vertex->buffers_num > ShaderVertexInputInfo::RES_MAX)) ||
			    (job->pixel != nullptr &&
			     job->pixel->input_num > std::size(job->pixel->interpolator_settings))) {
				continue;
			}
			std::vector<uint32_t> static_state;
			if (job->vertex != nullptr) {
				BuildStageStaticKey(*job->vertex, static_state);
			} else if (job->pixel != nullptr) {
				BuildStageStaticKey(*job->pixel, static_state);
			} else {
				BuildStageStaticKey(*job->compute, static_state);
			}
			if (static_state != job->key.static_state) {
				continue;
			}
			job->code                   = std::move(program.code);
			job->back_code              = std::move(program.back_code);
			job->params.code            = job->code;
			job->params.back_code       = job->back_code;
			job->params.user_data       = program.user_data;
			job->params.user_data_count = program.user_data_count;
			job->params.hash            = program.hash;
			job->push_data_cursor       = program.push_data_cursor;
			job->specialization         = std::move(program.specialization);
			job->stored                 = true;
			LockPrograms();
			in_flight[job->key]++;
			UnlockPrograms();
			// Bound before the call: the argument order is unspecified, and the job object
			// outlives the move of its pointer.
			const auto& key = job->key;
			stored_pending.fetch_add(1, std::memory_order_relaxed);
			queue.Push(key, std::move(job), CompileClass::Stored);
			queued++;
		}
		PipelineCacheLog("Shader program store: {} programs from {} queued for compilation", queued,
		                 Common::PathToString(path));
	}

	void StartWorkers(std::atomic_flag* lock) {
		program_lock = lock;
		// KYTY_COMPILE_WORKERS=n (1..16) sets the number, "0" the old fixed 6; unset is the rule.
		const auto&    topology = Common::Thread::GetCpuTopology();
		const char*    rule     = "";
		const uint32_t count =
		    Common::Thread::CompileWorkerCount(topology, std::getenv("KYTY_COMPILE_WORKERS"), &rule);
		std::printf("NHL27COMPILEQ: workers=%u rule=%s cores=%u urgent_first=%d\n", count, rule,
		            topology.valid ? topology.cores : 0u, urgent_first ? 1 : 0);
		std::fflush(stdout);
		for (uint32_t i = 0; i < count; i++) {
			workers.emplace_back([this](const std::stop_token& stop) { CompileWorker(stop); });
		}
		// KYTY_STARTUP_HELPERS=n (0..16; 0 = none, the start-up of every build before 2026-12-13).
		// Unset: the logical processors the workers leave, less 2.
		const uint32_t logical = topology.valid && topology.logical != 0 ? topology.logical : std::thread::hardware_concurrency();
		uint32_t       helpers = logical > count + 2 ? std::min<uint32_t>(logical - count - 2, 16) : 0;
		if (const char* value = std::getenv("KYTY_STARTUP_HELPERS"); value != nullptr && value[0] != '\0') {
			helpers = static_cast<uint32_t>(std::clamp(std::atoi(value), 0, 16));
		}
		for (uint32_t i = 0; i < helpers; i++) {
			startup_helpers.emplace_back([this] { StartupHelper(); });
		}
		std::printf("NHL27COMPILEQ: start-up helpers=%u (logical processors %u)\n", helpers, logical);
		std::fflush(stdout);
	}

	void StopWorkers() {
		EndStartup();
		queue.Stop();
		workers.clear();
	}
	GraphicContext&                                             graphics;
	ShaderRecompiler::IR::ImageHeapSource*                      image_heap;
	const ShaderRecompiler::Spirv::Profile                      profile;

};

// KYTY_STORE_SEED (default on, "0" = off): the first start of a build with a new store name (a new
// shader tree, e.g. after an update) begins with a copy of the newest older store of the title
// (programs and their pipelines), so the programs played before are compiled at start, not in play.
// Safe by construction: the running build recompiles each record, LoadStore drops a record whose
// input does not give its stored key, a draw uses a stored permutation only when its own
// specialization is equal, and a prebuilt pipeline only when the draw brings the same inputs.
// A record the new build never matches is only a wasted compile at start. A file with another
// record layout (header) is started anew by ProgramStore / OpenPipelineStore as before.
static void SeedStore(const std::filesystem::path& directory, const std::string& programs_name,
                      const std::string&                                                              pipelines_name,
                      const std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>>& stores) {
	std::error_code error;
	if (const char* seed = std::getenv("KYTY_STORE_SEED"); seed != nullptr && seed[0] == '0') {
		return;
	}
	if (std::filesystem::exists(directory / programs_name, error) ||
	    std::filesystem::exists(directory / pipelines_name, error)) {
		return;
	}
	const std::filesystem::path*      newest = nullptr;
	std::filesystem::file_time_type newest_time {};
	for (const auto& [time, path]: stores) {
		if (std::filesystem::exists(path, error) && (newest == nullptr || time > newest_time)) {
			newest      = &path;
			newest_time = time;
		}
	}
	if (newest == nullptr) {
		return;
	}
	auto from_pipelines = *newest;
	from_pipelines.replace_extension(".pipelines");
	const bool programs_ok = std::filesystem::copy_file(*newest, directory / programs_name, error) && !error;
	const bool pipelines_ok =
	    programs_ok && std::filesystem::exists(from_pipelines, error) &&
	    std::filesystem::copy_file(from_pipelines, directory / pipelines_name, error) && !error;
	std::printf("NHL27STORESEED: %s from %s (programs %s, pipelines %s)\n", programs_name.c_str(),
	            newest->filename().string().c_str(), programs_ok ? "copied" : "failed",
	            pipelines_ok ? "copied" : "none");
	std::fflush(stdout);
}

PipelineCache::PipelineCache(GraphicContext&                         graphics,
                             ShaderRecompiler::IR::ImageHeapSource* image_heap)
    : m_graphics(graphics), m_program_cache(std::make_unique<ProgramCache>(graphics, image_heap)),
      m_next_driver_cache_save(std::chrono::steady_clock::now() + DriverCacheSaveInterval) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
	// LoadStore takes the program lock, so it must be set before the store is read.
	m_program_cache->program_lock = &m_program_lock;
	// KYTY_COMPILE_URGENT_FIRST=1 (default off; ProgramCache::urgent_first), before LoadStore
	// queues the store's programs.
	if (const char* urgent = std::getenv("KYTY_COMPILE_URGENT_FIRST");
	    urgent != nullptr && urgent[0] == '1' && urgent[1] == '\0') {
		m_program_cache->urgent_first = true;
		m_program_cache->queue.SetTwoClasses(true);
	}
	InitializeDriverCache();
	InitializeShaderRecord();
	std::vector<StoredPipeline> stored_pipelines;
	const char* pregen = std::getenv("KYTY_SHADER_PREGEN");
	if (const auto title_id = PipelineCacheTitleId();
	    !title_id.empty() && KYTY_BUILD == KYTY_BUILD_RELEASE && Config::PreGenEnabled() &&
	    (pregen == nullptr || pregen[0] != '0')) {
		// One store per build: the records copy the layouts of the stage input structures, and
		// what a program key means may change between builds. A build with local changes uses the
		// time pipelineCache.cpp (which includes those structures) was compiled.
		// Builds whose shader translator and program cache are the same committed sources share a
		// store (KYTY_GIT_SHADER_TREE): the records are compile inputs, recompiled by the running
		// build and checked against its keys, and only those sources give them their meaning. A
		// new build of the rest (most changes) then starts with the programs played before.
		const std::string_view hash   = KYTY_GIT_HASH;
		const std::string_view shared = KYTY_GIT_SHADER_TREE;
		auto build = shared.empty() ? std::string(std::string_view(KYTY_GIT_REVISION).substr(0, 12))
		                            : "s" + std::string(shared.substr(0, 12));
		if (shared.empty() && hash.ends_with("-dirty")) {
			build += fmt::format("-{:08x}", static_cast<uint32_t>(XXH3_64bits(
			                                    __DATE__ __TIME__, sizeof(__DATE__ __TIME__))));
		}
		const auto directory = std::filesystem::path("_PipelineCache");
		const auto name      = fmt::format("{}.{}.programs", title_id, build);
		// Builds that share the directory (a debug and a release folder linked to one cache) keep
		// their own stores; only the oldest stores beyond a few recent builds are removed.
		constexpr size_t KeptStores = 4;
		std::error_code  error;
		std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> stores;
		for (const auto& file: std::filesystem::directory_iterator(directory, error)) {
			const auto other = file.path().filename().string();
			if (other != name && other.starts_with(title_id + ".") && other.ends_with(".programs")) {
				stores.emplace_back(file.last_write_time(error), file.path());
			}
		}
		if (stores.size() >= KeptStores) {
			std::ranges::sort(stores, std::greater {}, [](const auto& store) { return store.first; });
			for (size_t index = KeptStores - 1; index < stores.size(); index++) {
				std::filesystem::remove(stores[index].second, error);
				// Its pipelines name the programs of that store only.
				auto pipelines = stores[index].second;
				pipelines.replace_extension(".pipelines");
				std::filesystem::remove(pipelines, error);
				pipelines += ".building";
				std::filesystem::remove(pipelines, error);
			}
		}
		SeedStore(directory, name, fmt::format("{}.{}.pipelines", title_id, build), stores);
		m_program_cache->LoadStore(directory / name);
		stored_pipelines =
		    OpenPipelineStore(directory / fmt::format("{}.{}.pipelines", title_id, build));
	}
	// KYTY_ASYNC_COMPUTE_PIPELINES=1 (default off; ProgramCache::async_compute).
	m_program_cache->owner = this;
	if (const char* async = std::getenv("KYTY_ASYNC_COMPUTE_PIPELINES");
	    async != nullptr && async[0] == '1' && async[1] == '\0') {
		m_program_cache->async_compute = true;
		const char* indirect = std::getenv("KYTY_ASYNC_INDIRECT_COMPUTE");
		m_program_cache->async_indirect = indirect == nullptr || indirect[0] != '0' || indirect[1] != '\0';
		std::printf("NHL27ASYNCCS: compile workers create the compute pipelines of programs queued ahead"
		            " (indirect dispatches: %s)\n", m_program_cache->async_indirect ? "yes" : "no");
		std::fflush(stdout);
	}
	m_program_cache->StartWorkers(&m_program_lock);
	// KYTY_ASYNC_GRAPHICS_PIPELINES=1 (default off): PrebuildPipelines keeps the records it left
	// for the background thread. Its pipelines are adopted as the prebuilt ones are (neither is
	// recorded again in the shader record).
	if (const char* async = std::getenv("KYTY_ASYNC_GRAPHICS_PIPELINES");
	    async != nullptr && async[0] == '1' && async[1] == '\0') {
		m_async_graphics = true;
		m_late_graphics  = true;
	}
	const char* ahead = std::getenv("KYTY_PIPELINE_AHEAD");
	if (ahead == nullptr || (ahead[0] != '0' && ahead[0] != '1')) {
		ahead = "2";
	}
	if (ahead[0] != '0') {
		s_ahead_mode     = ahead[0] - '0';
		m_async_graphics = true; // AdoptAsyncGraphics sees every pipeline a draw has to create
		std::printf("NHL27PIPEAHEAD: %s\n", s_ahead_mode == 1 ? "counting (nothing is built ahead)" : "on");
	}
	// KYTY_PIPELINE_WAIT_BUDGET_MS=n (default 0 = off): count-only (NHL27PIPEBUDGET).
	if (const char* budget = std::getenv("KYTY_PIPELINE_WAIT_BUDGET_MS"); budget != nullptr && budget[0] != '\0') {
		m_pipeline_wait_budget = std::chrono::milliseconds(std::clamp(std::strtol(budget, nullptr, 10), 0L, 1000L));
		if (m_pipeline_wait_budget.count() != 0) {
			std::printf("NHL27PIPEBUDGET: counting first-use graphics pipelines slower than %lld ms (nothing is skipped)\n",
			            static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(m_pipeline_wait_budget).count()));
			std::fflush(stdout);
		}
	}
	Common::ShaderStartupWait() = [this](const char* what) { JoinStartup(what); };
	// KYTY_SHADER_STARTUP_ASYNC (default 1): the start-up below runs beside the game's load.
	const char* startup_async = std::getenv("KYTY_SHADER_STARTUP_ASYNC");
	if (startup_async == nullptr || startup_async[0] != '0') {
		std::printf("NHL27STARTUP: the shader start-up runs on its own thread while the game loads\n");
		std::fflush(stdout);
		m_startup_thread = std::thread([this, stored = std::move(stored_pipelines)]() mutable {
			KYTY_PROFILER_THREAD("Thread_ShaderStartup");
			RunStartup(stored);
		});
		return;
	}
	RunStartup(stored_pipelines);
}

// The shader start-up: the record's warm-up, the stored pipelines, then the late graphics thread.
// On m_startup_thread (KYTY_SHADER_STARTUP_ASYNC) or in the constructor.
void PipelineCache::RunStartup(std::vector<StoredPipeline>& stored_pipelines) {
	Common::StartMark("shader start-up begin");
	// After StartWorkers: the workers translate the record's programs (ProgramCache::QueueReplay).
	if (m_warm_records != nullptr) {
		WarmUp(*m_warm_records);
		m_warm_records.reset();
	}
	PrebuildPipelines(stored_pipelines);
	m_program_cache->EndStartup();
	// KYTY_DBG_STARTUP_DELAY_MS=n (test, up to 300000): the start-up takes n ms longer, as with a
	// cold driver cache after a graphics driver update (78.5 s on a player's PC, 2026-12-09).
	if (const char* delay = std::getenv("KYTY_DBG_STARTUP_DELAY_MS"); delay != nullptr && delay[0] != 0) {
		std::this_thread::sleep_for(std::chrono::milliseconds(std::clamp(std::atoi(delay), 0, 300000)));
	}
	Common::StartMark("shader start-up end");
	StartAhead();
	if (m_late_graphics) {
		if (!m_late_records.empty()) {
			std::printf("NHL27ASYNCGFX: on; a background thread builds the %zu stored graphics pipelines the "
			            "start-up left\n",
			            m_late_records.size());
			m_async_graphics_thread = std::jthread([this](const std::stop_token& stop) { BuildLateGraphics(stop); });
		} else {
			// Nothing for the thread: no draw adopts anything, every pipeline is created as before.
			std::printf("NHL27ASYNCGFX: on, idle: %s\n",
			            m_pipeline_store == nullptr ? "no pipeline store (pre-gen off or no title id)"
			                                        : "the start-up built every stored graphics pipeline");
		}
		std::fflush(stdout);
	}
	m_startup_ran.store(true, std::memory_order_release);
}

// The first request to the cache (or Save, or the destructor): waits for the shader start-up.
// NHL27STARTTIME says what came first and how long it waited (0 ms: the start-up had ended).
void PipelineCache::JoinStartup(const char* first_request) {
	const std::lock_guard lock(m_startup_mutex);
	if (m_startup_passed.load(std::memory_order_acquire)) {
		return;
	}
	const auto begin = std::chrono::steady_clock::now();
	if (m_startup_thread.joinable()) {
		m_startup_thread.join();
	}
	const auto waited = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
	std::printf("NHL27STARTTIME %s t=%.0f ms (waited %.0f ms for the shader start-up)\n", first_request,
	            Common::StartClockMs(), waited);
	std::fflush(stdout);
	m_startup_passed.store(true, std::memory_order_release);
}

PipelineCache::~PipelineCache() {
	Common::ShaderStartupWait() = nullptr;
	JoinStartup("pipeline cache closed");
	// Before the workers, the driver cache and the pipelines it uses go.
	if (m_async_graphics_thread.joinable()) {
		m_async_graphics_thread.request_stop();
		m_async_graphics_thread.join();
	}
	StopAhead();
	if (m_async_graphics) {
		LogAsyncGraphics(true);
	}
	m_program_cache->StopWorkers();
	Save();
	auto destroy = [this](const auto& pipelines) {
		for (const auto& [key, pipeline]: pipelines) {
			(void)key;
			m_graphics.device.destroyPipeline(pipeline->pipeline, nullptr);
			m_graphics.device.destroyPipelineLayout(pipeline->pipeline_layout, nullptr);
			m_graphics.device.destroyDescriptorSetLayout(pipeline->descriptor_set_layout, nullptr);
		}
	};
	destroy(m_graphics_pipelines);
	destroy(m_compute_pipelines);
	// Created for permutations no dispatch has used yet (KYTY_ASYNC_COMPUTE_PIPELINES).
	destroy(m_async_compute_pipelines);
	// Built for keys no draw has asked for yet (KYTY_ASYNC_GRAPHICS_PIPELINES).
	destroy(m_async_graphics_pipelines);
	if (m_driver_cache != nullptr) {
		m_graphics.device.destroyPipelineCache(m_driver_cache, nullptr);
	}
}

void PipelineCache::InitializeDriverCache() {
	const auto title_id = PipelineCacheTitleId();
	if (title_id.empty()) {
		return;
	}
	if (KYTY_BUILD != KYTY_BUILD_RELEASE) {
		PipelineCacheLog("Vulkan pipeline cache: disabled (non-Release build)");
		return;
	}

	m_driver_cache_path     = std::filesystem::path("_PipelineCache") / (title_id + ".bin");
	const auto path         = Common::PathToString(m_driver_cache_path);
	const bool cache_exists = Common::File::IsFileExisting(m_driver_cache_path);
	if (cache_exists) {
		PipelineCacheLog("Vulkan pipeline cache: loading {}", path);
	} else {
		PipelineCacheLog("Vulkan pipeline cache: initializing {}", path);
	}
	std::vector<uint8_t> initial_data;
	if (cache_exists) {
		Common::File file(m_driver_cache_path, Common::File::Mode::Read);
		const auto   file_size = file.IsInvalid() ? 0 : file.Size();
		const auto   signature = DriverCacheSignature(m_graphics.GetPhysicalDeviceProperties());
		if (file_size >= signature.size() + sizeof(uint64_t) &&
		    file_size <= 1024ull * 1024ull * 1024ull) {
			std::string cached_signature(signature.size(), '\0');
			uint64_t    payload_hash = 0;
			initial_data.resize(file_size - signature.size() - sizeof(payload_hash));
			uint32_t signature_read = 0;
			uint32_t hash_read      = 0;
			uint32_t payload_read   = 0;
			file.Read(cached_signature.data(), static_cast<uint32_t>(cached_signature.size()),
			          &signature_read);
			file.Read(&payload_hash, sizeof(payload_hash), &hash_read);
			file.Read(initial_data.data(), static_cast<uint32_t>(initial_data.size()),
			          &payload_read);
			file.Close();
			if (signature_read != cached_signature.size() || hash_read != sizeof(payload_hash) ||
			    payload_read != initial_data.size() || cached_signature != signature ||
			    XXH3_64bits(initial_data.data(), initial_data.size()) != payload_hash) {
				initial_data.clear();
				PipelineCacheLog(
				    "Vulkan pipeline cache: invalidating {} (driver or data mismatch)",
				    path);
			}
		} else {
			file.Close();
			PipelineCacheLog("Vulkan pipeline cache: invalidating {} (invalid file size)", path);
		}
	}

	vk::PipelineCacheCreateInfo create {};
	create.initialDataSize = initial_data.size();
	create.pInitialData    = initial_data.empty() ? nullptr : initial_data.data();
	auto result = m_graphics.device.createPipelineCache(&create, nullptr, &m_driver_cache);
	if (result != vk::Result::eSuccess && !initial_data.empty()) {
		PipelineCacheLog("Vulkan pipeline cache: driver rejected {} ({}); starting empty", path,
		                 vk::to_string(result));
		initial_data.clear();
		create.initialDataSize = 0;
		create.pInitialData    = nullptr;
		result = m_graphics.device.createPipelineCache(&create, nullptr, &m_driver_cache);
	}
	if (result != vk::Result::eSuccess) {
		PipelineCacheLog("Vulkan pipeline cache: disabled ({})", vk::to_string(result));
		m_driver_cache = nullptr;
		return;
	}
	m_driver_cache_cold = initial_data.empty();
	if (!initial_data.empty()) {
		PipelineCacheLog("Vulkan pipeline cache: loaded {:.2f} MB from {}",
		                 static_cast<double>(initial_data.size()) / 1'000'000.0, path);
	} else {
		PipelineCacheLog("Vulkan pipeline cache: initialized empty");
	}
	m_save_thread = std::jthread([this](const std::stop_token& stop) {
		constexpr auto Period = std::chrono::seconds(60);
		auto           next   = std::chrono::steady_clock::now() + Period;
		while (!stop.stop_requested()) {
			std::this_thread::sleep_for(std::chrono::milliseconds(250));
			if (std::chrono::steady_clock::now() < next) {
				continue;
			}
			next = std::chrono::steady_clock::now() + Period;
			LogPipelineStoreUse();
			if (m_unsaved_pipelines.exchange(0) != 0) {
				WriteDriverCache();
			}
		}
	});
}

void PipelineCache::Save() {
	AwaitStartup("pipeline cache save");
	if (m_save_thread.joinable()) {
		m_save_thread.request_stop();
		m_save_thread.join();
	}
	LogPipelineStoreUse();
	if (m_driver_cache == nullptr) {
		return;
	}
	// A compile worker may be creating a pipeline with it (KYTY_ASYNC_COMPUTE_PIPELINES).
	const std::unique_lock guard(m_driver_cache_guard);
	WriteDriverCache(true);
	m_graphics.device.destroyPipelineCache(m_driver_cache, nullptr);
	m_driver_cache = nullptr;
}

// NHL27PIPEFIRST: a pipeline built on the execution thread at first use (the store did not have it),
// with how long the driver took. Printed for the first 200 per session (KYTY_DBG_PIPEFIRST_MAX=n:
// the first n); costs nothing per draw.
void PipelineCache::LogFirstUse(const char* kind, std::chrono::steady_clock::time_point begin,
                                uint64_t first_id, uint64_t second_id, int new_programs) {
	static const uint32_t limit = [] {
		const char* value = std::getenv("KYTY_DBG_PIPEFIRST_MAX");
		return value != nullptr && value[0] != '\0'
		           ? static_cast<uint32_t>(std::clamp(std::strtol(value, nullptr, 10), 0L, 100000L))
		           : 200u;
	}();
	static std::atomic<uint32_t> printed {0};
	if (printed.fetch_add(1, std::memory_order_relaxed) >= limit) {
		return;
	}
	const auto now = std::chrono::steady_clock::now();
	const auto ms  = std::chrono::duration<double, std::milli>(now - begin).count();
	if (new_programs >= 0) {
		// new_programs: how many of the draw's programs were in no pipeline a draw used before
		// (0 = the pipeline could have been built ahead of the draw).
		std::printf("NHL27PIPEFIRST kind=%s ms=%.1f ids=%llu,%llu new_programs=%d\n", kind, ms,
		            static_cast<unsigned long long>(first_id), static_cast<unsigned long long>(second_id),
		            new_programs);
	} else {
		std::printf("NHL27PIPEFIRST kind=%s ms=%.1f ids=%llu,%llu\n", kind, ms,
		            static_cast<unsigned long long>(first_id), static_cast<unsigned long long>(second_id));
	}
	std::fflush(stdout);
}

void PipelineCache::CheckpointDriverCache() {
	if (m_driver_cache == nullptr) {
		return;
	}
	m_driver_cache_dirty = true;
	if (std::chrono::steady_clock::now() >= m_next_driver_cache_save) {
		WriteDriverCache();
	}
}

void PipelineCache::WriteDriverCache(bool at_end) {
	// Intel's driver crashes inside vkGetPipelineCacheData while other threads create pipelines with the cache: nine
	// reports from an Arc A580 and a B580 (320, 358, 407, 421, 422, 425, 426, 428, 430), all on the save thread and at a
	// multiple of its 60 s. Intel cards save once, when the game closes. KYTY_PIPELINE_CACHE_SAVE=1: while it runs too.
	static const bool end_only = [this] {
		const char* setting = std::getenv("KYTY_PIPELINE_CACHE_SAVE");
		return setting != nullptr && setting[0] != '\0'
		           ? setting[0] == '0'
		           : m_graphics.GetPhysicalDeviceProperties().vendorID == 0x8086u;
	}();
	if (end_only && !at_end) {
		return;
	}
	// Pipeline creation may continue meanwhile: the driver synchronizes the cache object.
	Common::LockGuard lock(m_write_mutex);
	if (m_driver_cache == nullptr || !m_driver_cache_dirty) {
		return;
	}
	m_next_driver_cache_save = std::chrono::steady_clock::now() + DriverCacheSaveInterval;


	size_t               size = 0;
	vk::Result           result;
	std::vector<uint8_t> payload;
	for (uint32_t attempt = 0; attempt < 3; attempt++) {
		size   = 0;
		result = m_graphics.device.getPipelineCacheData(m_driver_cache, &size, nullptr);
		if (result != vk::Result::eSuccess || size == 0 ||
		    size > std::numeric_limits<uint32_t>::max()) {
			break;
		}
		payload.resize(size);
		result = m_graphics.device.getPipelineCacheData(m_driver_cache, &size, payload.data());
		if (result != vk::Result::eIncomplete) {
			break;
		}
	}
	if (result != vk::Result::eSuccess || size == 0 ||
	    size > std::numeric_limits<uint32_t>::max()) {
		PipelineCacheLog("Vulkan pipeline cache: save failed ({}, {:.2f} MB)",
		                 vk::to_string(result), static_cast<double>(size) / 1'000'000.0);
		return;
	}
	payload.resize(size);
	auto       prefix       = DriverCacheSignature(m_graphics.GetPhysicalDeviceProperties());
	const auto payload_hash = XXH3_64bits(payload.data(), payload.size());
	prefix.append(reinterpret_cast<const char*>(&payload_hash), sizeof(payload_hash));
	if (!Common::File::CreateDirectories(m_driver_cache_path.parent_path())) {
		PipelineCacheLog("Vulkan pipeline cache: failed to create cache directory");
		return;
	}
	auto temp_path = m_driver_cache_path;
	temp_path += ".tmp";
	Common::File file;
	uint32_t     prefix_written  = 0;
	uint32_t     payload_written = 0;
	if (file.Create(temp_path)) {
		file.Write(prefix.data(), static_cast<uint32_t>(prefix.size()), &prefix_written);
		file.Write(payload.data(), static_cast<uint32_t>(payload.size()), &payload_written);
	}
	const bool flushed = !file.IsInvalid() && file.Flush();
	file.Close();
	const bool written = prefix_written == prefix.size() && payload_written == payload.size() && flushed;
	std::error_code error;
	if (written) {
		std::filesystem::rename(temp_path, m_driver_cache_path, error);
	}
	if (!written || error) {
		PipelineCacheLog("Vulkan pipeline cache: failed to write {}",
		                 Common::PathToString(m_driver_cache_path));
		return;
	}
	PipelineCacheLog("Vulkan pipeline cache: saved {:.2f} MB to {}",
	                 static_cast<double>(payload.size()) / 1'000'000.0,
	                 Common::PathToString(m_driver_cache_path));
	m_driver_cache_dirty = false;
}

void PipelineCache::InitializeShaderRecord() {
	const char* flag = std::getenv("KYTY_SHADER_PREGEN");
	if (!Config::PreGenEnabled() || (flag != nullptr && flag[0] == '0')) {
		PipelineCacheLog("Shader warm-up: disabled (--pre-gen false)");
		return;
	}
	const auto title_id = PipelineCacheTitleId();
	if (title_id.empty()) {
		return;
	}
	const auto path = std::filesystem::path("_PipelineCache") / (title_id + ".shaders");
	// Replayed by WarmUp once the compile workers run.
	m_warm_records = std::make_unique<PipelineRecord::Records>();
	auto& records  = *m_warm_records;
	m_record       = std::make_unique<PipelineRecord::RecordFile>();
	if (!m_record->Open(path, records)) {
		PipelineCacheLog("Shader warm-up: cannot write {}; new shaders are not recorded",
		                 Common::PathToString(path));
	}
	m_program_cache->record = m_record.get();
}


// Threads that create pipelines at start-up (the warm-up and the stored pipelines): the compile
// worker count, or KYTY_WARMUP_THREADS, and never more than there are pipelines to create.
static uint32_t StartupPipelineThreads(size_t jobs) {
	uint32_t threads = Common::Thread::CompileWorkerCount(Common::Thread::GetCpuTopology(),
	                                                      std::getenv("KYTY_COMPILE_WORKERS"));
	if (const char* value = std::getenv("KYTY_WARMUP_THREADS"); value != nullptr && value[0] != 0) {
		threads = static_cast<uint32_t>(std::clamp(std::atoi(value), 1, 32));
	}
	return static_cast<uint32_t>(std::clamp<size_t>(jobs, 1, std::max<uint32_t>(threads, 1)));
}

void PipelineCache::WarmUp(PipelineRecord::Records& records) {
    if (records.programs.empty()) {
        PipelineCacheLog("Shader warm-up: no records yet; recording during play");
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    // Shared ProgramCache/compiler state is serialized; do not race translation or insertion.
    std::vector<ShaderProgram> handles(records.programs.size());
    std::vector<ShaderRecompiler::IR::ResourceSnapshot> snapshots(records.programs.size());
    // What a record needs before it is compiled; false: the record is not used.
    const auto prepare = [this](auto& source, ShaderParams& params) {
        if (source.user_data.size() > ShaderParams{}.user_data.size()) return false;
        if (source.stage == ShaderType::Vertex && source.vertex.native_draw.Enabled() &&
            !m_graphics.native_draw_parameters_enabled) return false;
        if (source.stage == ShaderType::Pixel) {
            const char* quad = std::getenv("KYTY_PIXEL_QUAD_CORRECT");
            source.pixel.pixel_quad_correct = m_graphics.pixel_quad_supported &&
                quad != nullptr && quad[0] == '1';
        }
        if (source.stage == ShaderType::Compute) {
            source.compute.host_subgroup_size = m_graphics.SupportsComputeWave64() ? 64u : 32u;
            source.compute.lds_storage = source.compute.lds_size_dwords * 4u >
                m_graphics.GetPhysicalDeviceProperties().limits.maxComputeSharedMemorySize;
        }
        params.code = source.code; params.back_code = source.back_code;
        params.base = source.shader_base; params.hash = source.hash;
        params.user_data_count = static_cast<uint32_t>(source.user_data.size());
        std::copy(source.user_data.begin(), source.user_data.end(), params.user_data.begin());
        return true;
    };
    // The compile workers translate the record's programs, as they do the stored programs; the
    // loop below then finds them compiled. This thread alone took about 12 s for 1850 programs
    // at every start (2026-12-10). The stored programs come first: they give most of the record's
    // programs, and only the rest is queued (a queued program the store gave too was compiled
    // twice: 6.6 s for the step). KYTY_WARMUP_WORKERS=0: this thread translates the rest.
    const char* worker_flag = std::getenv("KYTY_WARMUP_WORKERS");
    size_t queued = 0;
    auto stored_done = start;
    if (worker_flag == nullptr || worker_flag[0] != '0') {
        (void)m_program_cache->WaitIdle(std::chrono::minutes(2));
        stored_done = std::chrono::steady_clock::now();
        const auto queue_unknown = [&](ShaderType stage, const auto& info, const PipelineRecord::Program& source,
                                       const ShaderParams& params) {
            if (!m_program_cache->ReplayKnown(source, stage, params, info)) {
                m_program_cache->QueueReplay(source, stage, params, info);
                ++queued;
            }
        };
        for (auto& source: records.programs) {
            ShaderParams params;
            if (!prepare(source, params)) continue;
            switch (source.stage) {
                case ShaderType::Vertex: queue_unknown(source.vertex.logical_stage, source.vertex, source, params); break;
                case ShaderType::Pixel: queue_unknown(ShaderType::Pixel, source.pixel, source, params); break;
                case ShaderType::Compute: queue_unknown(ShaderType::Compute, source.compute, source, params); break;
                default: break;
            }
        }
    }
    // The workers (they started with the stored programs) are idle before this thread uses the
    // program cache; it also holds the program lock, as the execution thread does around Get.
    const bool workers_idle = m_program_cache->WaitIdle(std::chrono::minutes(2));
    const auto workers_done = std::chrono::steady_clock::now();
    const auto permutation_count = [this] {
        size_t count = 0;
        for (const auto& [key, entry]: m_program_cache->programs) count += entry.permutations.size();
        return count;
    };
    m_program_cache->LockPrograms();
    const size_t compiled_before = permutation_count();
    for (size_t index = 0; index < records.programs.size(); ++index) {
        auto& source = records.programs[index];
        ShaderParams params;
        if (!prepare(source, params)) continue;
        auto cursor = source.push_data_cursor;
        m_program_cache->replaying = &source;
        switch (source.stage) {
            case ShaderType::Vertex: handles[index] = m_program_cache->Get(params, source.vertex, cursor); break;
            case ShaderType::Pixel: handles[index] = m_program_cache->Get(params, source.pixel, cursor); break;
            case ShaderType::Compute: handles[index] = m_program_cache->Get(params, source.compute, cursor); break;
            default: break;
        }
        m_program_cache->replaying = nullptr;
        if (handles[index]) {
            const ShaderStageRuntime* runtime = nullptr;
            switch (source.stage) {
                case ShaderType::Vertex: runtime = &source.vertex.stage; break;
                case ShaderType::Pixel: runtime = &source.pixel.stage; break;
                case ShaderType::Compute: runtime = &source.compute.stage; break;
                default: break;
            }
            if (runtime != nullptr && runtime->resources != nullptr)
                snapshots[index] = *runtime->resources;
        }
        if (handles[index]) m_program_cache->ordinals[handles[index].id] = static_cast<uint32_t>(index);
    }
    const size_t compiled_here = permutation_count() - compiled_before;
    const auto translated = std::chrono::steady_clock::now();
    // Replay records omit runtime pointers. Rebind both parts of the stage after
    // all permutations have been inserted, since insertion can move their programs.
    std::unordered_map<uint64_t, ShaderStageRuntime> compiled;
    for (const auto& [key, entry]: m_program_cache->programs)
        for (const auto& permutation: entry.permutations)
            compiled[permutation.handle.id] = {.program = &permutation.program,
                                              .resources = &entry.resources};
    // The pipelines are prepared here, one after another; then several threads create them (the
    // driver compiles in the calling thread: 74.6 s for these on one thread with a cold driver
    // cache, 2026-12-10); then they go into the maps here again. A create touches only its own
    // record and pipeline. KYTY_WARMUP_THREADS=1: one thread, as before.
    struct GraphicsJob {
        decltype(records.graphics.data()) record = nullptr;
        GraphicsPipelineKey key;
        GraphicsPrograms programs;
        bool ps_active = false;
        std::unique_ptr<Pipeline> pipeline;
    };
    struct ComputeJob {
        decltype(records.compute.data()) record = nullptr;
        ShaderProgram program;
        std::unique_ptr<Pipeline> pipeline;
    };
    std::vector<GraphicsJob> graphics_jobs;
    std::vector<ComputeJob> compute_jobs;
    for (auto& record: records.graphics) {
        const auto vertex = handles[record.vertex_program];
        const bool ps_active = record.pixel_program != PipelineRecord::NoProgram;
        const auto pixel = ps_active ? handles[record.pixel_program] : ShaderProgram{};
        if (!vertex || (ps_active && !pixel)) continue;
        GraphicsPipelineKey key;
        key.rendering = record.rendering; key.vertex_shader_ids[0] = vertex.id;
        key.ps_shader_id = pixel.id; key.vertex_input = record.vertex_input;
        key.static_params = record.static_params;
        if (m_graphics_pipelines.contains(key)) continue;
        if (std::ranges::any_of(graphics_jobs, [&key](const auto& job) { return job.key == key; })) continue;
        GraphicsPrograms programs; programs.vertex[0] = vertex; programs.pixel = pixel;
        record.vertex.stage = compiled.at(vertex.id);
        if (ps_active) record.pixel.stage = compiled.at(pixel.id);
        graphics_jobs.push_back({&record, std::move(key), programs, ps_active, std::make_unique<Pipeline>()});
    }
    std::unordered_set<uint64_t> compute_queued;
    for (auto& record: records.compute) {
        const auto program = handles[record.program];
        if (!program || m_compute_pipelines.contains(program.id)) continue;
        if (!compute_queued.insert(program.id).second) continue;
        record.compute.stage = compiled.at(program.id);
        record.compute.host_subgroup_size = records.programs[record.program].compute.host_subgroup_size;
        record.compute.lds_storage = records.programs[record.program].compute.lds_storage;
        compute_jobs.push_back({&record, program, std::make_unique<Pipeline>()});
    }
    m_program_cache->UnlockPrograms();
    const size_t job_count = graphics_jobs.size() + compute_jobs.size();
    const uint32_t warm_threads = StartupPipelineThreads(job_count);
    {
        std::atomic_size_t next {0};
        const auto create = [&] {
            for (size_t i = next.fetch_add(1); i < job_count; i = next.fetch_add(1)) {
                if (i < graphics_jobs.size()) {
                    auto& job = graphics_jobs[i];
                    CreatePipelineInternal(m_graphics, *job.pipeline, job.key.rendering, job.key.vertex_input,
                        std::span<const ShaderVertexInputInfo>(&job.record->vertex, 1),
                        job.ps_active ? &job.record->pixel : nullptr, job.programs, job.key.static_params,
                        m_driver_cache);
                } else {
                    auto& job = compute_jobs[i - graphics_jobs.size()];
                    CreatePipelineInternal(m_graphics, *job.pipeline, job.record->compute, job.program.module,
                                           m_driver_cache);
                }
            }
        };
        std::vector<std::jthread> helpers;
        for (uint32_t thread = 1; thread < warm_threads; ++thread) helpers.emplace_back(create);
        create();
    }
    size_t graphics_count = 0, compute_count = 0;
    for (auto& job: graphics_jobs) {
        m_graphics_pipelines.emplace(std::move(job.key), std::move(job.pipeline)); ++graphics_count;
    }
    for (auto& job: compute_jobs) {
        m_compute_pipelines.emplace(job.program.id, std::move(job.pipeline)); ++compute_count;
    }
    const auto built = std::chrono::steady_clock::now();
    if (m_driver_cache != nullptr) {
        WriteDriverCache();
    }
    PipelineCacheLog("Shader warm-up: {} programs, {} graphics and {} compute pipelines in {:.1f}s",
        std::ranges::count_if(handles, [](const auto& handle) { return bool(handle); }),
        graphics_count, compute_count,
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
    // Where a slow first start goes (78.5 s on a player's PC after a driver update, 2026-12-09).
    PipelineCacheLog("Shader warm-up split: programs {:.1f}s ({:.1f}s on the workers{}, {} queued, {} compiled here), "
                     "pipelines {:.1f}s, cache write {:.1f}s, driver cache {}, {} threads",
        std::chrono::duration<double>(translated - start).count(),
        std::chrono::duration<double>(workers_done - start).count(), workers_idle ? "" : ", not idle",
        queued, compiled_here,
        std::chrono::duration<double>(built - translated).count(),
        std::chrono::duration<double>(std::chrono::steady_clock::now() - built).count(),
        m_driver_cache_cold ? "cold" : "warm", warm_threads);
    {
        const std::lock_guard lock(m_program_cache->slow_jobs_mutex);
        auto slow = m_program_cache->slow_jobs;
        std::ranges::sort(slow, std::greater{}, &ProgramCache::SlowJob::ns);
        std::printf("NHL27WARMUPJOBS: jobs=%llu worker_time=%.1f s; wait for the stored programs %.1f s, for the queued rest %.1f s; slowest:",
            static_cast<unsigned long long>(m_program_cache->job_count_total.load()),
            static_cast<double>(m_program_cache->job_ns_total.load()) / 1e9,
            std::chrono::duration<double>(stored_done - start).count(),
            std::chrono::duration<double>(workers_done - stored_done).count());
        for (const auto& job: slow)
            if (job.ns != 0) std::printf(" %.0f ms (stage %d, %016llx)", static_cast<double>(job.ns) / 1e6, job.stage,
                                         static_cast<unsigned long long>(job.hash));
        std::printf("\n");
        std::fflush(stdout);
    }
}

std::vector<StoredPipeline> PipelineCache::OpenPipelineStore(const std::filesystem::path& path) {
	const auto& properties = m_graphics.GetPhysicalDeviceProperties();
	m_pipeline_store       = std::make_unique<PipelineStore>();
	auto pipelines = m_pipeline_store->Open(path, properties.vendorID, properties.deviceID);
	if (!m_pipeline_store->IsOpen()) {
		PipelineCacheLog("Pipeline store: cannot write {}; pipelines are built at first use",
		                 Common::PathToString(path));
		m_pipeline_store.reset();
		return {};
	}
	if (m_pipeline_store->Discarded()) {
		PipelineCacheLog("Pipeline store: the last start-up did not finish building; {} starts empty",
		                 Common::PathToString(path));
	} else if (m_pipeline_store->Dropped() != 0) {
		PipelineCacheLog("Pipeline store: the last start-up did not finish building; {} keeps {} pipelines, {} left out",
		                 Common::PathToString(path), pipelines.size(), m_pipeline_store->Dropped());
	}
	return pipelines;
}

// KYTY_PIPELINE_PREBUILD_MS: the longest a start-up spends building stored pipelines (0 = none;
// the pipelines created at first use are stored either way).
static std::chrono::milliseconds PipelinePrebuildBudget() {
	long        budget = 15000;
	const char* value  = std::getenv("KYTY_PIPELINE_PREBUILD_MS");
	if (value != nullptr && value[0] != '\0') {
		budget = std::clamp(std::strtol(value, nullptr, 10), 0L, 120000L);
	}
	return std::chrono::milliseconds(budget);
}

// What the creation of a graphics pipeline reads from the draw besides its key and its programs:
// the stage the vertex program runs as, the vertex formats and, for a rectangle list, how the pixel
// parameters are mapped (CreatePipelineInternal, BuildRectListShaders). The key has always left
// these out, so the first draw's values make the pipeline of a key.
uint64_t PipelineCache::GraphicsInputCheck(const PipelineVertexInputState& vertex_input,
                                          const PipelineStaticParameters& static_params,
                                          const ShaderVertexInputInfo&    vertex,
                                          const ShaderPixelInputInfo*     pixel) {
	std::array<uint32_t, 1 + ShaderVertexInputInfo::RES_MAX * 2 + 3 + 32> words {};
	size_t                                                               count = 0;
	words[count++] = static_cast<uint32_t>(vertex.logical_stage);
	const auto attributes = std::min<uint32_t>(vertex_input.attribute_count, ShaderVertexInputInfo::RES_MAX);
	for (uint32_t index = 0; index < attributes; index++) {
		words[count++] = vertex.resources[index].RawFormat();
		words[count++] = static_cast<uint32_t>(vertex.resources_dst[index].registers_num);
	}
	if (pixel != nullptr && static_params.topology == vk::PrimitiveTopology::ePatchList) {
		words[count++] = pixel->input_num;
		words[count++] = pixel->custom_interpolation_mask;
		words[count++] = static_cast<uint32_t>(pixel->parameter_mode);
		for (const auto setting: pixel->interpolator_settings) {
			words[count++] = setting;
		}
	}
	return XXH3_64bits(words.data(), count * sizeof(uint32_t));
}

void PipelineCache::DestroyPipeline(Pipeline& pipeline) {
	m_graphics.device.destroyPipeline(pipeline.pipeline, nullptr);
	m_graphics.device.destroyPipelineLayout(pipeline.pipeline_layout, nullptr);
	m_graphics.device.destroyDescriptorSetLayout(pipeline.descriptor_set_layout, nullptr);
	pipeline = Pipeline {};
}

// The first draw that asks for a pipeline built at start-up. The pipeline is taken when the draw
// brings the inputs it was built from; otherwise this draw makes the pipeline, as it would have
// without the store, so the store never changes which draw decides a key's pipeline.
void PipelineCache::UsePrebuiltGraphics(Pipeline& pipeline, const GraphicsPipelineKey& key,
                                        std::span<const ShaderVertexInputInfo> vertex_info,
                                        const ShaderPixelInputInfo*            ps_input_info,
                                        const GraphicsPrograms&                programs) {
	pipeline.prebuilt = false;
	if (vertex_info.size() == 1 &&
	    pipeline.input_check ==
	        GraphicsInputCheck(key.vertex_input, key.static_params, vertex_info[0], ps_input_info)) {
		m_prebuilt_used.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	m_prebuilt_rebuilt.fetch_add(1, std::memory_order_relaxed);
	DestroyPipeline(pipeline);
	const std::shared_lock guard(m_driver_cache_guard); // Save() may run on the window's thread
	CreatePipelineInternal(m_graphics, pipeline, key.rendering, key.vertex_input, vertex_info, ps_input_info,
	                       programs, key.static_params, m_driver_cache);
	m_unsaved_pipelines.fetch_add(1, std::memory_order_relaxed);
	EXIT_NOT_IMPLEMENTED(pipeline.pipeline == nullptr);
	EXIT_NOT_IMPLEMENTED(pipeline.pipeline_layout == nullptr);
}

void PipelineCache::PrebuildPipelines(std::vector<StoredPipeline>& records) {
	if (m_pipeline_store == nullptr) {
		return;
	}
	const auto budget = PipelinePrebuildBudget();
	if (m_late_graphics && budget.count() == 0) {
		// KYTY_PIPELINE_PREBUILD_MS=0: every stored graphics pipeline is left to the background thread.
		for (auto& record: records) {
			if (!record.compute) {
				m_late_records.push_back(std::move(record));
			}
		}
	}
	if (records.empty() || budget.count() == 0) {
		PipelineCacheLog("Pipeline store: {} pipelines stored, none built at start-up{}",
		                 records.size(), budget.count() == 0 ? " (KYTY_PIPELINE_PREBUILD_MS=0)" : "");
		return;
	}
	const auto start   = std::chrono::steady_clock::now();
	const auto seconds = [start] {
		return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	};
	// The pipelines need the modules of the stored programs, which the workers are compiling. The
	// wait counts toward the limit, so a start-up never spends more than the limit here.
	const bool   compiled = m_program_cache->WaitIdle(budget);
	const double waited   = seconds();
	struct Resolved {
		ShaderProgram      handle;
		ShaderStageRuntime stage;
	};
	std::unordered_map<uint64_t, Resolved> resolved;
	std::unordered_set<uint64_t>           ambiguous;
	{
		const ProgramLockGuard lock(m_program_lock);
		for (const auto& [key, entry]: m_program_cache->programs) {
			for (const auto& permutation: entry.permutations) {
				const auto uid = m_program_cache->uids.find(permutation.handle.id);
				if (uid == m_program_cache->uids.end()) {
					continue;
				}
				// Entries and permutations are never moved or removed, so the pointers stay valid.
				const bool inserted =
				    resolved
				        .try_emplace(uid->second,
				                     Resolved {permutation.handle,
				                               {.program = &permutation.program, .resources = &entry.resources}})
				        .second;
				if (!inserted) {
					ambiguous.insert(uid->second);
				}
			}
		}
	}
	// Two permutations under one name: neither is built from it.
	for (const auto uid: ambiguous) {
		resolved.erase(uid);
	}
	const auto& limits = m_graphics.GetPhysicalDeviceProperties().limits;
	size_t      built = 0, present = 0, unresolved = 0, failed = 0, late = 0;
	// One job per stored record, in the stored order. The checks and the inserts run on this
	// thread; only the creation runs on several threads. On a cold driver cache the creation is
	// the slow part: one thread built 430 of 1600 pipelines in the time limit (2026-12-10).
	struct Job {
		enum class State { Unresolved, Present, Failed, Waiting, Built, Late };
		StoredPipeline*                        record  = nullptr;
		const Resolved*                        program = nullptr;
		const Resolved*                        pixel   = nullptr;
		GraphicsPipelineKey                    key;
		std::unique_ptr<ShaderVertexInputInfo> vertex;
		std::unique_ptr<ShaderPixelInputInfo>  pixel_info;
		std::unique_ptr<Pipeline>              pipeline;
		State                                  state = State::Unresolved;
	};
	std::vector<Job> jobs(records.size());
	std::unordered_set<GraphicsPipelineKey, GraphicsPipelineKeyHash> graphics_queued;
	std::unordered_set<uint64_t>                                     compute_queued;
	size_t                                                           waiting = 0;
	for (size_t index = 0; index < records.size(); index++) {
		auto& record = records[index];
		auto& job    = jobs[index];
		job.record   = &record;
		const auto program = resolved.find(record.program_uid);
		const auto pixel   = record.pixel ? resolved.find(record.pixel_uid) : resolved.end();
		if (program == resolved.end() || (record.pixel && pixel == resolved.end())) {
			// Its programs may still be compiling: the background thread tries again.
			continue;
		}
		// The pipeline is built from the handles the names resolve to and stored under a key
		// made of the same handles, exactly as a first use would.
		job.program        = &program->second;
		job.pixel          = record.pixel ? &pixel->second : nullptr;
		const auto& handle = job.program->handle;
		job.state          = Job::State::Failed;
		try {
			const Common::SoftExitScope soft_exit(true);
			if (record.compute) {
				if (job.program->stage.program->stage != ShaderType::Compute) {
					continue;
				}
				// A second record of one pipeline counts as present.
				if (m_compute_pipelines.contains(handle.id) || !compute_queued.insert(handle.id).second) {
					job.state = Job::State::Present;
					continue;
				}
			} else {
				job.vertex = std::make_unique<ShaderVertexInputInfo>();
				std::memcpy(job.vertex.get(), record.input_info.data(), sizeof(ShaderVertexInputInfo));
				if (record.pixel) {
					job.pixel_info = std::make_unique<ShaderPixelInputInfo>();
					std::memcpy(job.pixel_info.get(), record.pixel_info.data(), sizeof(ShaderPixelInputInfo));
				}
				const auto& vertex       = job.vertex;
				const auto  vertex_stage = job.program->stage.program->stage;
				const bool  usable =
				    vertex->logical_stage == ShaderType::Vertex && vertex->resources_num >= 0 &&
				    vertex->resources_num <= ShaderVertexInputInfo::RES_MAX && vertex->buffers_num >= 0 &&
				    vertex->buffers_num <= ShaderVertexInputInfo::RES_MAX &&
				    vertex_stage != ShaderType::Pixel && vertex_stage != ShaderType::Compute &&
				    (!record.pixel ||
				     (job.pixel_info->input_num <= std::size(job.pixel_info->interpolator_settings) &&
				      job.pixel->stage.program->stage == ShaderType::Pixel));
				job.key.rendering            = record.rendering;
				job.key.vertex_shader_ids[0] = handle.id;
				job.key.ps_shader_id         = record.pixel ? job.pixel->handle.id : 0;
				job.key.vertex_input         = record.vertex_input;
				job.key.static_params        = record.static_params;
				if (!usable) {
					continue;
				}
				if (m_graphics_pipelines.contains(job.key) || !graphics_queued.insert(job.key).second) {
					job.state = Job::State::Present;
					continue;
				}
				job.vertex->stage = job.program->stage;
				if (record.pixel) {
					job.pixel_info->stage = job.pixel->stage;
				}
			}
			job.pipeline = std::make_unique<Pipeline>();
			job.state    = Job::State::Waiting;
			waiting++;
		} catch (const Common::SoftExitError&) {
			job.state = Job::State::Failed;
		}
	}
	const uint32_t threads = StartupPipelineThreads(waiting);
	m_pipeline_store->BeginPrebuild();
	{
		std::atomic_size_t next {0};
		const auto         create = [&] {
            for (size_t i = next.fetch_add(1); i < jobs.size(); i = next.fetch_add(1)) {
                auto& job = jobs[i];
                if (job.state != Job::State::Waiting) {
                    continue;
                }
                if (std::chrono::steady_clock::now() - start > budget) {
                    // KYTY_ASYNC_GRAPHICS_PIPELINES: left to the background thread.
                    job.state = Job::State::Late;
                    continue;
                }
                const auto& record = *job.record;
                const auto& handle = job.program->handle;
                job.state          = Job::State::Failed;
                const auto identity = PipelineStore::Identity(record);
                m_pipeline_store->BeginRecord(identity);
                try {
                    // The scope counts per thread.
                    const Common::SoftExitScope soft_exit(true);
                    if (record.compute) {
                        ShaderComputeInputInfo info;
                        std::memcpy(&info, record.input_info.data(), sizeof(info));
                        info.stage              = job.program->stage;
                        info.host_subgroup_size = m_graphics.SupportsComputeWave64() ? 64u : 32u;
                        info.lds_storage = info.lds_size_dwords * 4u > limits.maxComputeSharedMemorySize;
                        CreatePipelineInternal(m_graphics, *job.pipeline, info, handle.module, m_driver_cache);
                    } else {
                        GraphicsPrograms programs;
                        programs.vertex[0] = handle;
                        if (record.pixel) {
                            programs.pixel = job.pixel->handle;
                        }
                        CreatePipelineInternal(m_graphics, *job.pipeline, job.key.rendering, job.key.vertex_input,
                                               std::span<const ShaderVertexInputInfo>(job.vertex.get(), 1),
                                               job.pixel_info.get(), programs, job.key.static_params,
                                               m_driver_cache);
                    }
                    if (job.pipeline->pipeline != nullptr && job.pipeline->pipeline_layout != nullptr) {
                        job.state = Job::State::Built;
                    }
                } catch (const Common::SoftExitError&) {
                    job.state = Job::State::Failed;
                }
                m_pipeline_store->EndRecord(identity);
            }
		};
		std::vector<std::jthread> helpers;
		for (uint32_t thread = 1; thread < threads; ++thread) {
			helpers.emplace_back(create);
		}
		create();
	}
	for (auto& job: jobs) {
		auto& record = *job.record;
		switch (job.state) {
			case Job::State::Built:
				job.pipeline->prebuilt = true;
				if (record.compute) {
					m_compute_pipelines.emplace(job.program->handle.id, std::move(job.pipeline));
				} else {
					job.pipeline->input_check = GraphicsInputCheck(job.key.vertex_input, job.key.static_params,
					                                               *job.vertex, job.pixel_info.get());
					m_graphics_pipelines.emplace(std::move(job.key), std::move(job.pipeline));
				}
				built++;
				break;
			case Job::State::Present: present++; break;
			case Job::State::Failed: failed++; break;
			case Job::State::Unresolved:
			case Job::State::Waiting:
			case Job::State::Late:
				unresolved += job.state == Job::State::Unresolved ? 1 : 0;
				late += job.state == Job::State::Unresolved ? 0 : 1;
				// KYTY_ASYNC_GRAPHICS_PIPELINES: left to the background thread.
				if (m_late_graphics && !record.compute) {
					m_late_records.push_back(std::move(record));
				}
				break;
		}
		if (job.pipeline != nullptr) {
			// Not taken: what a failed creation left behind is freed.
			DestroyPipeline(*job.pipeline);
		}
	}
	m_pipeline_store->EndPrebuild();
	m_prebuilt.store(built, std::memory_order_relaxed);
	if (built != 0 && m_driver_cache != nullptr) {
		m_driver_cache_dirty = true;
		m_unsaved_pipelines.fetch_add(built, std::memory_order_relaxed);
	}
	PipelineCacheLog("Pipeline store: {} stored; built {} in {:.1f}s after {:.1f}s for the programs{}; "
	                 "{} were built already, {} without their programs, {} failed, {} past the time limit, "
	                 "{} threads",
	                 records.size(), built, seconds() - waited, waited,
	                 compiled ? "" : " (not all compiled)", present, unresolved, failed, late, threads);
}

void PipelineCache::StoreGraphicsPipeline(const GraphicsPipelineKey&             key,
                                          std::span<const ShaderVertexInputInfo> vertex_info,
                                          const ShaderPixelInputInfo*            ps_input_info) {
	m_first_use.fetch_add(1, std::memory_order_relaxed);
	if (m_pipeline_store == nullptr || vertex_info.size() != 1 ||
	    vertex_info[0].logical_stage != ShaderType::Vertex) {
		return;
	}
	StoredPipeline record;
	{
		const ProgramLockGuard lock(m_program_lock);
		const auto&            uids   = m_program_cache->uids;
		const auto             vertex = uids.find(key.vertex_shader_ids[0]);
		const auto pixel = ps_input_info != nullptr ? uids.find(key.ps_shader_id) : uids.end();
		if (vertex == uids.end() || (ps_input_info != nullptr && pixel == uids.end())) {
			return;
		}
		record.program_uid = vertex->second;
		record.pixel       = ps_input_info != nullptr;
		record.pixel_uid   = record.pixel ? pixel->second : 0;
	}
	record.rendering     = key.rendering;
	record.vertex_input  = key.vertex_input;
	record.static_params = key.static_params;
	const auto copy      = [](const auto& source, std::vector<uint8_t>& bytes) {
        auto info  = source;
        info.stage = {};
        bytes.resize(sizeof(info));
        std::memcpy(bytes.data(), &info, sizeof(info));
	};
	copy(vertex_info[0], record.input_info);
	if (ps_input_info != nullptr) {
		copy(*ps_input_info, record.pixel_info);
	}
	if (m_pipeline_store->Append(record)) {
		m_stored.fetch_add(1, std::memory_order_relaxed);
	}
}

void PipelineCache::StoreComputePipeline(const ShaderComputeInputInfo& input_info,
                                         const ShaderProgram&          program) {
	m_first_use.fetch_add(1, std::memory_order_relaxed);
	if (m_pipeline_store == nullptr) {
		return;
	}
	StoredPipeline record;
	record.compute = true;
	{
		const ProgramLockGuard lock(m_program_lock);
		const auto             uid = m_program_cache->uids.find(program.id);
		if (uid == m_program_cache->uids.end()) {
			return;
		}
		record.program_uid = uid->second;
	}
	auto info  = input_info;
	info.stage = {};
	record.input_info.resize(sizeof(info));
	std::memcpy(record.input_info.data(), &info, sizeof(info));
	if (m_pipeline_store->Append(record)) {
		m_stored.fetch_add(1, std::memory_order_relaxed);
	}
}

// Called by the driver-cache save thread once a minute and at shutdown; prints when something changed.
void PipelineCache::LogPipelineStoreUse() {
	const auto used      = m_prebuilt_used.load(std::memory_order_relaxed);
	const auto rebuilt   = m_prebuilt_rebuilt.load(std::memory_order_relaxed);
	const auto first_use = m_first_use.load(std::memory_order_relaxed);
	if (used + rebuilt == m_logged_used && first_use == m_logged_first_use) {
		return;
	}
	m_logged_used      = used + rebuilt;
	m_logged_first_use = first_use;
	std::printf("NHL27PIPESTORE prebuilt=%llu used=%llu rebuilt=%llu first_use=%llu stored=%llu\n",
	            static_cast<unsigned long long>(m_prebuilt.load(std::memory_order_relaxed)),
	            static_cast<unsigned long long>(used),
	            static_cast<unsigned long long>(rebuilt), static_cast<unsigned long long>(first_use),
	            static_cast<unsigned long long>(m_stored.load(std::memory_order_relaxed)));
	std::fflush(stdout);
}

void PipelineCache::RecordGraphicsPipeline(const GraphicsPipelineKey&             key,
                                           std::span<const ShaderVertexInputInfo> vertex_info,
                                           const ShaderPixelInputInfo*            ps_input_info) {
	if (m_record == nullptr || !m_record->IsOpen() || vertex_info.size() != 1 ||
	    vertex_info[0].logical_stage != ShaderType::Vertex) {
		return;
	}
	PipelineRecord::GraphicsPipeline record;
	record.vertex_program = m_program_cache->Ordinal(key.vertex_shader_ids[0]);
	record.pixel_program  = ps_input_info != nullptr ? m_program_cache->Ordinal(key.ps_shader_id)
	                                                 : PipelineRecord::NoProgram;
	if (record.vertex_program == PipelineRecord::NoProgram ||
	    (ps_input_info != nullptr && record.pixel_program == PipelineRecord::NoProgram)) {
		return;
	}
	record.rendering     = key.rendering;
	record.vertex_input  = key.vertex_input;
	record.static_params = key.static_params;
	record.vertex        = vertex_info[0];
	if (ps_input_info != nullptr) {
		record.pixel = *ps_input_info;
	}
	m_record->AppendGraphicsPipeline(record);
	m_driver_cache_dirty = false;

}

// Its own function: a new branch in GetGraphicsPrograms would cost that function its speed profile (PGO).
PipelineCache::GraphicsPrograms PipelineCache::GetCheckedGraphicsPrograms(
    const HW::VertexShaderInfo& vertex_regs, const HW::PixelShaderInfo& pixel_regs,
    const HW::ShaderRegisters& sh, const HW::Context& context, const HW::UserConfig& user_config,
    std::span<const Prospero::ColorComponentMapping, 8> target_export_mapping, bool pixel_active,
    std::array<ShaderVertexInputInfo, 3>& vertex_info, ShaderPixelInputInfo& pixel_info,
    const NativeDrawShaderInfo& native_draw, ProgramResolution* ahead) {
	// A damaged register (NHL27SHDAMAGE): without programs the draw is skipped (report 437).
	const bool tess_active = user_config.GetPrimType() == Prospero::PrimitiveType::kPatch;
	if (const char* stage = DamagedUserSgprStage(vertex_regs, pixel_regs, tess_active, pixel_active)) [[unlikely]] {
		if (ahead != nullptr) {
			// The execution thread skips the draw and writes the line.
			ahead->reads.Fail();
			return {};
		}
		static std::atomic<uint32_t> count {0};
		if (const auto n = count.fetch_add(1, std::memory_order_relaxed) + 1; n <= 8 || (n & (n - 1)) == 0) {
			std::printf("NHL27SHDAMAGE: draw skipped, its %s shader register asks for too many user registers (count %u) "
			            "vertex=%u tessellation=%u pixel=%u shader=0x%016" PRIx64 "\n",
			            stage, n, vertex_regs.gs_regs.rsrc2.user_sgpr, vertex_regs.hs_regs.rsrc2.user_sgpr,
			            pixel_regs.ps_regs.rsrc2.user_sgpr, pixel_regs.ps_regs.data_addr);
			std::fflush(stdout);
		}
		return {};
	}
	return GetGraphicsPrograms(vertex_regs, pixel_regs, sh, context, user_config, target_export_mapping, pixel_active,
	                           vertex_info, pixel_info, native_draw, ahead);
}

PipelineCache::GraphicsPrograms PipelineCache::GetGraphicsPrograms(
    const HW::VertexShaderInfo& vertex_regs, const HW::PixelShaderInfo& pixel_regs,
    const HW::ShaderRegisters& sh, const HW::Context& context, const HW::UserConfig& user_config,
    std::span<const Prospero::ColorComponentMapping, 8> target_export_mapping, bool pixel_active,
    std::array<ShaderVertexInputInfo, 3>& vertex_info, ShaderPixelInputInfo& pixel_info, const NativeDrawShaderInfo& native_draw, ProgramResolution* ahead) {
	AwaitStartup("first graphics programs");
	FrameBreakdown::Timer prep_timer(FrameBreakdown::g_counters.prep_graphics_programs_ns,
	                                 FrameBreakdown::DetailEnabled());
	const bool tess_active = user_config.GetPrimType() == Prospero::PrimitiveType::kPatch;
	if (ahead != nullptr && tess_active) {
		ahead->reads.Fail();
		return {};
	}
	// Ahead of execution, the vertex fetch tables are read through the resolution's log.
	const ShaderGuestReaderScope reader(ahead != nullptr ? ReadAheadShaderState : nullptr,
	                                    ahead != nullptr ? &ahead->reads : nullptr);
	std::array<ShaderParams, 3> vertex_params;
	if (tess_active) {
		vertex_params = PrepareTessellationPrograms(vertex_regs, context, vertex_info);
	} else {
		vertex_params[0] = PrepareProgram(vertex_regs, context, user_config, vertex_info[0]);
	}
	if (vertex_info[0].logical_stage == ShaderType::Vertex) vertex_info[0].native_draw = native_draw;
	if (ahead != nullptr && ahead->reads.Failed()) {
		return {};
	}
	const bool mesh_active = vertex_info[0].logical_stage == ShaderType::Mesh;
	const bool object_primitive_id = context.HasObjectPrimitiveIdOutput();
	if (object_primitive_id) {
		// CxObjectIdMode: register source plus a 32-bit pipelined primitive-ID addition.
		EXIT_NOT_IMPLEMENTED(sh.m_paClObjprimIdCntl != 2u || mesh_active || tess_active ||
		                     !pixel_active || (sh.m_vgtDrawPayloadCntl & 8u) == 0 ||
		                     user_config.GetPrimType() != Prospero::PrimitiveType::kTriList);
		const auto& target = context.GetRenderTarget(7);
		EXIT_NOT_IMPLEMENTED(Prospero::ResolveRenderTargetFormat(target.info.format,
		                                                       target.info.channel_type)
		                         .buffer_format != Prospero::BufferFormat::k32UInt);
	}
	if (mesh_active) {
		EXIT_NOT_IMPLEMENTED(!m_graphics.mesh_shader_enabled);
		auto& mesh              = vertex_info[0].mesh;
		mesh.host_subgroup_size = m_graphics.subgroup_size;
		const auto& limits      = m_graphics.mesh_shader_properties;
		const auto  logical_threads =
		    mesh.threads_num[0] * mesh.threads_num[1] * mesh.threads_num[2];
		const auto host_threads = ((logical_threads + mesh.wave_size - 1u) / mesh.wave_size) *
		                          std::min(mesh.host_subgroup_size, mesh.wave_size);
		if (host_threads > limits.maxMeshWorkGroupInvocations ||
		    host_threads > limits.maxMeshWorkGroupSize[0] ||
		    mesh.max_vertices > limits.maxMeshOutputVertices ||
		    mesh.max_primitives > limits.maxMeshOutputPrimitives ||
		    mesh.lds_size_dwords * sizeof(uint32_t) > limits.maxMeshSharedMemorySize) {
			EXIT("mesh shader exceeds host limits: threads=%u vertices=%u primitives=%u LDS=%u\n",
			     host_threads, mesh.max_vertices, mesh.max_primitives, mesh.lds_size_dwords);
		}
	}
	ShaderParams pixel_params;
	if (pixel_active) {
		pixel_params      = PrepareProgram(pixel_regs, sh, target_export_mapping, pixel_info);
		static const bool quad_enabled = [] {
			const char* flag = std::getenv("KYTY_PIXEL_QUAD_CORRECT");
			return flag != nullptr && flag[0] == '1';
		}();
		pixel_info.pixel_quad_correct = quad_enabled && m_graphics.pixel_quad_supported;
		pixel_info.object_primitive_id = object_primitive_id;
		for (uint32_t export_index = 0; export_index < 8u; export_index++) {
			const auto slot = ShaderPixelExportTarget(pixel_info.target_shader_mask, export_index);
			if (slot >= 8u || pixel_info.target_output_mode[export_index] == 0u) continue;
			const auto& rt = context.GetRenderTarget(slot);
			const auto target_mask = render_target_mask_slot(context.GetRenderTargetMask(), slot);
			if (rt.base.addr == 0 || target_mask == 0u) continue;
			const auto format = Prospero::ResolveRenderTargetFormat(rt.info.format, rt.info.channel_type);
			if (format.buffer_format != Prospero::BufferFormat::k11_11_10UNorm) continue;
			const auto mapping = pixel_info.target_export_mapping[export_index];
			const auto shader_mask = render_target_mask_slot(pixel_info.target_shader_mask, slot);
			const bool blend = context.GetBlendControl(slot).enable && !rt.info.blend_bypass;
			if (blend || (mapping.ApplyMask(target_mask) & 7u) != 7u ||
			    (mapping.ApplyMask(shader_mask) & 7u) != 7u ||
			    pixel_info.target_output_mode[export_index] != 9u) {
				EXIT("unsupported packed UNorm render-target export: slot=%u export=%u mode=%u "
				     "target_mask=0x%x shader_mask=0x%x mapping=0x%02x blend=%u\n",
				     slot, export_index, pixel_info.target_output_mode[export_index], target_mask,
				     shader_mask, mapping.packed, static_cast<uint32_t>(blend));
			}
			pixel_info.target_packed_unorm_mask |= 1u << export_index;
			pixel_info.target_round_mode |= static_cast<uint8_t>(rt.info.round_mode) << export_index;
		}

		if (!mesh_active && !tess_active && Prospero::IsRectList(user_config.GetPrimType())) {
			pixel_info.parameter_mode = ShaderPixelParameterMode::Rectangle;
		} else if (context.GetModeControl().provoking_vtx_last) {
			pixel_info.parameter_mode = ShaderPixelParameterMode::LastVertex;
		} else {
			pixel_info.parameter_mode = ShaderPixelParameterMode::FirstVertex;
		}
		const auto& blend = context.GetBlendControl(0);
		pixel_info.dual_source_blending =
		    blend.enable && !context.GetRenderTarget(0).info.blend_bypass &&
		    (BlendFactorIsDualSource(blend.color_srcblend) ||
		     BlendFactorIsDualSource(blend.color_destblend) ||
		     (blend.separate_alpha_blend && (BlendFactorIsDualSource(blend.alpha_srcblend) ||
		                                     BlendFactorIsDualSource(blend.alpha_destblend))));
		if (pixel_info.dual_source_blending) {
			// MRT1 supplies the second blend source for target 0.
			pixel_info.target_output_mode[1]    = pixel_info.target_output_mode[0];
			pixel_info.target_export_mapping[1] = pixel_info.target_export_mapping[0];
		} else if (blend.enable && !context.GetRenderTarget(0).info.blend_bypass &&
		           pixel_info.target_output_mode[0] != 0 && pixel_info.target_output_mode[0] != 7 &&
		           std::all_of(std::begin(pixel_info.target_output_mode) + 1,
		                       std::end(pixel_info.target_output_mode),
		                       [](uint8_t mode) { return mode == 0; })) {
			switch (ClassifyBlendMapping(blend, pixel_info.target_export_mapping[0])) {
				case BlendMappingSupport::SourceAlpha:
					pixel_info.alpha_blend_source = ShaderAlphaBlendSource::SourceAlpha;
					break;
				case BlendMappingSupport::SourceAlphaOne:
					pixel_info.alpha_blend_source = ShaderAlphaBlendSource::SourceAlphaOne;
					break;
				case BlendMappingSupport::SourceAlphaZero:
					pixel_info.alpha_blend_source = ShaderAlphaBlendSource::SourceAlphaZero;
					break;
				default: break;
			}
			if (pixel_info.alpha_blend_source != ShaderAlphaBlendSource::None) {
				pixel_info.dual_source_blending     = true;
				pixel_info.target_output_mode[1]    = pixel_info.target_output_mode[0];
				pixel_info.target_export_mapping[1] = {};
			}
		}
	}
	auto&       last_stage   = vertex_info[tess_active ? 2u : 0u];
	const auto& clip_control = context.GetClipControl();
	if (clip_control.clip_disable) {
		const auto& viewport = context.GetScreenViewport().viewports[0];
		const auto& limits   = m_graphics.GetPhysicalDeviceProperties().limits;
		auto&       clip     = last_stage.clip_space;
		clip.scale[0]        = viewport.xscale;
		clip.scale[1]        = viewport.yscale;
		clip.offset[0]       = viewport.xoffset;
		clip.offset[1]       = viewport.yoffset;
		clip.half_extent[0] =
		    static_cast<float>(std::min(limits.maxViewportDimensions[0], 16384u)) * 0.5f;
		clip.half_extent[1] =
		    static_cast<float>(std::min(limits.maxViewportDimensions[1], 16384u)) * 0.5f;
		clip.enabled = true;
	} else if (clip_control.user_clip_planes != 0) {
		// CLIP_DISABLE also disables user planes. How they combine with shader clip and cull
		// distances is unverified; draw push constants only reach VS/mesh and PS, and the
		// generated RECTLIST stages do not forward clip distances.
		EXIT_NOT_IMPLEMENTED((last_stage.pa_cl_vs_out_cntl & 0xffffu) != 0 || tess_active ||
		                     Prospero::IsRectList(user_config.GetPrimType()));
		last_stage.user_clip_planes = clip_control.user_clip_planes;
	} else if (Nhl27Wide::IsMenuDraw(context, vertex_params[tess_active ? 2u : 0u].hash)) [[unlikely]] {
		// x' = x * scale, y' = y * scale: the conversion below computes (x * scale + offset) / half_extent - 1.
		auto& clip = last_stage.clip_space;
		for (uint32_t axis = 0; axis < 2; axis++) {
			clip.scale[axis]       = Nhl27Wide::GetOutput().scale;
			clip.offset[axis]      = 1.0f;
			clip.half_extent[axis] = 1.0f;
		}
		clip.enabled = true;
	}
	uint32_t          push_data_cursor_stage =
	    mesh_active ? ShaderRecompiler::IR::PushData::MeshDrawDwordCount : 0;
	GraphicsPrograms       result;
	if (ahead != nullptr && Common::Experiments::Enabled(Common::Experiments::ProgramLockSplit)) {
		if (pixel_active) {
			result.pixel = m_program_cache->GetAheadUnlocked(pixel_params, pixel_info,
			                                                 push_data_cursor_stage, *ahead);
		}
		if (!ahead->reads.Failed()) {
			result.vertex[0] = m_program_cache->GetAheadUnlocked(vertex_params[0], vertex_info[0],
			                                                     push_data_cursor_stage, *ahead);
		}
		return ahead->reads.Failed() ? GraphicsPrograms {} : result;
	}
	const ProgramLockGuard lock(m_program_lock);
	if (ahead != nullptr) {
		if (pixel_active) {
			result.pixel =
			    m_program_cache->GetAhead(pixel_params, pixel_info, push_data_cursor_stage, *ahead);
		}
		if (!ahead->reads.Failed()) {
			result.vertex[0] = m_program_cache->GetAhead(vertex_params[0], vertex_info[0],
			                                             push_data_cursor_stage, *ahead);
		}
		return ahead->reads.Failed() ? GraphicsPrograms {} : result;
	}
	bool build_failed = false;
	uint32_t push_data_cursor = ShaderRecompiler::IR::PushData::GraphicsDrawDwords(
	    mesh_active, object_primitive_id, last_stage.user_clip_planes);

	if (pixel_active) {
		result.pixel = m_program_cache->Get(pixel_params, pixel_info, push_data_cursor);
		build_failed |= !result.pixel;
	}
	for (uint32_t i = 0; i < (tess_active ? 3u : 1u); i++) {
		result.vertex[i] = m_program_cache->Get(vertex_params[i], vertex_info[i], push_data_cursor);
		build_failed |= !result.vertex[i];
	}
	// NHL debugging: an empty vertex[0] tells the draw path to skip the draw.
	return build_failed ? GraphicsPrograms {} : result;
}

ShaderProgram PipelineCache::GetComputeProgram(const HW::ComputeShaderInfo& regs,
                                               const HW::ShaderRegisters&   sh,
                                               ShaderComputeInputInfo&      input_info,
                                               ProgramResolution*          ahead) {
	AwaitStartup("first compute program");
	FrameBreakdown::Timer prep_timer(FrameBreakdown::g_counters.prep_compute_program_ns,
	                                 FrameBreakdown::DetailEnabled());
	const ShaderGuestReaderScope reader(ahead != nullptr ? ReadAheadShaderState : nullptr,
	                                    ahead != nullptr ? &ahead->reads : nullptr);
	input_info.host_subgroup_size = m_graphics.SupportsComputeWave64() ? 64u : 32u;
	const auto        params      = PrepareProgram(regs, sh, input_info);
	// A shader the guest never registered (see PrepareProgram): the dispatch is skipped.
	if (params.code.empty()) {
		return {};
	}
	if (ahead != nullptr && ahead->reads.Failed()) {
		return {};
	}
	input_info.lds_storage = input_info.lds_size_dwords * 4u >
	    m_graphics.GetPhysicalDeviceProperties().limits.maxComputeSharedMemorySize;
	uint32_t          push_data_cursor = 0;
	const ProgramLockGuard lock(m_program_lock);
	if (ahead != nullptr) {
		return m_program_cache->GetAhead(params, input_info, push_data_cursor, *ahead);
	}
	return m_program_cache->Get(params, input_info, push_data_cursor);
}

ShaderProgram PipelineCache::GetComputeProgramAhead(const HW::ComputeShaderInfo& regs,
                                                    const HW::ShaderRegisters& sh,
                                                    ShaderComputeInputInfo& input_info, ProgramResolution& ahead) {
	AwaitStartup("first compute program ahead");
	input_info.host_subgroup_size = m_graphics.SupportsComputeWave64() ? 64u : 32u;
	const ShaderGuestReaderScope reader(ReadAheadShaderState, &ahead.reads);
	const auto params = PrepareProgram(regs, sh, input_info);
	if (params.code.empty() || ahead.reads.Failed()) {
		return {};
	}
	input_info.lds_storage = input_info.lds_size_dwords * 4u >
	    m_graphics.GetPhysicalDeviceProperties().limits.maxComputeSharedMemorySize;
	uint32_t               push_data_cursor = 0;
	const ProgramLockGuard lock(m_program_lock);
	auto program = m_program_cache->GetAhead(params, input_info, push_data_cursor, ahead);
	return ahead.reads.Failed() ? ShaderProgram {} : program;
}

bool PipelineStaticParameters::operator==(const PipelineStaticParameters& other) const noexcept {
	return std::memcmp(this, &other, sizeof(*this)) == 0;
}

static bool PipelineMemoVerifyEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_DRAWPREP_VERIFY");
		return value != nullptr && value[0] == '1';
	}();
	return enabled;
}

PipelineCache::Pipeline& PipelineCache::GetGraphicsPipeline(
    std::span<const RenderColorInfo> colors, const RenderDepthInfo& depth,
    std::span<const ShaderVertexInputInfo> vertex_info, CommandBuffer& command,
    const ShaderPixelInputInfo* ps_input_info, vk::PrimitiveTopology topology,
    bool primitive_restart_enable, const GraphicsPrograms& programs) {
	const auto& vs_input_info  = vertex_info.front();
	const auto& vertex_program = programs.vertex[0];
	const auto& pixel_program  = programs.pixel;
	KYTY_PROFILER_BLOCK("PipelineCache::CreatePipeline(Gfx)", profiler::colors::DeepOrangeA200);
	AwaitStartup("first graphics pipeline");

	EXIT_IF(colors.size() > RENDER_COLOR_ATTACHMENTS_MAX);
	EXIT_IF(!vertex_program);
	const bool ps_active = ps_input_info != nullptr;
	EXIT_IF(ps_active && !pixel_program);
	const auto color_count = static_cast<uint32_t>(colors.size());

	auto&             ctx = command.GetRegisters();

	const HW::ModeControl& mc = ctx.GetModeControl();

	const auto vs_id = vertex_program.id;
	const auto ps_id = ps_active ? pixel_program.id : 0;

	FrameBreakdown::Timer key_timer(FrameBreakdown::g_pl.key_ns, FrameBreakdown::Verbose());
	// Copied from a default key: initializing its members one by one (the vertex input arrays alone
	// are 64 entries) was 1.9% of the execution thread.
	static const GraphicsPipelineKey default_key {};
	GraphicsPipelineKey              key = default_key;
	for (uint32_t i = 0; i < programs.vertex.size(); i++) {
		key.vertex_shader_ids[i] = programs.vertex[i].id;
	}
	key.ps_shader_id            = ps_id;
	auto& static_params         = key.static_params;
	auto& rendering             = key.rendering;
	rendering.color_count       = 0;
	uint32_t attachment_samples = 0;
	for (uint32_t i = 0; i < color_count; i++) {
		const auto slot = colors[i].target_slot;
		EXIT_IF(slot >= RENDER_COLOR_ATTACHMENTS_MAX);
		rendering.color_count = std::max(rendering.color_count, slot + 1);
		EXIT_IF(!colors[i].image_id || colors[i].desc.view_info.format == vk::Format::eUndefined);
		static_params.color_mask[slot] = colors[i].export_mapping.ApplyMask(
		    render_target_mask_slot(ctx.GetRenderTargetMask(), colors[i].target_slot));
		if (colors[i].desc.info.guest_format == Prospero::BufferFormat::k11_11_10UNorm) {
			static_params.color_mask[slot] = 1u;
		}
		rendering.color_formats[slot] = colors[i].desc.view_info.format;
		if (attachment_samples == 0) {
			attachment_samples = colors[i].desc.info.samples;
		} else if (attachment_samples != colors[i].desc.info.samples) {
			EXIT("mixed color attachment sample counts are unsupported: %u and %u\n",
			     attachment_samples, colors[i].desc.info.samples);
		}
		const auto& rt                        = ctx.GetRenderTarget(colors[i].target_slot);
		const auto& bc                        = ctx.GetBlendControl(colors[i].target_slot);
		auto alpha_source = ShaderAlphaBlendSource::None;
		if (slot == 0 && ps_input_info != nullptr) {
			alpha_source = ps_input_info->alpha_blend_source;
		}
		static_params.blend_enable[slot] = bc.enable && !rt.info.blend_bypass;
		if (static_params.blend_enable[slot] && alpha_source == ShaderAlphaBlendSource::None &&
		    ClassifyBlendMapping(bc, colors[i].export_mapping) != BlendMappingSupport::Direct) {
			static_params.blend_enable[slot] = false;
			static std::atomic_bool warned = false;
			if (!warned.exchange(true, std::memory_order_relaxed)) {
				Log::WriteToConsoleAndLog(fmt::format(
				    "Warning: blending disabled for unsupported color mapping "
				    "(slot={} mapping=0x{:02x} color={}/{} alpha={}/{} separate={}).\n",
				    slot, colors[i].export_mapping.packed, bc.color_srcblend, bc.color_destblend,
				    bc.alpha_srcblend, bc.alpha_destblend, bc.separate_alpha_blend ? 1 : 0));
			}
		}
		if (static_params.blend_enable[slot]) {
			auto blend = bc;
			switch (alpha_source) {
				case ShaderAlphaBlendSource::SourceAlpha:
					blend.color_srcblend  = RemapSourceAlphaFactor(blend.color_srcblend);
					blend.color_destblend = RemapSourceAlphaFactor(blend.color_destblend);
					blend.separate_alpha_blend = false;
					break;
				case ShaderAlphaBlendSource::SourceAlphaOne:
				case ShaderAlphaBlendSource::SourceAlphaZero:
					// The second source carries the mapped source factor; its alpha stays logical Sa.
					blend.color_srcblend = static_cast<uint8_t>(Prospero::BlendFactor::kSrc1Color);
					blend.color_destblend =
					    static_cast<uint8_t>(Prospero::BlendFactor::kOneMinusSrc1Alpha);
					blend.separate_alpha_blend = false;
					break;
				case ShaderAlphaBlendSource::None: break;
			}
			static_params.color_srcblend[slot]       = blend.color_srcblend;
			static_params.color_comb_fcn[slot]       = blend.color_comb_fcn;
			static_params.color_destblend[slot]      = blend.color_destblend;
			static_params.separate_alpha_blend[slot] = blend.separate_alpha_blend;
			if (blend.separate_alpha_blend) {
				static_params.alpha_srcblend[slot]  = blend.alpha_srcblend;
				static_params.alpha_comb_fcn[slot]  = blend.alpha_comb_fcn;
				static_params.alpha_destblend[slot] = blend.alpha_destblend;
			}
		}
	}
	const bool with_depth =
	    depth.desc.view_info.format != vk::Format::eUndefined && static_cast<bool>(depth.image_id);
	if (with_depth) {
		const auto aspects       = ImageViewOps::DepthAspectMask(depth.desc.view_info.format);
		rendering.depth_format   = aspects & vk::ImageAspectFlagBits::eDepth
		                               ? depth.desc.view_info.format
		                               : vk::Format::eUndefined;
		rendering.stencil_format = aspects & vk::ImageAspectFlagBits::eStencil
		                               ? depth.desc.view_info.format
		                               : vk::Format::eUndefined;
		if (attachment_samples == 0) {
			attachment_samples = depth.desc.info.samples;
		} else if (attachment_samples != depth.desc.info.samples) {
			EXIT("mixed color/depth sample counts are unsupported: %u and %u\n", attachment_samples,
			     depth.desc.info.samples);
		}
	}
	if (color_count == 0 && !with_depth) {
		attachment_samples = render_sample_count(ctx.GetAaConfig().msaa_num_samples);
		EXIT_IF(!static_cast<bool>(
		    m_graphics.GetPhysicalDeviceProperties().limits.framebufferNoAttachmentsSampleCounts &
		    vulkan_sample_count(attachment_samples)));
	}
	EXIT_IF(attachment_samples == 0 ||
	        vulkan_sample_count(attachment_samples) == vk::SampleCountFlagBits {});

	if (ps_active && depth.depth_test_enable && ps_input_info->ps_execute_on_noop) {
		static std::atomic<uint32_t> log_count {0};
		if (log_count.fetch_add(1, std::memory_order_relaxed) < 16) {
			LOGF("Pipeline: temporary: accepting EXEC_ON_NOOP with depth test enabled\n");
		}
	}

	const auto& clip_control               = ctx.GetClipControl();
	static_params.negative_one_to_one      = !clip_control.dx_clip_space;
	static_params.depth_clip_enable        = clip_control.IsZClipEnabled();
	static_params.topology                 = topology;
	static_params.primitive_restart_enable = primitive_restart_enable;
	static_params.samples                  = attachment_samples;
	static_params.sample_shading_enable =
	    ps_active && attachment_samples > 1 && ps_input_info->ps_sample_shading;
	if (static_params.sample_shading_enable && !m_graphics.sample_rate_shading_enabled) {
		EXIT("Pipeline: sample-rate shading is required but unsupported by the host\n");
	}
	static_params.alpha_to_coverage_enable = ps_active && ctx.GetShaderRegisters().AlphaToMask();
	const bool rect_list = Prospero::IsRectList(command.GetUserConfig().GetPrimType());
	static_params.cull_back  = !rect_list && mc.cull_back;
	static_params.cull_front = !rect_list && mc.cull_front;
	static_params.face       = mc.face;
	static_params.provoking_vtx_last = mc.provoking_vtx_last;
	static_params.polygon_mode =
	    ResolvePolygonMode(mc, static_params.cull_front, static_params.cull_back);

	if (vs_input_info.stage.program->stage != ShaderType::Mesh) {
		EXIT_IF(vs_input_info.buffers_num < 0 ||
		        vs_input_info.buffers_num > ShaderVertexInputInfo::RES_MAX ||
		        vs_input_info.resources_num < 0 ||
		        vs_input_info.resources_num > ShaderVertexInputInfo::RES_MAX);
		key.vertex_input.binding_count   = static_cast<uint8_t>(vs_input_info.buffers_num);
		key.vertex_input.attribute_count = static_cast<uint8_t>(vs_input_info.resources_num);
		for (int binding = 0; binding < vs_input_info.buffers_num; binding++) {
			const auto& buffer = vs_input_info.buffers[binding];
			key.vertex_input.bindings[binding] = {.stride   = buffer.stride,
			                                      .instance = buffer.fetch_index != 0};
		}
		for (int attribute = 0; attribute < vs_input_info.resources_num; attribute++) {
			const auto binding = vs_input_info.resources_dst[attribute].buffer_index;
			EXIT_IF(binding < 0 || binding >= vs_input_info.buffers_num);
			key.vertex_input.attributes[attribute] = {
			    .offset = static_cast<uint32_t>(vs_input_info.resources[attribute].Base48() -
			                                    vs_input_info.buffers[binding].addr),
			    .binding = static_cast<uint8_t>(binding),
			};
		}
	}

	key_timer.Stop();
	{
		FrameBreakdown::Timer lookup_timer(FrameBreakdown::g_pl.lookup_ns, FrameBreakdown::Verbose());
		FrameBreakdown::VAdd(FrameBreakdown::g_pl.lookups);
		// A key equal to the previous call's key maps to the previous call's pipeline (the map never changes an
		// existing entry), so the hash + lookup can be skipped. The compare also feeds the key_repeat counter.
		const bool memo_on = Common::RuntimeFlags::CurrentBit(Common::RuntimeFlags::kBitPipelineMemo);
		if (m_last_pipeline != nullptr && (memo_on || FrameBreakdown::Verbose()) && key == m_last_key) {
			FrameBreakdown::VAdd(FrameBreakdown::g_pl.key_repeats);
			if (memo_on) {
				static uint32_t verify_tick = 0;
				if (PipelineMemoVerifyEnabled() && (++verify_tick & 63u) == 0) {
					const auto full = m_graphics_pipelines.find(key);
					FrameBreakdown::VAdd(FrameBreakdown::g_pl.memo_verify);
					if (full == m_graphics_pipelines.end() || full->second.get() != m_last_pipeline) {
						FrameBreakdown::VAdd(FrameBreakdown::g_pl.memo_mismatch);
						std::fprintf(stderr, "NHL27PIPELINE memo mismatch: graphics key (vs=%" PRIu64 " ps=%" PRIu64 ")\n",
						             vs_id, ps_id);
						std::fflush(stderr);
						if (full != m_graphics_pipelines.end()) {
							m_last_pipeline = full->second.get();
						}
					}
				}
				return *m_last_pipeline;
			}
		}
		if (auto iter = m_graphics_pipelines.find(key); iter != m_graphics_pipelines.end()) {
			if (iter->second->prebuilt) [[unlikely]] {
				UsePrebuiltGraphics(*iter->second, key, vertex_info, ps_input_info, programs);
				m_graphics_pipeline_programs.insert(vs_id);
				if (ps_id != 0) {
					m_graphics_pipeline_programs.insert(ps_id);
				}
			}
			if (memo_on || FrameBreakdown::Verbose()) {
				m_last_key      = key;
				m_last_pipeline = iter->second.get();
			}
			return *iter->second;
		}
	}

	// KYTY_ASYNC_GRAPHICS_PIPELINES: a pipeline the background thread built for this key. Not
	// with a debug dump (it dumps the inputs of the create below).
	if (m_async_graphics && !graphics_debug_dump_enabled()) [[unlikely]] {
		if (auto* adopted = AdoptAsyncGraphics(key, vertex_info, ps_input_info, programs); adopted != nullptr) {
			m_graphics_pipeline_programs.insert(vs_id);
			if (ps_id != 0) {
				m_graphics_pipeline_programs.insert(ps_id);
			}
			return *adopted;
		}
	}

	if (graphics_debug_dump_enabled()) {
		ShaderDbgDumpInputInfo(vs_input_info);
		if (ps_active) {
			ShaderDbgDumpInputInfo(*ps_input_info);
		}
		LOGF("PipelineTrace: shader modules VS=%" PRIu64 " module=%p PS=%" PRIu64 " module=%p\n",
		     vs_id, static_cast<void*>(vertex_program.module), ps_id,
		     static_cast<void*>(pixel_program.module));
	}

	auto cached = std::make_unique<Pipeline>();
	LogPipelineTrace("CreatePipelineInternal begin", vs_id, ps_id);
	const auto first_use_begin = std::chrono::steady_clock::now();
	{
		Common::DebugCounters::ScopedTimer timer(Common::DebugCounters::Counter::PipelinesCreated,
		                                         Common::DebugCounters::Counter::PipelineCreateNs,
		                                         Common::DebugCounters::Peak::PipelineCreateNs);
		const std::shared_lock guard(m_driver_cache_guard); // Save() may run on the window's thread
		CreatePipelineInternal(m_graphics, *cached, rendering, key.vertex_input, vertex_info,
		                       ps_input_info, programs, static_params, m_driver_cache);
	}
	{
		const int new_programs = (m_graphics_pipeline_programs.insert(vs_id).second ? 1 : 0) +
		                         (ps_id != 0 && m_graphics_pipeline_programs.insert(ps_id).second ? 1 : 0);
		LogFirstUse("graphics", first_use_begin, vs_id, ps_id, new_programs);
	}
	if (m_pipeline_wait_budget.count() != 0) [[unlikely]] {
		NotePipelineWait(key, std::chrono::steady_clock::now() - first_use_begin);
	}
	if (m_async_graphics) [[unlikely]] {
		m_async_graphics_inline++;
		LogAsyncGraphics(false);
	}
	LogPipelineTrace("CreatePipelineInternal done", vs_id, ps_id);
	m_unsaved_pipelines.fetch_add(1, std::memory_order_relaxed);

	EXIT_NOT_IMPLEMENTED(cached->pipeline == nullptr);
	EXIT_NOT_IMPLEMENTED(cached->pipeline_layout == nullptr);

	RecordGraphicsPipeline(key, vertex_info, ps_input_info);
	StoreGraphicsPipeline(key, vertex_info, ps_input_info);
	auto [iter, inserted] = m_graphics_pipelines.emplace(std::move(key), std::move(cached));
	EXIT_IF(!inserted);
	CheckpointDriverCache();

	return *iter->second;
}

PipelineCache::Pipeline&
PipelineCache::GetComputePipeline(const ShaderComputeInputInfo& input_info,
                                  const ShaderProgram&          compute_program) {
	KYTY_PROFILER_BLOCK("PipelineCache::CreatePipeline(Compute)", profiler::colors::RedA100);
	AwaitStartup("first compute pipeline");

	EXIT_IF(!compute_program);

	FrameBreakdown::VAdd(FrameBreakdown::g_pl.cs_lookups);
	if (m_last_compute_id == compute_program.id) {
		FrameBreakdown::VAdd(FrameBreakdown::g_pl.cs_repeats);
	}
	m_last_compute_id = compute_program.id;
	if (auto iter = m_compute_pipelines.find(compute_program.id);
	    iter != m_compute_pipelines.end()) {
		NotePipelineUse(*iter->second);
		return *iter->second;
	}

	if (graphics_debug_dump_enabled()) {
		ShaderDbgDumpInputInfo(input_info);
	}

	// KYTY_ASYNC_COMPUTE_PIPELINES: a compile worker may have created it with the program.
	std::unique_ptr<Pipeline> cached;
	if (m_program_cache->async_compute) {
		const std::lock_guard lock(m_async_compute_mutex);
		if (auto found = m_async_compute_pipelines.find(compute_program.id); found != m_async_compute_pipelines.end()) {
			cached = std::move(found->second);
			m_async_compute_pipelines.erase(found);
		}
	}
	const bool adopted         = cached != nullptr;
	const auto first_use_begin = std::chrono::steady_clock::now();
	if (!adopted) {
		cached = std::make_unique<Pipeline>();
		Common::DebugCounters::ScopedTimer timer(Common::DebugCounters::Counter::PipelinesCreated,
		                                         Common::DebugCounters::Counter::PipelineCreateNs,
		                                         Common::DebugCounters::Peak::PipelineCreateNs);
		const std::shared_lock guard(m_driver_cache_guard); // Save() may run on the window's thread
		CreatePipelineInternal(m_graphics, *cached, input_info, compute_program.module,
		                       m_driver_cache);
	}
	LogFirstUse(adopted ? "compute-worker" : "compute", first_use_begin, compute_program.id, 0);
	if (m_program_cache->async_compute) {
		LogAsyncCompute(adopted);
	}
	m_unsaved_pipelines.fetch_add(1, std::memory_order_relaxed);


	EXIT_NOT_IMPLEMENTED(cached->pipeline == nullptr);
	EXIT_NOT_IMPLEMENTED(cached->pipeline_layout == nullptr);

	StoreComputePipeline(input_info, compute_program);
if (m_record != nullptr && m_record->IsOpen() && m_program_cache->replaying == nullptr) {
        const auto ordinal = m_program_cache->Ordinal(compute_program.id);
        if (ordinal != PipelineRecord::NoProgram) m_record->AppendComputePipeline({ordinal, input_info});
    }
    auto [iter, inserted] = m_compute_pipelines.emplace(compute_program.id, std::move(cached));
	EXIT_IF(!inserted);
	CheckpointDriverCache();

	return *iter->second;
}

// KYTY_ASYNC_GRAPHICS_PIPELINES: the background thread. Waits until the compile workers have
// compiled the store's programs, resolves the records' program names as PrebuildPipelines does,
// and builds each record's pipeline unless the execution thread made the key already. It yields
// while the workers have jobs of draws on screen. Rectangle lists (their create builds extra
// shaders) and multi-stage records stay with the execution thread.
void PipelineCache::BuildLateGraphics(const std::stop_token& stop) {
	KYTY_PROFILER_THREAD("Thread_LateGraphicsPipelines");
	const auto start   = std::chrono::steady_clock::now();
	const auto seconds = [start] {
		return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	};
	while (!stop.stop_requested() && m_program_cache->stored_pending.load(std::memory_order_acquire) != 0 &&
	       std::chrono::steady_clock::now() - start < std::chrono::minutes(3)) {
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	if (stop.stop_requested()) {
		return;
	}
	const double waited = seconds();
	// As PrebuildPipelines (kept apart so the start-up path stays as it was).
	struct Resolved {
		ShaderProgram      handle;
		ShaderStageRuntime stage;
	};
	static const ShaderRecompiler::IR::ResourceSnapshot no_resources {};
	std::unordered_map<uint64_t, Resolved> resolved;
	std::unordered_set<uint64_t>           ambiguous;
	{
		const ProgramLockGuard lock(m_program_lock);
		for (const auto& [key, entry]: m_program_cache->programs) {
			for (const auto& permutation: entry.permutations) {
				const auto uid = m_program_cache->uids.find(permutation.handle.id);
				if (uid == m_program_cache->uids.end()) {
					continue;
				}
				// The create reads only the program (never the resources, which the execution
				// thread changes per draw). Entries and permutations are never moved or removed.
				const bool inserted =
				    resolved
				        .try_emplace(uid->second,
				                     Resolved {permutation.handle, {.program = &permutation.program, .resources = &no_resources}})
				        .second;
				if (!inserted) {
					ambiguous.insert(uid->second);
				}
			}
		}
	}
	for (const auto uid: ambiguous) {
		resolved.erase(uid);
	}
	size_t built = 0, present = 0, unresolved = 0, skipped = 0, failed = 0, late = 0;
	for (auto& record: m_late_records) {
		if (stop.stop_requested()) {
			break;
		}
		if (record.compute || record.static_params.topology == vk::PrimitiveTopology::ePatchList) {
			skipped++;
			continue;
		}
		const auto program = resolved.find(record.program_uid);
		const auto pixel   = record.pixel ? resolved.find(record.pixel_uid) : resolved.end();
		if (program == resolved.end() || (record.pixel && pixel == resolved.end())) {
			unresolved++;
			continue;
		}
		auto vertex = std::make_unique<ShaderVertexInputInfo>();
		std::memcpy(vertex.get(), record.input_info.data(), sizeof(ShaderVertexInputInfo));
		std::unique_ptr<ShaderPixelInputInfo> pixel_info;
		if (record.pixel) {
			pixel_info = std::make_unique<ShaderPixelInputInfo>();
			std::memcpy(pixel_info.get(), record.pixel_info.data(), sizeof(ShaderPixelInputInfo));
		}
		const auto vertex_stage = program->second.stage.program->stage;
		const bool usable =
		    record.input_info.size() == sizeof(ShaderVertexInputInfo) &&
		    (!record.pixel || record.pixel_info.size() == sizeof(ShaderPixelInputInfo)) &&
		    vertex->logical_stage == ShaderType::Vertex && vertex->resources_num >= 0 &&
		    vertex->resources_num <= ShaderVertexInputInfo::RES_MAX && vertex->buffers_num >= 0 &&
		    vertex->buffers_num <= ShaderVertexInputInfo::RES_MAX && vertex_stage != ShaderType::Pixel &&
		    vertex_stage != ShaderType::Compute && vertex_stage != ShaderType::Mesh &&
		    (!record.pixel || (pixel_info->input_num <= std::size(pixel_info->interpolator_settings) &&
		                       pixel->second.stage.program->stage == ShaderType::Pixel));
		if (!usable) {
			skipped++;
			continue;
		}
		GraphicsPipelineKey key;
		key.rendering            = record.rendering;
		key.vertex_shader_ids[0] = program->second.handle.id;
		key.ps_shader_id         = record.pixel ? pixel->second.handle.id : 0;
		key.vertex_input         = record.vertex_input;
		key.static_params        = record.static_params;
		{
			const std::lock_guard lock(m_async_graphics_mutex);
			if (m_inline_graphics_keys.contains(key) || m_async_graphics_pipelines.contains(key)) {
				present++;
				continue;
			}
		}
		// Draws on screen first: the workers' live jobs, then this thread.
		while (!stop.stop_requested() && m_program_cache->queue.Stats().live_left != 0) {
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		vertex->stage = program->second.stage;
		GraphicsPrograms programs;
		programs.vertex[0] = program->second.handle;
		if (record.pixel) {
			pixel_info->stage = pixel->second.stage;
			programs.pixel    = pixel->second.handle;
		}
		auto pipeline = std::make_unique<Pipeline>();
		bool ok       = false;
		try {
			const Common::SoftExitScope soft_exit(true);
			const std::shared_lock      guard(m_driver_cache_guard);
			CreatePipelineInternal(m_graphics, *pipeline, key.rendering, key.vertex_input,
			                       std::span<const ShaderVertexInputInfo>(vertex.get(), 1), pixel_info.get(), programs,
			                       key.static_params, m_driver_cache);
			ok = pipeline->pipeline != nullptr && pipeline->pipeline_layout != nullptr;
		} catch (const Common::SoftExitError& error) {
			std::printf("NHL27ASYNCGFX: background create failed (%s); the draw creates it\n", error.what());
			std::fflush(stdout);
		}
		if (!ok) {
			DestroyPipeline(*pipeline);
			failed++;
			m_async_graphics_failed.fetch_add(1, std::memory_order_relaxed);
			continue;
		}
		pipeline->prebuilt    = true;
		pipeline->input_check = GraphicsInputCheck(key.vertex_input, key.static_params, *vertex, pixel_info.get());
		m_unsaved_pipelines.fetch_add(1, std::memory_order_relaxed);
		m_async_graphics_created.fetch_add(1, std::memory_order_relaxed);
		{
			const std::lock_guard lock(m_async_graphics_mutex);
			if (!m_inline_graphics_keys.contains(key)) {
				m_async_graphics_pipelines.try_emplace(std::move(key), std::move(pipeline));
			}
		}
		if (pipeline != nullptr) {
			// A draw made the key while this thread built it.
			DestroyPipeline(*pipeline);
			late++;
			m_async_graphics_late.fetch_add(1, std::memory_order_relaxed);
		} else {
			built++;
		}
	}
	std::printf("NHL27ASYNCGFX: background thread done in %.1fs (%.1fs waiting for the programs): built=%zu "
	            "present=%zu unresolved=%zu skipped=%zu failed=%zu drawn_first=%zu of %zu%s\n",
	            seconds(), waited, built, present, unresolved, skipped, failed, late, m_late_records.size(),
	            stop.stop_requested() ? " (stopped)" : "");
	std::fflush(stdout);
	m_late_records.clear();
	m_late_records.shrink_to_fit();
}

// Execution thread (KYTY_ASYNC_GRAPHICS_PIPELINES): the pipeline the background thread built for
// the key, now in m_graphics_pipelines, or null (the caller creates it, and the key is listed so
// the thread does not build it). As UsePrebuiltGraphics: the pipeline is used when the draw brings
// the inputs it was built from, otherwise this draw makes the key's pipeline.
PipelineCache::Pipeline* PipelineCache::AdoptAsyncGraphics(GraphicsPipelineKey&                   key,
                                                           std::span<const ShaderVertexInputInfo> vertex_info,
                                                           const ShaderPixelInputInfo*            ps_input_info,
                                                           const GraphicsPrograms&                programs) {
	if (s_ahead_mode == 1) {
		NoteAheadMiss(key);
	}
	std::unique_ptr<Pipeline> pipeline = s_ahead_mode == 2 ? TakeAhead(key) : nullptr;
	const bool                ahead    = pipeline != nullptr;
	if (!ahead && m_late_graphics) {
		const std::lock_guard lock(m_async_graphics_mutex);
		if (auto found = m_async_graphics_pipelines.find(key); found != m_async_graphics_pipelines.end()) {
			pipeline = std::move(found->second);
			m_async_graphics_pipelines.erase(found);
		} else {
			m_inline_graphics_keys.insert(key);
		}
	}
	if (pipeline == nullptr) {
		return nullptr;
	}
	const auto begin  = std::chrono::steady_clock::now();
	pipeline->prebuilt = false;
	const bool same_inputs =
	    vertex_info.size() == 1 &&
	    pipeline->input_check == GraphicsInputCheck(key.vertex_input, key.static_params, vertex_info[0], ps_input_info);
	if (ahead) {
		// Not from the store, as the late pipelines are: the next start builds it before play.
		m_ahead_rebuilt += same_inputs ? 0 : 1;
		RecordGraphicsPipeline(key, vertex_info, ps_input_info);
		StoreGraphicsPipeline(key, vertex_info, ps_input_info);
	}
	if (same_inputs) {
		m_async_graphics_adopted++;
	} else {
		m_async_graphics_rebuilt++;
		DestroyPipeline(*pipeline);
		const std::shared_lock guard(m_driver_cache_guard); // Save() may run on the window's thread
		CreatePipelineInternal(m_graphics, *pipeline, key.rendering, key.vertex_input, vertex_info, ps_input_info,
		                       programs, key.static_params, m_driver_cache);
		m_unsaved_pipelines.fetch_add(1, std::memory_order_relaxed);
		EXIT_NOT_IMPLEMENTED(pipeline->pipeline == nullptr);
		EXIT_NOT_IMPLEMENTED(pipeline->pipeline_layout == nullptr);
	}
	LogFirstUse(same_inputs ? "graphics-async" : "graphics-async-rebuilt", begin, key.vertex_shader_ids[0],
	            key.ps_shader_id);
	LogAsyncGraphics(false);
	auto [iter, inserted] = m_graphics_pipelines.emplace(std::move(key), std::move(pipeline));
	EXIT_IF(!inserted);
	CheckpointDriverCache();
	if (Common::RuntimeFlags::CurrentBit(Common::RuntimeFlags::kBitPipelineMemo) || FrameBreakdown::Verbose()) {
		m_last_key      = iter->first;
		m_last_pipeline = iter->second.get();
	}
	return iter->second.get();
}

// The key GetGraphicsPipeline will build for a draw, from its registers and resolved programs alone:
// no texture cache, no guest memory, and false instead of an EXIT for anything it does not know.
// A wrong prediction is harmless (the draw creates its own pipeline), so this follows
// GetGraphicsPipeline but is not shared with it: that function is hot and its profile is kept.
bool PipelineCache::PredictGraphicsKey(const HW::Context& ctx, const HW::UserConfig& user_config,
                                       const ShaderVertexInputInfo& vertex_info,
                                       const ShaderPixelInputInfo* pixel_info, const GraphicsPrograms& programs,
                                       vk::PrimitiveTopology topology, uint32_t color_output_mask,
                                       GraphicsPipelineKey& key) const {
	if (!programs.vertex[0] || programs.vertex[1] || (pixel_info != nullptr && !programs.pixel) ||
	    vertex_info.stage.program == nullptr || vertex_info.stage.program->stage == ShaderType::Mesh) {
		return false;
	}
	key.vertex_shader_ids[0] = programs.vertex[0].id;
	key.ps_shader_id         = pixel_info != nullptr ? programs.pixel.id : 0;
	auto& state              = key.static_params;
	auto& rendering          = key.rendering;
	uint32_t mrt_mask = 0;
	if (pixel_info != nullptr) {
		for (const auto& output: pixel_info->stage.program->info.outputs) {
			if (output.kind == ShaderRecompiler::IR::StageOutputKind::Mrt ||
			    output.kind == ShaderRecompiler::IR::StageOutputKind::ObjectPrimitiveId) {
				mrt_mask |= 1u << output.location;
			}
		}
	}
	mrt_mask &= color_output_mask;
	uint32_t samples = 0;
	for (uint32_t slot = 0; slot < RENDER_COLOR_ATTACHMENTS_MAX; slot++) {
		const auto& rt   = ctx.GetRenderTarget(slot);
		const auto  mask = render_target_mask_slot(ctx.GetRenderTargetMask(), slot);
		if ((mrt_mask & (1u << slot)) == 0 || rt.base.addr == 0 || mask == 0) {
			continue;
		}
		const auto target = TextureGetRenderTargetFormat(rt.info.format, rt.info.channel_type, rt.info.channel_order);
		const auto count  = render_sample_count(rt.attrib.num_fragments);
		if (target.bytes_per_element == 0 || count == 0 || (samples != 0 && samples != count)) {
			return false;
		}
		samples                       = count;
		rendering.color_count         = slot + 1;
		rendering.color_formats[slot] = target.format;
		state.color_mask[slot]        = target.guest_format == Prospero::BufferFormat::k11_11_10UNorm
		                                    ? 1u
		                                    : target.export_mapping.ApplyMask(mask);
		auto       blend  = ctx.GetBlendControl(slot);
		const auto source = slot == 0 ? pixel_info->alpha_blend_source : ShaderAlphaBlendSource::None;
		state.blend_enable[slot] = blend.enable && !rt.info.blend_bypass &&
		                           (source != ShaderAlphaBlendSource::None ||
		                            ClassifyBlendMapping(blend, target.export_mapping) == BlendMappingSupport::Direct);
		if (!state.blend_enable[slot]) {
			continue;
		}
		if (source == ShaderAlphaBlendSource::SourceAlpha) {
			blend.color_srcblend       = RemapSourceAlphaFactor(blend.color_srcblend);
			blend.color_destblend      = RemapSourceAlphaFactor(blend.color_destblend);
			blend.separate_alpha_blend = false;
		} else if (source != ShaderAlphaBlendSource::None) {
			blend.color_srcblend       = static_cast<uint8_t>(Prospero::BlendFactor::kSrc1Color);
			blend.color_destblend      = static_cast<uint8_t>(Prospero::BlendFactor::kOneMinusSrc1Alpha);
			blend.separate_alpha_blend = false;
		}
		state.color_srcblend[slot]       = blend.color_srcblend;
		state.color_comb_fcn[slot]       = blend.color_comb_fcn;
		state.color_destblend[slot]      = blend.color_destblend;
		state.separate_alpha_blend[slot] = blend.separate_alpha_blend;
		if (blend.separate_alpha_blend) {
			state.alpha_srcblend[slot]  = blend.alpha_srcblend;
			state.alpha_comb_fcn[slot]  = blend.alpha_comb_fcn;
			state.alpha_destblend[slot] = blend.alpha_destblend;
		}
	}
	if (DepthStencilTargetWanted(ctx)) {
		const auto& z      = ctx.GetDepthRenderTarget();
		const auto  format = HostDepthAttachmentFormat(m_graphics, z);
		if (format != vk::Format::eUndefined) {
			const auto count   = render_sample_count(z.z_info.num_samples);
			const auto aspects = ImageViewOps::DepthAspectMask(format);
			if (samples != 0 && samples != count) {
				return false;
			}
			samples = count;
			if (aspects & vk::ImageAspectFlagBits::eDepth) {
				rendering.depth_format = format;
			}
			if (aspects & vk::ImageAspectFlagBits::eStencil) {
				rendering.stencil_format = format;
			}
		}
	}
	if (samples == 0) {
		samples = render_sample_count(ctx.GetAaConfig().msaa_num_samples);
	}
	if (samples == 0) {
		return false;
	}
	const auto& clip = ctx.GetClipControl();
	const auto& mode = ctx.GetModeControl();
	const bool  rect = Prospero::IsRectList(user_config.GetPrimType());
	state.negative_one_to_one = !clip.dx_clip_space;
	state.depth_clip_enable   = clip.IsZClipEnabled();
	state.topology            = topology;
	// As ResolvePrimitiveRestart for an indexed draw whose reset index is the largest index.
	const bool strip = topology == vk::PrimitiveTopology::eLineStrip || topology == vk::PrimitiveTopology::eTriangleStrip ||
	                   user_config.GetPrimType() == Prospero::PrimitiveType::kTriFan;
	state.primitive_restart_enable = strip && (user_config.GetPrimitiveResetControl() & 0x1u) != 0 &&
	                                 (ctx.GetPrimitiveResetIndex() & 0xffffu) == 0xffffu;
	state.samples                  = samples;
	state.sample_shading_enable    = pixel_info != nullptr && samples > 1 && pixel_info->ps_sample_shading;
	if (state.sample_shading_enable && !m_graphics.sample_rate_shading_enabled) {
		return false;
	}
	state.alpha_to_coverage_enable = pixel_info != nullptr && ctx.GetShaderRegisters().AlphaToMask();
	state.cull_back                = !rect && mode.cull_back;
	state.cull_front               = !rect && mode.cull_front;
	state.face                     = mode.face;
	state.provoking_vtx_last       = mode.provoking_vtx_last;
	state.polygon_mode             = ResolvePolygonMode(mode, state.cull_front, state.cull_back);
	if (vertex_info.buffers_num < 0 || vertex_info.buffers_num > ShaderVertexInputInfo::RES_MAX ||
	    vertex_info.resources_num < 0 || vertex_info.resources_num > ShaderVertexInputInfo::RES_MAX) {
		return false;
	}
	key.vertex_input.binding_count   = static_cast<uint8_t>(vertex_info.buffers_num);
	key.vertex_input.attribute_count = static_cast<uint8_t>(vertex_info.resources_num);
	for (int binding = 0; binding < vertex_info.buffers_num; binding++) {
		const auto& buffer                 = vertex_info.buffers[binding];
		key.vertex_input.bindings[binding] = {.stride = buffer.stride, .instance = buffer.fetch_index != 0};
	}
	for (int attribute = 0; attribute < vertex_info.resources_num; attribute++) {
		const auto binding = vertex_info.resources_dst[attribute].buffer_index;
		if (binding < 0 || binding >= vertex_info.buffers_num) {
			return false;
		}
		key.vertex_input.attributes[attribute] = {
		    .offset  = static_cast<uint32_t>(vertex_info.resources[attribute].Base48() - vertex_info.buffers[binding].addr),
		    .binding = static_cast<uint8_t>(binding),
		};
	}
	return true;
}

void PipelineCache::BeginAheadDraw() noexcept {
	ProgramCache::ahead_queued.reset();
}

bool PipelineCache::AheadDrawQueued() noexcept {
	return ProgramCache::ahead_queued.has_value();
}

void PipelineCache::QueueAheadRetry(std::function<void()> retry) {
	if (!m_ahead_ready.load(std::memory_order_acquire)) {
		return;
	}
	{
		const std::lock_guard lock(m_retry_mutex);
		// Many draws share a new program. Those that are left out make their pipeline themselves.
		if (m_retries.size() >= 512) {
			return;
		}
		m_retries.push_back(std::move(retry));
	}
	m_retry_ready.notify_one();
}

void PipelineCache::RetryAhead() {
	KYTY_PROFILER_THREAD("Thread_AheadRetry");
	for (;;) {
		std::function<void()> retry;
		{
			std::unique_lock lock(m_retry_mutex);
			m_retry_ready.wait(lock, [this] { return m_retry_stop.load() || !m_retries.empty(); });
			if (m_retry_stop.load()) {
				return;
			}
			retry = std::move(m_retries.front());
			m_retries.pop_front();
		}
		retry();
	}
}

bool PipelineCache::AwaitAheadPrograms() {
	if (s_ahead_mode != 2 || !ProgramCache::ahead_queued || !m_ahead_ready.load(std::memory_order_acquire)) {
		return false;
	}
	const auto key = *ProgramCache::ahead_queued;
	ProgramCache::ahead_queued.reset();
	// New programs: new pipelines follow.
	const auto begin = std::chrono::steady_clock::now();
	m_ahead_until.store((begin + std::chrono::minutes(1)).time_since_epoch() / std::chrono::nanoseconds(1),
	                    std::memory_order_relaxed);
	m_ahead_retries.fetch_add(1, std::memory_order_relaxed);
	for (;;) {
		{
			const ProgramLockGuard lock(m_program_lock);
			if (!m_program_cache->in_flight.contains(key)) {
				return true;
			}
		}
		// The worker may need the execution thread (a page the GPU wrote): never wait without an end.
		if (m_retry_stop.load(std::memory_order_relaxed) || std::chrono::steady_clock::now() - begin > std::chrono::seconds(4)) {
			m_ahead_timeouts.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		std::this_thread::sleep_for(std::chrono::microseconds(200));
	}
}

// Resolve threads: the draw's predicted key, at the first draw that has it.
void PipelineCache::NoteGraphicsAhead(const HW::Context& context, const HW::UserConfig& user_config,
                                      const ShaderVertexInputInfo& vertex_info, const ShaderPixelInputInfo* pixel_info,
                                      const GraphicsPrograms& programs, vk::PrimitiveTopology topology,
                                      uint32_t color_output_mask) {
	// Only near new pipelines: in play with a full store nothing is predicted.
	if (s_ahead_mode == 2 &&
	    (!m_ahead_ready.load(std::memory_order_acquire) ||
	     std::chrono::steady_clock::now().time_since_epoch() >
	         std::chrono::nanoseconds(m_ahead_until.load(std::memory_order_relaxed)))) {
		return;
	}
	static const GraphicsPipelineKey default_key {};
	GraphicsPipelineKey              key = default_key;
	if (!PredictGraphicsKey(context, user_config, vertex_info, pixel_info, programs, topology, color_output_mask, key)) {
		m_ahead_none.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	if (s_ahead_mode == 2) {
		m_ahead.Offer(key, [&] {
			// The resolution's storage is used again by a later draw: the builder gets copies. The
			// create reads only the programs of the stages, never their resources (as at start-up).
			static const ShaderRecompiler::IR::ResourceSnapshot no_resources {};
			auto input              = std::make_unique<AheadInput>();
			input->programs         = programs;
			input->vertex           = std::make_unique<ShaderVertexInputInfo>(vertex_info);
			input->vertex->stage.resources = &no_resources;
			if (pixel_info != nullptr) {
				input->pixel                  = std::make_unique<ShaderPixelInputInfo>(*pixel_info);
				input->pixel->stage.resources = &no_resources;
			}
			return input;
		});
		return;
	}
	const std::lock_guard lock(m_ahead_mutex);
	if (!m_ahead_seen.contains(key)) {
		m_ahead_seen.emplace(key, AheadEntry {.seen = std::chrono::steady_clock::now()});
	}
}

// The end of the start-up (KYTY_PIPELINE_AHEAD=2): the pipelines it built are known, and the builders start.
void PipelineCache::StartAhead() {
	if (s_ahead_mode != 2) {
		return;
	}
	for (const auto& [key, pipeline]: m_graphics_pipelines) {
		m_ahead.Know(key);
	}
	// Normal priority, as the compile workers: a draw may wait for one of them.
	const auto& topology = Common::Thread::GetCpuTopology();
	const auto  logical  = topology.valid && topology.logical != 0 ? topology.logical : std::thread::hardware_concurrency();
	const auto  threads  = std::clamp(static_cast<int>(logical) / 2 - 2, 2, 6);
	for (int i = 0; i < threads; i++) {
		m_ahead_threads.emplace_back([this] { BuildAhead(); });
	}
	for (int i = 0; i < 4; i++) {
		m_retry_threads.emplace_back([this] { RetryAhead(); });
	}
	m_ahead_until.store((std::chrono::steady_clock::now() + std::chrono::minutes(2)).time_since_epoch() /
	                        std::chrono::nanoseconds(1),
	                    std::memory_order_relaxed);
	m_ahead_ready.store(true, std::memory_order_release);
	std::printf("NHL27PIPEAHEAD: %d builder threads, %zu pipelines known\n", threads, m_graphics_pipelines.size());
	std::fflush(stdout);
}

void PipelineCache::StopAhead() {
	if (m_ahead_threads.empty()) {
		return;
	}
	{
		const std::lock_guard lock(m_retry_mutex);
		m_retry_stop.store(true);
	}
	m_retry_ready.notify_all();
	for (auto& thread: m_retry_threads) {
		thread.join();
	}
	m_retry_threads.clear();
	m_ahead.Stop();
	for (auto& thread: m_ahead_threads) {
		thread.join();
	}
	m_ahead_threads.clear();
	LogAhead(true);
	m_ahead.Drain([this](Pipeline& pipeline) { DestroyPipeline(pipeline); });
}

// Builder threads.
void PipelineCache::BuildAhead() {
	KYTY_PROFILER_THREAD("Thread_AheadPipelines");
	for (auto work = m_ahead.Next(); work.key != nullptr; work = m_ahead.Next()) {
		const auto& key      = *work.key;
		auto&       input    = *work.job->input;
		auto        pipeline = std::make_unique<Pipeline>();
		bool        ok       = false;
		try {
			const Common::SoftExitScope soft_exit(true);
			const std::shared_lock      guard(m_driver_cache_guard);
			CreatePipelineInternal(m_graphics, *pipeline, key.rendering, key.vertex_input,
			                       std::span<const ShaderVertexInputInfo>(input.vertex.get(), 1), input.pixel.get(),
			                       input.programs, key.static_params, m_driver_cache);
			ok = pipeline->pipeline != nullptr && pipeline->pipeline_layout != nullptr;
		} catch (const Common::SoftExitError& error) {
			std::printf("NHL27PIPEAHEAD: a build failed (%s); its draw makes it\n", error.what());
			std::fflush(stdout);
		}
		if (ok) {
			pipeline->input_check =
			    GraphicsInputCheck(key.vertex_input, key.static_params, *input.vertex, input.pixel.get());
			m_unsaved_pipelines.fetch_add(1, std::memory_order_relaxed);
		} else {
			DestroyPipeline(*pipeline);
			pipeline.reset();
		}
		m_ahead.Finish(work, std::move(pipeline));
	}
}

// Execution thread: a draw needs a pipeline that no draw used before. Null: the draw makes it.
std::unique_ptr<PipelineCache::Pipeline> PipelineCache::TakeAhead(const GraphicsPipelineKey& key) {
	const auto begin    = std::chrono::steady_clock::now();
	auto       pipeline = m_ahead.Take(key);
	const auto end      = std::chrono::steady_clock::now();
	m_ahead_wait_ms += std::chrono::duration<double, std::milli>(end - begin).count();
	m_ahead_until.store((end + std::chrono::minutes(1)).time_since_epoch() / std::chrono::nanoseconds(1),
	                    std::memory_order_relaxed);
	LogAhead(false);
	return pipeline;
}

// NHL27PIPEAHEAD (execution thread): at most every 2 s.
void PipelineCache::LogAhead(bool force) {
	const auto now = std::chrono::steady_clock::now();
	if (!force && now - m_ahead_logged < std::chrono::seconds(2)) {
		return;
	}
	m_ahead_logged   = now;
	const auto stats = m_ahead.Get();
	std::printf("NHL27PIPEAHEAD queued=%llu built=%llu failed=%llu waiting=%zu ready=%llu waited=%llu wait_ms=%.0f "
	            "self_queued=%llu self_unknown=%llu rebuilt=%llu none=%llu retries=%llu timeouts=%llu\n",
	            static_cast<unsigned long long>(stats.queued), static_cast<unsigned long long>(stats.built),
	            static_cast<unsigned long long>(stats.failed), stats.waiting,
	            static_cast<unsigned long long>(stats.taken_done), static_cast<unsigned long long>(stats.taken_waited),
	            m_ahead_wait_ms, static_cast<unsigned long long>(stats.inline_queued),
	            static_cast<unsigned long long>(stats.inline_unknown), static_cast<unsigned long long>(m_ahead_rebuilt),
	            static_cast<unsigned long long>(m_ahead_none.load(std::memory_order_relaxed)),
	            static_cast<unsigned long long>(m_ahead_retries.load(std::memory_order_relaxed)),
	            static_cast<unsigned long long>(m_ahead_timeouts.load(std::memory_order_relaxed)));
	std::fflush(stdout);
}

// Execution thread, count only: a draw needs a pipeline that does not exist yet.
void PipelineCache::NoteAheadMiss(const GraphicsPipelineKey& key) {
	static const auto start = std::chrono::steady_clock::now();
	const auto        now   = std::chrono::steady_clock::now();
	const auto        ms    = [](auto span) { return std::chrono::duration<double, std::milli>(span).count(); };
	const std::lock_guard lock(m_ahead_mutex);
	m_ahead_misses++;
	double      lead   = -1.0;
	const char* differ = "-";
	if (const auto found = m_ahead_seen.find(key); found != m_ahead_seen.end()) {
		m_ahead_matches++;
		found->second.drawn = true;
		lead                = ms(now - found->second.seen);
	} else {
		differ = "not-seen";
		for (const auto& [other, entry]: m_ahead_seen) {
			if (other.vertex_shader_ids != key.vertex_shader_ids || other.ps_shader_id != key.ps_shader_id) {
				continue;
			}
			const auto& a = other.static_params;
			const auto& b = key.static_params;
			differ = !(other.vertex_input == key.vertex_input)                      ? "vertex"
			         : !(other.rendering == key.rendering)                          ? "targets"
			         : a.topology != b.topology                                     ? "topology"
			         : a.primitive_restart_enable != b.primitive_restart_enable     ? "restart"
			         : a.samples != b.samples                                       ? "samples"
			         : std::memcmp(a.color_mask, b.color_mask, sizeof(a.color_mask)) != 0 ? "color-mask"
			         : std::memcmp(a.blend_enable, b.blend_enable, sizeof(a.blend_enable)) != 0 ? "blend-enable"
			                                                                        : "other-state";
		}
	}
	// The keys seen that no pipeline exists for: what workers could be building now.
	size_t pending = 0;
	for (auto& [other, entry]: m_ahead_seen) {
		if (!entry.drawn) {
			if (m_graphics_pipelines.contains(other)) {
				entry.drawn = true;
			} else {
				pending++;
			}
		}
	}
	std::printf("NHL27PIPEAHEAD t_ms=%.1f vs=%llu ps=%llu match=%d lead_ms=%.1f pending=%zu differ=%s rect=%d "
	            "misses=%llu matches=%llu none=%llu\n",
	            ms(now - start), static_cast<unsigned long long>(key.vertex_shader_ids[0]),
	            static_cast<unsigned long long>(key.ps_shader_id), lead >= 0.0 ? 1 : 0, lead, pending, differ,
	            key.static_params.topology == vk::PrimitiveTopology::ePatchList ? 1 : 0,
	            static_cast<unsigned long long>(m_ahead_misses), static_cast<unsigned long long>(m_ahead_matches),
	            static_cast<unsigned long long>(m_ahead_none.load(std::memory_order_relaxed)));
	std::fflush(stdout);
}

// NHL27ASYNCGFX (execution thread): the first 20 events, then at most every 2 s.
void PipelineCache::LogAsyncGraphics(bool force) {
	const auto now   = std::chrono::steady_clock::now();
	const auto total = m_async_graphics_adopted + m_async_graphics_rebuilt + m_async_graphics_inline;
	if (!force && total > 20 && now - m_async_graphics_logged < std::chrono::seconds(2)) {
		return;
	}
	m_async_graphics_logged = now;
	size_t unused           = 0;
	{
		const std::lock_guard lock(m_async_graphics_mutex);
		unused = m_async_graphics_pipelines.size();
	}
	std::printf("NHL27ASYNCGFX: adopted=%llu rebuilt=%llu inline=%llu worker_created=%llu worker_failed=%llu "
	            "drawn_first=%llu unused=%zu\n",
	            static_cast<unsigned long long>(m_async_graphics_adopted),
	            static_cast<unsigned long long>(m_async_graphics_rebuilt),
	            static_cast<unsigned long long>(m_async_graphics_inline),
	            static_cast<unsigned long long>(m_async_graphics_created.load(std::memory_order_relaxed)),
	            static_cast<unsigned long long>(m_async_graphics_failed.load(std::memory_order_relaxed)),
	            static_cast<unsigned long long>(m_async_graphics_late.load(std::memory_order_relaxed)), unused);
	std::fflush(stdout);
}

// NHL27PIPEBUDGET (execution thread, KYTY_PIPELINE_WAIT_BUDGET_MS): a first-use graphics pipeline
// create slower than the budget, which a time limit would have skipped. The line names the target
// formats of the last one; printed at most every 2 s, when the count changed.
void PipelineCache::NotePipelineWait(const GraphicsPipelineKey& key, std::chrono::nanoseconds took) {
	if (took <= m_pipeline_wait_budget) {
		return;
	}
	const double ms = std::chrono::duration<double, std::milli>(took).count();
	m_budget_over++;
	m_budget_max_ms = std::max(m_budget_max_ms, ms);
	const auto now  = std::chrono::steady_clock::now();
	if (m_budget_over_logged != 0 && now - m_budget_logged < std::chrono::seconds(2)) {
		return;
	}
	m_budget_logged      = now;
	m_budget_over_logged = m_budget_over;
	std::printf("NHL27PIPEBUDGET: would_skip=%llu max_ms=%.1f last_ms=%.1f colors=%u color0=%s depth=%s\n",
	            static_cast<unsigned long long>(m_budget_over), m_budget_max_ms, ms,
	            static_cast<unsigned>(key.rendering.color_count),
	            key.rendering.color_count != 0 ? vk::to_string(key.rendering.color_formats[0]).c_str() : "none",
	            vk::to_string(key.rendering.depth_format).c_str());
	std::fflush(stdout);
}

PipelineCache::CompileStateForTests PipelineCache::CompileState() {
	CompileStateForTests state;
	const auto           stats = m_program_cache->queue.Stats();
	state.urgent_first         = m_program_cache->urgent_first;
	state.two_classes          = m_program_cache->queue.TwoClasses();
	state.queued               = stats.live_left + stats.stored_left;
	state.stored_pending       = m_program_cache->stored_pending.load(std::memory_order_acquire);
	state.workers              = m_program_cache->workers.size();
	state.taken                = stats.taken;
	const ProgramLockGuard lock(m_program_lock);
	state.in_flight = m_program_cache->in_flight.size();
	return state;
}

// Compile worker (KYTY_ASYNC_COMPUTE_PIPELINES): null when the create failed; the execution
// thread then creates the pipeline itself and reports the error.
std::unique_ptr<PipelineCache::Pipeline>
PipelineCache::CreateComputePipelineOnWorker(const ShaderComputeInputInfo& input_info, vk::ShaderModule module) {
	auto pipeline = std::make_unique<Pipeline>();
	try {
		const Common::SoftExitScope soft_exit(true);
		const std::shared_lock      guard(m_driver_cache_guard);
		CreatePipelineInternal(m_graphics, *pipeline, input_info, module, m_driver_cache);
	} catch (const Common::SoftExitError& error) {
		std::printf("NHL27ASYNCCS: worker create failed (%s); the dispatch creates it\n", error.what());
		std::fflush(stdout);
		DestroyPipeline(*pipeline);
		m_async_compute_failed.fetch_add(1, std::memory_order_relaxed);
		return nullptr;
	}
	if (pipeline->pipeline == nullptr || pipeline->pipeline_layout == nullptr) {
		DestroyPipeline(*pipeline);
		m_async_compute_failed.fetch_add(1, std::memory_order_relaxed);
		return nullptr;
	}
	m_async_compute_created.fetch_add(1, std::memory_order_relaxed);
	return pipeline;
}

// Compile worker, under the program lock.
void PipelineCache::PublishComputePipeline(uint64_t program_id, std::unique_ptr<Pipeline> pipeline) {
	const std::lock_guard lock(m_async_compute_mutex);
	auto [iter, inserted] = m_async_compute_pipelines.try_emplace(program_id, std::move(pipeline));
	if (!inserted) {
		// Program ids are unique, so this does not happen; never leak the pipeline if it did.
		DestroyPipeline(*pipeline);
	}
}

// NHL27ASYNCCS: whether the first dispatches of new compute programs found their pipeline made
// by a worker (adopted) or created it on the execution thread (inline: programs the resolve
// thread did not see first or could not materialize, failed worker creates). Printed for the first 20
// and then at most every 2 s.
void PipelineCache::LogAsyncCompute(bool adopted) {
	(adopted ? m_async_compute_adopted : m_inline_compute_created)++;
	const auto now   = std::chrono::steady_clock::now();
	const auto total = m_async_compute_adopted + m_inline_compute_created;
	if (total > 20 && now - m_async_compute_logged < std::chrono::seconds(2)) {
		return;
	}
	m_async_compute_logged = now;
	size_t pending         = 0;
	{
		const std::lock_guard lock(m_async_compute_mutex);
		pending = m_async_compute_pipelines.size();
	}
	std::printf("NHL27ASYNCCS: adopted=%llu inline=%llu worker_created=%llu worker_failed=%llu unused=%zu\n",
	            static_cast<unsigned long long>(m_async_compute_adopted),
	            static_cast<unsigned long long>(m_inline_compute_created),
	            static_cast<unsigned long long>(m_async_compute_created.load(std::memory_order_relaxed)),
	            static_cast<unsigned long long>(m_async_compute_failed.load(std::memory_order_relaxed)), pending);
	std::fflush(stdout);
}
} // namespace Libs::Graphics
