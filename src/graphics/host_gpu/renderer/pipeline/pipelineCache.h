#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINECACHE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINECACHE_H_

#include "common/abi.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/threads.h"
#include "graphics/host_gpu/renderer/pipeline/aheadBuilds.h"
#include "graphics/host_gpu/renderer/renderTarget.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shader.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>

#include <cstddef>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Libs::Graphics {

// Guest memory that a resolution ahead of execution read. The execution thread repeats the reads
// before it uses the resolution: guest memory may have changed in between (operations that
// execute before the draw write it), and ahead of execution GPU-owned bytes cannot be read.
class GuestReadLog {
public:
	void Clear() {
		m_entries.clear();
		m_run_head = NoRun;
		m_bytes.clear();
		m_failed      = false;
		m_fail_reason = 0;
		m_base       = t_resolve_base;
		m_base_valid = t_resolve_base_valid;
		m_unsafe_pages.fill(~uint64_t {0});
	}
	// Resolve thread, before each resolution: the last operation the execution thread finished.
	// Reads of pages no operation after it writes (PageWriteSeq) need no check.
	static void SetResolveBase(uint64_t executed) {
		t_resolve_base       = executed;
		t_resolve_base_valid = true;
	}
	// Reads the backing store without faulting. Strict reads are checked the way specialization
	// memory is read (GPU-owned bytes fail), the others as plain loads.
	bool               Read(uint64_t address, void* data, uint64_t size, bool strict);
	void               Fail() {
		if (!m_failed) m_fail_reason = 3;
		m_failed = true;
	}
	[[nodiscard]] bool Failed() const { return m_failed; }
	// Execution thread: whether every read still gives the recorded bytes.
	// without_faults: bytes the GPU may have written since fail the check instead of being read back
	// (a plain load of their page would fault and wait for all queued GPU work).
	[[nodiscard]] bool StillValid(bool without_faults = false) const;
	// Execution thread, before the operation that checks it: pulls its arrays into the cache.
	void Prefetch() const;
	// NHL27AHEAD (KYTY_PERF_STATS): how ahead resolutions end. Resolve thread: a finished
	// resolution (ok or why it failed). Execution thread: a draw without a resolution.
	static void NoteResolved(const GuestReadLog& log);
	static void NoteNoResolution();

private:
	static constexpr uint64_t StrictCheckBytes = 64;
	struct Entry {
		uint64_t address = 0;
		uint32_t size    = 0;
		uint32_t offset  = 0;
		bool     strict  = false;
		// The bytes may have been GPU-dirty when read (read-protected page, pending download):
		// always checked.
		bool unsafe = false;
		// The first entry of a clean run (consecutive single-page entries on one page, neither
		// strict nor possibly GPU-owned): the run's length; 0 for the other entries.
		uint32_t run_count = 0;
	};
	std::vector<Entry>   m_entries;
	// The clean run the last entry extends (StillValid checks a clean run with one lookup).
	static constexpr uint32_t NoRun = UINT32_MAX;
	uint32_t                  m_run_head = NoRun;
	[[nodiscard]] static bool RunClean(const Entry& entry) {
		return !entry.strict && !entry.unsafe && (entry.address >> 12u) == ((entry.address + entry.size - 1) >> 12u);
	}
	std::vector<uint8_t> m_bytes;
	bool                 m_failed      = false;
	uint8_t              m_fail_reason = 0; // 1 plain read, 2 strict read, 3 other (program/permutation)
	uint64_t             m_base       = 0;
	bool                 m_base_valid = false;
	// The last pages Read() looked up and whether their bytes may be GPU-owned.
	std::array<uint64_t, 8> m_unsafe_pages {~uint64_t {0}, ~uint64_t {0}, ~uint64_t {0}, ~uint64_t {0},
	                                        ~uint64_t {0}, ~uint64_t {0}, ~uint64_t {0}, ~uint64_t {0}};
	std::array<bool, 8>     m_unsafe_values {};
	size_t                  m_unsafe_next = 0;
	inline static thread_local uint64_t t_resolve_base       = 0;
	inline static thread_local bool     t_resolve_base_valid = false;
};

// Storage of the shader programs a draw resolved ahead of its execution: the resource snapshots
// and specializations its stages point to, and the guest memory they read.
struct ProgramResolution {
	static constexpr uint32_t MaxStages = 4;

	std::array<ShaderRecompiler::IR::ResourceSnapshot, MaxStages>       resources;
	std::array<ShaderRecompiler::IR::ResourceSpecialization, MaxStages> specializations;
	GuestReadLog                                                        reads;
	uint32_t                                                            stages = 0;
	// Set by the resolve thread for an indirect dispatch (its group counts are not known ahead);
	// Reset() leaves it alone.
	bool                                                                indirect_dispatch = false;

	void Reset() {
		reads.Clear();
		stages = 0;
	}
	// Execution thread, before the operation that uses it: step 0 pulls this structure (the
	// snapshot and log headers) into the cache, step 1 the arrays they point to.
	void Prefetch(int step) const;
};

struct GraphicContext;
struct RenderColorInfo;
struct RenderDepthInfo;
class CommandBuffer;

namespace HW {
class Context;
class Shader;
class UserConfig;
struct ComputeShaderInfo;
} // namespace HW

namespace ShaderRecompiler::IR {
class ImageHeapSource;
} // namespace ShaderRecompiler::IR

#pragma pack(push, 1)

struct PipelineStaticParameters {
	bool                       negative_one_to_one      = false;
	bool                       depth_clip_enable        = true;
	vk::PrimitiveTopology      topology                 = vk::PrimitiveTopology::ePointList;
	bool                       primitive_restart_enable = false;
	uint32_t                   samples                  = 1;
	bool                       sample_shading_enable    = false;
	bool                       alpha_to_coverage_enable = false;
	uint32_t                   color_mask[RENDER_COLOR_ATTACHMENTS_MAX]           = {};
	bool                       cull_front                                         = false;
	bool                       cull_back                                          = false;
	bool                       face                                               = false;
	bool                       provoking_vtx_last                                 = false;
	vk::PolygonMode            polygon_mode                                       = vk::PolygonMode::eFill;
	uint8_t                    color_srcblend[RENDER_COLOR_ATTACHMENTS_MAX]       = {};
	uint8_t                    color_comb_fcn[RENDER_COLOR_ATTACHMENTS_MAX]       = {};
	uint8_t                    color_destblend[RENDER_COLOR_ATTACHMENTS_MAX]      = {};
	uint8_t                    alpha_srcblend[RENDER_COLOR_ATTACHMENTS_MAX]       = {};
	uint8_t                    alpha_comb_fcn[RENDER_COLOR_ATTACHMENTS_MAX]       = {};
	uint8_t                    alpha_destblend[RENDER_COLOR_ATTACHMENTS_MAX]      = {};
	bool                       separate_alpha_blend[RENDER_COLOR_ATTACHMENTS_MAX] = {};
	bool                       blend_enable[RENDER_COLOR_ATTACHMENTS_MAX]         = {};

	bool operator==(const PipelineStaticParameters& other) const noexcept;
};

#pragma pack(pop)

static_assert(std::is_trivially_copyable_v<PipelineStaticParameters>);
static_assert(std::is_standard_layout_v<PipelineStaticParameters>);
static_assert(alignof(PipelineStaticParameters) == 1);
static_assert(sizeof(PipelineStaticParameters) == 117);

struct PipelineRenderingState {
	std::array<vk::Format, RENDER_COLOR_ATTACHMENTS_MAX> color_formats {};
	vk::Format                                           depth_format   = vk::Format::eUndefined;
	vk::Format                                           stencil_format = vk::Format::eUndefined;
	uint32_t                                             color_count    = 0;

	bool operator==(const PipelineRenderingState&) const = default;
};

struct PipelineVertexInputState {
	struct Binding {
		uint32_t stride                           = 0;
		bool     instance                         = false;
		bool     operator==(const Binding&) const = default;
	};
	struct Attribute {
		uint32_t offset                             = 0;
		uint8_t  binding                            = 0;
		bool     operator==(const Attribute&) const = default;
	};

	std::array<Binding, ShaderVertexInputInfo::RES_MAX>   bindings {};
	std::array<Attribute, ShaderVertexInputInfo::RES_MAX> attributes {};
	uint8_t                                               binding_count   = 0;
	uint8_t                                               attribute_count = 0;

	// The entries past the counts are never set (and the key hash leaves them out).
	bool operator==(const PipelineVertexInputState& other) const {
		return binding_count == other.binding_count && attribute_count == other.attribute_count &&
		       std::equal(bindings.begin(), bindings.begin() + binding_count, other.bindings.begin()) &&
		       std::equal(attributes.begin(), attributes.begin() + attribute_count,
		                  other.attributes.begin());
	}
};

struct ShaderProgram {
	uint64_t         id     = 0;
	vk::ShaderModule module = nullptr;
	uint32_t         spirv_bytes = 0; // the size of the module's code
	// The module's code, owned with the module: only for pixel shaders of cards that may refuse one (KeepPixelSpirv).
	const std::vector<uint32_t>* spirv = nullptr;

	explicit operator bool() const { return id != 0 && module != nullptr; }
};

// Whether the code of pixel shaders is kept, to try other instructions when the driver refuses one.
[[nodiscard]] bool KeepPixelSpirv(const GraphicContext& graphics);

// The owning renderer serializes access, including saves while the GPU is running.
namespace PipelineRecord { class RecordFile; struct Records; }
struct StoredPipeline;
class PipelineStore;

class PipelineCache {
public:
	PipelineCache(GraphicContext& graphics, ShaderRecompiler::IR::ImageHeapSource* image_heap);
	~PipelineCache();
	KYTY_CLASS_NO_COPY(PipelineCache);
	void Save();
	// False while the shader start-up still runs: Save() would wait for it (up to minutes).
	[[nodiscard]] bool StartupEnded() const { return m_startup_ran.load(std::memory_order_acquire); }

	struct Pipeline {
		vk::PipelineLayout      pipeline_layout       = nullptr;
		vk::Pipeline            pipeline              = nullptr;
		vk::DescriptorSetLayout descriptor_set_layout = nullptr;
		bool                    uses_push_descriptors = false;
		bool                    uses_image_heap       = false;
		// Built at start-up from the pipeline store and not used by a draw or dispatch yet.
		bool                    prebuilt              = false;
		// For such a graphics pipeline: GraphicsInputCheck of the inputs it was built from.
		uint64_t                input_check           = 0;
	};

	struct GraphicsPrograms {
		std::array<ShaderProgram, 3> vertex;
		ShaderProgram pixel;

		[[nodiscard]] uint32_t VertexStageCount() const { return vertex[1] ? 3u : 1u; }
	};

	GraphicsPrograms
	GetGraphicsPrograms(const HW::VertexShaderInfo& vertex_regs,
	                    const HW::PixelShaderInfo& pixel_regs, const HW::ShaderRegisters& sh,
	                    const HW::Context& context, const HW::UserConfig& user_config,
	                    std::span<const Prospero::ColorComponentMapping, 8> target_export_mapping,
	                    bool pixel_active, std::array<ShaderVertexInputInfo, 3>& vertex_info,
	                    ShaderPixelInputInfo& pixel_info, const NativeDrawShaderInfo& native_draw = {}, ProgramResolution* ahead = nullptr);
	// GetGraphicsPrograms, without programs (the draw is skipped) when a shader register is damaged.
	GraphicsPrograms
	GetCheckedGraphicsPrograms(const HW::VertexShaderInfo& vertex_regs,
	                    const HW::PixelShaderInfo& pixel_regs, const HW::ShaderRegisters& sh,
	                    const HW::Context& context, const HW::UserConfig& user_config,
	                    std::span<const Prospero::ColorComponentMapping, 8> target_export_mapping,
	                    bool pixel_active, std::array<ShaderVertexInputInfo, 3>& vertex_info,
	                    ShaderPixelInputInfo& pixel_info, const NativeDrawShaderInfo& native_draw = {}, ProgramResolution* ahead = nullptr);
	ShaderProgram GetComputeProgram(const HW::ComputeShaderInfo& regs,
	                                const HW::ShaderRegisters&   sh,
	                                ShaderComputeInputInfo&      input_info,
	                                ProgramResolution*          ahead = nullptr);
	// Resolve thread: the program of a dispatch ahead of its execution, reading guest memory
	// through `ahead`'s log; empty when it is not compiled yet or cannot be resolved ahead.
	ShaderProgram GetComputeProgramAhead(const HW::ComputeShaderInfo& regs, const HW::ShaderRegisters& sh,
	                                     ShaderComputeInputInfo& input_info, ProgramResolution& ahead);

	Pipeline& GetGraphicsPipeline(std::span<const RenderColorInfo>       colors,
	                              const RenderDepthInfo&                 depth,
	                              std::span<const ShaderVertexInputInfo> vertex_info,
	                              CommandBuffer& command, const ShaderPixelInputInfo* ps_input_info,
	                              vk::PrimitiveTopology topology, bool primitive_restart_enable,
	                              const GraphicsPrograms& programs);
	Pipeline& GetComputePipeline(const ShaderComputeInputInfo& input_info,
	                             const ShaderProgram&          compute_program);

	// KYTY_PIPELINE_AHEAD (default 2 since v0.80; 0 = off): a draw's pipeline key is known when its programs are
	// resolved, up to 192 draws before it executes. 1 = count only (NHL27PIPEAHEAD): for each
	// pipeline a draw has to create, whether the key was predicted, and how long before. 2 = builder
	// threads make the pipelines ahead of their draws, which take them or wait for the one being built
	// (AheadBuilds): a scene with many new pipelines stops for the slowest one, not for their sum.
	static int AheadMode() noexcept { return s_ahead_mode; }
	// Resolve threads, mode 2. A draw with a new shader cannot be resolved until a worker has compiled
	// it, so its pipeline was never predicted, and a new scene consists of such draws. BeginAheadDraw
	// forgets the last draw; AwaitAheadPrograms waits for the program the draw queued: true = resolve
	// the draw again. That is done on threads of its own (QueueAheadRetry), so the draws behind this
	// one queue their programs meanwhile.
	static void BeginAheadDraw() noexcept;
	static bool AheadDrawQueued() noexcept;
	bool        AwaitAheadPrograms();
	void        QueueAheadRetry(std::function<void()> retry);
	void NoteGraphicsAhead(const HW::Context& context, const HW::UserConfig& user_config,
	                       const ShaderVertexInputInfo& vertex_info, const ShaderPixelInputInfo* pixel_info,
	                       const GraphicsPrograms& programs, vk::PrimitiveTopology topology,
	                       uint32_t color_output_mask);

private:
	friend struct PipelineCacheTestAccess;
	struct ProgramCache;

	struct GraphicsPipelineKey {
		PipelineRenderingState   rendering;
		std::array<uint64_t, 3>  vertex_shader_ids {};
		uint64_t                 ps_shader_id = 0;
		PipelineVertexInputState vertex_input;
		PipelineStaticParameters static_params;

		bool operator==(const GraphicsPipelineKey& other) const {
			return rendering == other.rendering && vertex_shader_ids == other.vertex_shader_ids &&
			       ps_shader_id == other.ps_shader_id && vertex_input == other.vertex_input &&
			       static_params == other.static_params;
		}
	};

	struct PipelineKeyHash {
		static void Mix(std::size_t& hash, std::size_t value) {
			hash ^= value + static_cast<std::size_t>(0x9e3779b97f4a7c15ull) + (hash << 6u) +
			        (hash >> 2u);
		}
	};

	struct GraphicsPipelineKeyHash {
		std::size_t operator()(const GraphicsPipelineKey& key) const;
	};

	GraphicContext&               m_graphics;
	std::unique_ptr<ProgramCache> m_program_cache;
	// Draws resolve their programs on the resolve thread and, when a resolution is not usable,
	// on the execution thread, which also resolves dispatches.
	std::atomic_flag              m_program_lock;
	vk::PipelineCache             m_driver_cache = nullptr;
	std::filesystem::path         m_driver_cache_path;
	bool                          m_driver_cache_cold = true; // no data of this driver was loaded (first start, driver update)
	// Pipelines created since the driver cache was last written; a background thread writes
	// the cache periodically so a crash does not lose the pipelines compiled until then.
	std::atomic_uint64_t          m_unsaved_pipelines {0};
	Common::Mutex                 m_write_mutex;
	std::jthread                  m_save_thread;
	std::chrono::steady_clock::time_point m_next_driver_cache_save;
	bool                          m_driver_cache_dirty = false;

	std::unordered_map<GraphicsPipelineKey, std::unique_ptr<Pipeline>, GraphicsPipelineKeyHash>
	                                                        m_graphics_pipelines;
	std::unordered_map<uint64_t, std::unique_ptr<Pipeline>> m_compute_pipelines;
	// KYTY_ASYNC_COMPUTE_PIPELINES=1: compute pipelines a compile worker created right after it
	// compiled their program, by program id, until the first dispatch of the program takes one.
	// Workers create them with m_driver_cache_guard shared; Save() destroys the driver cache
	// with it exclusive.
	std::mutex                                              m_async_compute_mutex;
	std::unordered_map<uint64_t, std::unique_ptr<Pipeline>> m_async_compute_pipelines;
	std::shared_mutex                                       m_driver_cache_guard;
	std::atomic_uint64_t                                    m_async_compute_created {0};
	std::atomic_uint64_t                                    m_async_compute_failed {0};
	uint64_t                                                m_async_compute_adopted = 0; // execution thread
	uint64_t                                                m_inline_compute_created = 0; // execution thread
	std::chrono::steady_clock::time_point                   m_async_compute_logged {};
	std::unique_ptr<Pipeline> CreateComputePipelineOnWorker(const ShaderComputeInputInfo& input_info,
	                                                        vk::ShaderModule              module);
	void PublishComputePipeline(uint64_t program_id, std::unique_ptr<Pipeline> pipeline);
	void LogAsyncCompute(bool adopted);

	// KYTY_ASYNC_GRAPHICS_PIPELINES=1 (default off; v0.30.0): the graphics pipelines of the store
	// that the start-up prebuild left (past its time limit, or their programs not compiled yet)
	// are built by one background thread once the store's programs are compiled, instead of by
	// the execution thread at their first draw. The thread only publishes into
	// m_async_graphics_pipelines; the execution thread adopts a pipeline when a draw asks for its
	// key and brings the inputs it was built from, and makes it itself otherwise. Keys the
	// execution thread created are listed so the thread does not build them again.
	bool                                                    m_async_graphics = false; // draws ask AdoptAsyncGraphics
	bool                                                    m_late_graphics  = false; // KYTY_ASYNC_GRAPHICS_PIPELINES
	static inline int                                       s_ahead_mode     = 0;
	struct AheadEntry {
		std::chrono::steady_clock::time_point seen;
		bool                                  drawn = false;
	};
	std::mutex                                                               m_ahead_mutex; // count only
	std::unordered_map<GraphicsPipelineKey, AheadEntry, GraphicsPipelineKeyHash> m_ahead_seen;
	uint64_t                                                m_ahead_misses  = 0; // execution thread
	uint64_t                                                m_ahead_matches = 0; // execution thread
	std::atomic_uint64_t                                    m_ahead_none {0};    // draws without a prediction
	std::atomic_uint64_t                                    m_ahead_retries {0}; // waits for a new program
	std::atomic_uint64_t                                    m_ahead_timeouts {0};
	std::mutex                                              m_retry_mutex;
	std::condition_variable                                 m_retry_ready;
	std::deque<std::function<void()>>                       m_retries;
	std::vector<std::thread>                                m_retry_threads;
	std::atomic_bool                                        m_retry_stop {false};
	void                                                    RetryAhead();
	[[nodiscard]] bool PredictGraphicsKey(const HW::Context& ctx, const HW::UserConfig& user_config,
	                                      const ShaderVertexInputInfo& vertex_info,
	                                      const ShaderPixelInputInfo* pixel_info, const GraphicsPrograms& programs,
	                                      vk::PrimitiveTopology topology, uint32_t color_output_mask,
	                                      GraphicsPipelineKey& key) const;
	void               NoteAheadMiss(const GraphicsPipelineKey& key);
	struct AheadInput {
		GraphicsPrograms                      programs;
		std::unique_ptr<ShaderVertexInputInfo> vertex;
		std::unique_ptr<ShaderPixelInputInfo>  pixel;
	};
	AheadBuilds<GraphicsPipelineKey, GraphicsPipelineKeyHash, AheadInput, Pipeline> m_ahead;
	std::vector<std::thread>                m_ahead_threads;
	std::atomic_bool                        m_ahead_ready {false};  // the start-up's pipelines are known
	std::atomic_int64_t                     m_ahead_until {0};      // steady clock ns: keys are predicted until then
	uint64_t                                m_ahead_rebuilt = 0;    // execution thread
	double                                  m_ahead_wait_ms = 0.0;  // execution thread
	std::chrono::steady_clock::time_point   m_ahead_logged {};
	void                      StartAhead();
	void                      StopAhead();
	void                      BuildAhead();
	std::unique_ptr<Pipeline> TakeAhead(const GraphicsPipelineKey& key);
	void                      LogAhead(bool force);
	std::vector<StoredPipeline>                             m_late_records;
	std::mutex                                              m_async_graphics_mutex;
	std::unordered_map<GraphicsPipelineKey, std::unique_ptr<Pipeline>, GraphicsPipelineKeyHash>
	                                                        m_async_graphics_pipelines;
	std::unordered_set<GraphicsPipelineKey, GraphicsPipelineKeyHash> m_inline_graphics_keys;
	std::atomic_uint64_t                                    m_async_graphics_created {0};
	std::atomic_uint64_t                                    m_async_graphics_failed {0};
	std::atomic_uint64_t                                    m_async_graphics_late {0}; // built, but drawn first
	uint64_t                                                m_async_graphics_adopted = 0; // execution thread
	uint64_t                                                m_async_graphics_rebuilt = 0; // execution thread
	uint64_t                                                m_async_graphics_inline  = 0; // execution thread
	std::chrono::steady_clock::time_point                   m_async_graphics_logged {};
	std::jthread                                            m_async_graphics_thread;
	void      BuildLateGraphics(const std::stop_token& stop);
	Pipeline* AdoptAsyncGraphics(GraphicsPipelineKey& key, std::span<const ShaderVertexInputInfo> vertex_info,
	                             const ShaderPixelInputInfo* ps_input_info, const GraphicsPrograms& programs);
	void      LogAsyncGraphics(bool force);
	// NHL27PIPEFIRST new_programs=: the programs that are in a graphics pipeline a draw has used
	// (execution thread). A first-use pipeline whose programs were all known could have been
	// built ahead of its draw.
	std::unordered_set<uint64_t> m_graphics_pipeline_programs;
	// KYTY_PIPELINE_WAIT_BUDGET_MS=n (default 0 = off; v0.30.0): counts the first-use graphics
	// pipeline creates that took longer than n ms, which a time limit would have skipped. Nothing
	// is skipped (NHL27PIPEBUDGET).
	std::chrono::nanoseconds              m_pipeline_wait_budget {0};
	uint64_t                              m_budget_over       = 0;
	uint64_t                              m_budget_over_logged = 0;
	double                                m_budget_max_ms     = 0.0;
	std::chrono::steady_clock::time_point m_budget_logged {};
	void NotePipelineWait(const GraphicsPipelineKey& key, std::chrono::nanoseconds took);
	// What the creation of a graphics pipeline reads from the draw besides its key and programs.
	static uint64_t GraphicsInputCheck(const PipelineVertexInputState& vertex_input,
	                                   const PipelineStaticParameters& static_params,
	                                   const ShaderVertexInputInfo& vertex, const ShaderPixelInputInfo* pixel);
	// PipelineCacheTestAccess only: the state of the compile queue.
	struct CompileStateForTests {
		bool     urgent_first   = false;
		bool     two_classes    = false;
		size_t   queued         = 0;
		size_t   in_flight      = 0;
		size_t   stored_pending = 0;
		size_t   workers        = 0;
		uint64_t taken          = 0;
	};
	[[nodiscard]] CompileStateForTests CompileState();

	// KYTY_PIPELINE_MEMO / NHL27PIPELINE: key and result of the previous GetGraphicsPipeline call. Pipelines are
	// never erased before destruction, so the pointer stays valid.
	GraphicsPipelineKey m_last_key {};
	Pipeline*           m_last_pipeline = nullptr;
	uint64_t            m_last_compute_id = 0;
	// The pipeline the last lookup found; pipelines are never removed while the cache lives.
	GraphicsPipelineKey m_last_graphics_key {};
	Pipeline*           m_last_graphics_pipeline = nullptr;

	void InitializeDriverCache();
	std::unique_ptr<PipelineRecord::RecordFile> m_record;
	// The shader record read at start-up; WarmUp replays it and frees it.
	std::unique_ptr<PipelineRecord::Records>    m_warm_records;
	void InitializeShaderRecord();
	void WarmUp(PipelineRecord::Records& records);
	void RecordGraphicsPipeline(const GraphicsPipelineKey& key,
	                            std::span<const ShaderVertexInputInfo> vertex_info,
	                            const ShaderPixelInputInfo* ps_input_info);
	// The pipeline store (pipelineStore.h): the pipelines created at first use are appended to it,
	// and the next start-up builds them once the stored programs are compiled.
	std::unique_ptr<PipelineStore> m_pipeline_store;
	// NHL27PIPESTORE: pipelines built at start-up, how many of those were then used as built, how
	// many were built again because the first draw brought other inputs, how many pipelines were
	// still created at first use, and how many of these were added to the store.
	std::atomic_uint64_t m_prebuilt {0};
	std::atomic_uint64_t m_prebuilt_used {0};
	std::atomic_uint64_t m_prebuilt_rebuilt {0};
	std::atomic_uint64_t m_first_use {0};
	std::atomic_uint64_t m_stored {0};
	uint64_t             m_logged_used      = 0;
	uint64_t             m_logged_first_use = 0;
	std::vector<StoredPipeline> OpenPipelineStore(const std::filesystem::path& path);
	void PrebuildPipelines(std::vector<StoredPipeline>& records);

	// KYTY_SHADER_STARTUP_ASYNC (default 1): the shader start-up (WarmUp, PrebuildPipelines, the
	// start of the late graphics thread) runs on m_startup_thread while the emulator goes on to
	// load the game. Nothing else uses the cache before it ends: every public entry passes
	// AwaitStartup, and the first one joins the thread. 0: the constructor runs the start-up.
	std::thread      m_startup_thread;
	std::mutex       m_startup_mutex;
	std::atomic_bool m_startup_passed {false}; // the first request came and the start-up has ended
	std::atomic_bool m_startup_ran {false};    // RunStartup has returned
	void             RunStartup(std::vector<StoredPipeline>& stored_pipelines);
	void             JoinStartup(const char* first_request);
	void             AwaitStartup(const char* what) {
		if (!m_startup_passed.load(std::memory_order_acquire)) [[unlikely]] {
			JoinStartup(what);
		}
	}
	void StoreGraphicsPipeline(const GraphicsPipelineKey& key,
	                           std::span<const ShaderVertexInputInfo> vertex_info,
	                           const ShaderPixelInputInfo* ps_input_info);
	void StoreComputePipeline(const ShaderComputeInputInfo& input_info, const ShaderProgram& program);
	void LogPipelineStoreUse();
	void DestroyPipeline(Pipeline& pipeline);
	void UsePrebuiltGraphics(Pipeline& pipeline, const GraphicsPipelineKey& key,
	                         std::span<const ShaderVertexInputInfo> vertex_info,
	                         const ShaderPixelInputInfo* ps_input_info, const GraphicsPrograms& programs);
	void NotePipelineUse(Pipeline& pipeline) {
		if (pipeline.prebuilt) [[unlikely]] {
			pipeline.prebuilt = false;
			m_prebuilt_used.fetch_add(1, std::memory_order_relaxed);
		}
	}
	// Writes the driver cache data to m_driver_cache_path; the cache must stay alive meanwhile.
	// at_end: the game is closing.
	void WriteDriverCache(bool at_end = false);
	void CheckpointDriverCache();
	// new_programs < 0: not printed.
	void LogFirstUse(const char* kind, std::chrono::steady_clock::time_point begin, uint64_t first_id,
	                 uint64_t second_id, int new_programs = -1);

};

void LogPipelineTrace(const char* phase, uint64_t vertex_program_id, uint64_t pixel_program_id);
void CreatePipelineInternal(GraphicContext& graphics, PipelineCache::Pipeline& pipeline,
                            const PipelineRenderingState&          rendering,
                            const PipelineVertexInputState&        vertex_input,
                            std::span<const ShaderVertexInputInfo> vertex_info,
                            const ShaderPixelInputInfo*            ps_input_info,
                            const PipelineCache::GraphicsPrograms& programs,
                            const PipelineStaticParameters&        static_params,
                            vk::PipelineCache                      driver_cache);
void CreatePipelineInternal(GraphicContext& graphics, PipelineCache::Pipeline& pipeline,
                            const ShaderComputeInputInfo& input_info,
                            vk::ShaderModule compute_module, vk::PipelineCache driver_cache);

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINECACHE_H_
