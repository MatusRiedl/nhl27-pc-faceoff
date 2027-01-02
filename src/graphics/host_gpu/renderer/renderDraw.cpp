#include "graphics/host_gpu/renderer/renderDraw.h"
#include "graphics/host_gpu/renderer/bindEpoch.h"

#include "common/assert.h"
#include "common/common.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/experiments.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/spscQueue.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "graphics/guest_gpu/gpu_defs.h"
#include "graphics/guest_gpu/pm4.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/guest_gpu/tile.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/colorRenderTarget.h"
#include "graphics/host_gpu/renderer/debug.h"
#include "graphics/host_gpu/renderer/depthRenderTarget.h"
#include "graphics/host_gpu/renderer/depthAliasLog.h"
#include "graphics/host_gpu/renderer/frameBreakdown.h"
#include "graphics/host_gpu/renderer/frameDump.h"
#include "graphics/host_gpu/renderer/hairGlassList.h"
#include "graphics/presentation/fsr/frameGen.h"
#include <xmmintrin.h>
#include <chrono>
#include <fmt/format.h>
#include "graphics/host_gpu/renderer/image/textureCommon.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/nativeIndirect.h"
#include "graphics/host_gpu/renderer/nhl27Wide.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/BufferFormat.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shader.h"
#include "kernel/eventQueue.h"
#include "kernel/memory.h"
#include "kernel/pthread.h"
#include "libs/errno.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Libs::Graphics {

std::pair<int32_t, uint32_t> ResolveDrawOffsets(uint32_t index_offset,
	                                           const ShaderVertexInputInfo& vs_input_info) {
	auto     vertex_offset   = static_cast<int32_t>(index_offset);
	uint32_t instance_offset = 0;
	if (!vs_input_info.fetch_embedded) {
		return {vertex_offset, instance_offset};
	}

	EXIT_IF(!vs_input_info.stage);
	const auto& program   = *vs_input_info.stage.program;
	const auto& resources = *vs_input_info.stage.resources;
	if (index_offset == 0 &&
	    program.info.vertex_offset_sgpr >= static_cast<int32_t>(program.user_data_base)) {
		const auto index =
		    static_cast<uint32_t>(program.info.vertex_offset_sgpr) - program.user_data_base;
		if (index < resources.user_data.size()) {
			vertex_offset = static_cast<int32_t>(resources.user_data[index]);
		}
	}
	if (program.info.instance_offset_sgpr >= static_cast<int32_t>(program.user_data_base)) {
		const auto index =
		    static_cast<uint32_t>(program.info.instance_offset_sgpr) - program.user_data_base;
		if (index < resources.user_data.size()) {
			instance_offset = resources.user_data[index];
		}
	}

	return {vertex_offset, instance_offset};
}

static std::atomic<uint32_t> g_draw_state_log_count   = 0;
static std::atomic<uint32_t> g_draw_input_log_count   = 0;
static std::atomic<uint32_t> g_mrt_state_log_count    = 0;

static std::atomic<uint32_t> g_framebuffer_skip_log_count = 0;

static float ConvertPolygonOffsetConstantFactor(float guest_factor, const HW::PolyOffset& offset,
                                                vk::Format host_depth_format) {
	if (offset.db_is_float_fmt) {
		return guest_factor;
	}

	int host_depth_bits = 0;
	switch (host_depth_format) {
		case vk::Format::eD16Unorm:
		case vk::Format::eD16UnormS8Uint: host_depth_bits = 16; break;
		case vk::Format::eD24UnormS8Uint: host_depth_bits = 24; break;
		default:
			// A fixed-point guest bias cannot be represented exactly by a floating-point host
			// attachment without VK_EXT_depth_bias_control.
			return guest_factor;
	}
	return std::ldexp(guest_factor, host_depth_bits + offset.neg_num_db_bits);
}

static const char* RenderColorTypeName(const RenderColorInfo& color) {
	return color.image_id ? "RenderTexture" : "NoColorOutput";
}

static void LogFramebufferSkip(const char* draw_name, const RenderColorInfo& color,
                               const RenderDepthInfo& depth, const CommandBuffer& buffer,
                               uint32_t index_count, uint32_t flags) {
	const auto& ctx  = buffer.GetRegisters();
	const auto& ucfg = buffer.GetUserConfig();
	if (!graphics_debug_dump_enabled()) {
		return;
	}

	auto log_id = g_framebuffer_skip_log_count.fetch_add(1, std::memory_order_relaxed);
	if (log_id >= 128) {
		return;
	}

	LOGF(
	    "DrawFramebufferSkip[%u]: %s color=%s color_addr=0x%010" PRIx64 " color_size=0x%016" PRIx64
	    " color_image=%s depth_format=%s depth_image=%s depth_vaddr_num=%d target_mask=0x%08" PRIx32
	    " prim=%u index_count=%u flags=0x%08" PRIx32 "\n",
	    log_id, draw_name, RenderColorTypeName(color), color.desc.info.data.address,
	    color.desc.info.data.size, color.image_id ? "yes" : "no",
	    vk::to_string(depth.desc.view_info.format).c_str(), depth.image_id ? "yes" : "no",
	    static_cast<int>(!depth.desc.info.data.Empty()) +
	        static_cast<int>(depth.desc.info.HasStencil()),
	    ctx.GetRenderTargetMask(), static_cast<uint32_t>(ucfg.GetPrimType()), index_count, flags);
}

static void LogMrtState(const char* draw_name, const CommandBuffer& buffer,
                        const ShaderPixelInputInfo& ps_input_info) {
	const auto& ctx            = buffer.GetRegisters();
	const auto& sh_regs        = ctx.GetShaderRegisters();
	const auto  rt_mask        = ctx.GetRenderTargetMask();
	const auto  cb_shader_mask = sh_regs.m_cbShaderMask;
	const auto& bc0            = ctx.GetBlendControl(0);

	auto log_id = g_mrt_state_log_count.fetch_add(1);
	if (log_id >= 32) {
		return;
	}

	LOGF("MrtState[%u]: %s rt_mask=0x%08" PRIx32 " cb_shader_mask=0x%08" PRIx32
	     " blend0=%s src=%u dst=%u alpha_src=%u alpha_dst=%u sep_alpha=%s\n",
	     log_id, draw_name, rt_mask, cb_shader_mask, bc0.enable ? "true" : "false",
	     bc0.color_srcblend, bc0.color_destblend, bc0.alpha_srcblend, bc0.alpha_destblend,
	     bc0.separate_alpha_blend ? "true" : "false");

	for (uint32_t i = 0; i < 8; i++) {
		const auto& rt  = ctx.GetRenderTarget(i);
		const auto& bc  = ctx.GetBlendControl(i);
		const auto  ctm = (rt_mask >> (i * 4u)) & 0x0fu;
		const auto  csm = (cb_shader_mask >> (i * 4u)) & 0x0fu;

		if (rt.base.addr == 0 && ps_input_info.target_output_mode[i] == 0 && ctm == 0 && csm == 0 &&
		    !bc.enable) {
			continue;
		}

		LOGF("MrtState[%u]: slot=%u addr=0x%010" PRIx64
		     " target_mask=0x%x shader_mask=0x%x out_mode=%u"
		     " fmt=0x%08" PRIx32 " nfmt=0x%08" PRIx32 " order=0x%08" PRIx32
		     " width=%u height=%u tile=%u"
		     " blend=%s src=%u dst=%u alpha_src=%u alpha_dst=%u\n",
		     log_id, i, rt.base.addr, ctm, csm, ps_input_info.target_output_mode[i],
		     static_cast<uint32_t>(rt.info.format), static_cast<uint32_t>(rt.info.channel_type),
		     static_cast<uint32_t>(rt.info.channel_order), rt.attrib2.width + 1,
		     rt.attrib2.height + 1, static_cast<uint32_t>(rt.attrib3.tile_mode),
		     bc.enable ? "true" : "false", bc.color_srcblend, bc.color_destblend, bc.alpha_srcblend,
		     bc.alpha_destblend);
	}
}

static void LogDrawTargetState(const char* draw_name, const RenderColorInfo& color,
                               const RenderDepthInfo& depth, const CommandBuffer& buffer,
                               const ShaderPixelInputInfo& ps_input_info, uint32_t index_count,
                               uint32_t flags) {
	const auto& ctx  = buffer.GetRegisters();
	const auto& ucfg = buffer.GetUserConfig();
	if (!color.image_id) {
		return;
	}

	auto log_id = g_draw_state_log_count.fetch_add(1);
	if (log_id >= 192) {
		return;
	}

	const auto& cc             = ctx.GetColorControl();
	const auto& bc             = ctx.GetBlendControl(color.target_slot);
	const auto& dc             = ctx.GetDepthControl();
	const auto& vp             = ctx.GetScreenViewport();
	const auto& vp0            = vp.viewports[0];
	const auto& ps_resources   = ps_input_info.stage.program->info;
	const auto  sampled_images = std::count_if(
	    ps_resources.images.begin(), ps_resources.images.end(), [](const auto& image) {
		    return image.resource_class == ShaderRecompiler::IR::ImageResourceClass::Sampled;
	    });

	const auto extent = color.Extent();
	const auto sc     = calc_final_scissor(vp, ctx.GetScanModeControl(), extent, 0);

	LOGF(
	    "DrawTargetState[%u]: frame=%d %s target=%s addr=0x%010" PRIx64
	    " extent=%ux%u prim=%u index_count=%u flags=0x%08" PRIx32 " color_mask=0x%08" PRIx32
	    " cc_mode=%u cc_op=0x%02x"
	    " blend=%s src=%u dst=%u comb=%u ps_tex=%d sampled=%d storage=%d ps_kill=%s target_mode0=%u"
	    " depth_test=%s depth_write=%s depth_func=%u depth_clear=%s viewport=(%.1f,%.1f %.1fx%.1f) "
	    "scissor=(%d,%d)-(%d,%d)\n",
	    log_id, buffer.GetContext().GetGpu().GetFrameNum(), draw_name, RenderColorTypeName(color),
	    color.desc.info.data.address, extent.width, extent.height,
	    static_cast<uint32_t>(ucfg.GetPrimType()), index_count, flags, ctx.GetRenderTargetMask(),
	    cc.mode, cc.op,
	    bc.enable ? "true" : "false", bc.color_srcblend, bc.color_destblend, bc.color_comb_fcn,
	    static_cast<int>(ps_resources.images.size()), static_cast<int>(sampled_images),
	    static_cast<int>(ps_resources.images.size() - sampled_images),
	    ps_input_info.ps_pixel_kill_enable ? "true" : "false", ps_input_info.target_output_mode[0],
	    dc.z_enable ? "true" : "false", dc.z_write_enable ? "true" : "false", dc.zfunc,
	    depth.depth_clear_enable ? "true" : "false", vp0.xoffset - vp0.xscale,
	    vp0.yoffset - vp0.yscale, vp0.xscale * 2.0f, vp0.yscale * 2.0f, sc.left, sc.top, sc.right,
	    sc.bottom);

	LogMrtState(draw_name, buffer, ps_input_info);
}

static void LogDrawInputState(const CommandBuffer& buffer, const RenderColorInfo& color,
                              const ShaderVertexInputInfo& vs_input_info,
                              uint32_t index_type_and_size, uint32_t index_count,
                              const void* index_addr) {
	auto log_id = g_draw_input_log_count.fetch_add(1);
	if (log_id >= 64) {
		return;
	}

	LOGF("DrawInputState[%u]: frame=%d target=%s addr=0x%010" PRIx64
	     " index_type=%u index_count=%u index_addr=0x%016" PRIx64
	     " vs_resources=%d vs_buffers=%d\n",
	     log_id, buffer.GetContext().GetGpu().GetFrameNum(), RenderColorTypeName(color),
	     color.desc.info.data.address, index_type_and_size, index_count,
	     reinterpret_cast<uint64_t>(index_addr), vs_input_info.resources_num,
	     vs_input_info.buffers_num);

	for (int bi = 0; bi < vs_input_info.buffers_num; bi++) {
		const auto& b = vs_input_info.buffers[bi];
		LOGF("DrawInputState[%u]: vb[%d] addr=0x%010" PRIx64
		     " stride=%u records=%u fetch_index=%u\n",
		     log_id, bi, b.addr, b.stride, b.num_records, b.fetch_index);

		const auto* bytes = reinterpret_cast<const uint8_t*>(b.addr);
		if (bytes != nullptr && b.stride != 0) {
			const uint32_t records = std::min<uint32_t>(b.num_records, 4u);
			for (uint32_t rec = 0; rec < records; rec++) {
				const auto* rec_bytes = bytes + static_cast<uint64_t>(rec) * b.stride;
				const auto  dword_num = std::min<uint32_t>(b.stride / 4u, 12u);
				uint32_t    raw[12]   = {};
				float       flt[12]   = {};
				for (uint32_t i = 0; i < dword_num; i++) {
					std::memcpy(&raw[i], rec_bytes + i * 4u, sizeof(raw[i]));
					std::memcpy(&flt[i], rec_bytes + i * 4u, sizeof(flt[i]));
				}
				LOGF("DrawInputState[%u]: vb[%d].rec[%u] stride=%u dwords=%u raw=%08" PRIx32
				     " %08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32
				     " %08" PRIx32 " %08" PRIx32 " %08" PRIx32
				     " f=(%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f)\n",
				     log_id, bi, rec, b.stride, dword_num, raw[0], raw[1], raw[2], raw[3], raw[4],
				     raw[5], raw[6], raw[7], raw[8], flt[0], flt[1], flt[2], flt[3], flt[4], flt[5],
				     flt[6], flt[7], flt[8]);

				for (int ai = 0; ai < vs_input_info.resources_num; ai++) {
					const auto& r  = vs_input_info.resources[ai];
					const auto& rd = vs_input_info.resources_dst[ai];
					if (rd.buffer_index != bi) {
						continue;
					}
					const auto offset = static_cast<uint32_t>(r.Base48() - b.addr);
					if (offset + 4u <= b.stride &&
					    r.Format() == Prospero::BufferFormat::k8_8_8_8UNorm) {
						uint32_t packed = 0;
						std::memcpy(&packed, rec_bytes + offset, sizeof(packed));
						const auto r8 = (packed >> 0u) & 0xffu;
						const auto g8 = (packed >> 8u) & 0xffu;
						const auto b8 = (packed >> 16u) & 0xffu;
						const auto a8 = (packed >> 24u) & 0xffu;
						LOGF("DrawInputState[%u]: vb[%d].rec[%u].attr[%d] dst=v%d fmt=56 "
						     "rgba8=%02" PRIx32 "%02" PRIx32 "%02" PRIx32 "%02" PRIx32
						     " rgba=(%.3f,%.3f,%.3f,%.3f)\n",
						     log_id, bi, rec, ai, rd.register_start, r8, g8, b8, a8,
						     static_cast<double>(r8) / 255.0, static_cast<double>(g8) / 255.0,
						     static_cast<double>(b8) / 255.0, static_cast<double>(a8) / 255.0);
					}
				}
			}
		}

		for (int ai = 0; ai < vs_input_info.resources_num; ai++) {
			const auto& r  = vs_input_info.resources[ai];
			const auto& rd = vs_input_info.resources_dst[ai];
			if (rd.buffer_index != bi) {
				continue;
			}
			LOGF("DrawInputState[%u]: attr[%d] offset=%u dst=v%d regs=%d fetch_index=%u "
			     "sharp=%08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32 "\n",
			     log_id, ai, static_cast<uint32_t>(r.Base48() - b.addr), rd.register_start,
			     rd.registers_num, rd.fetch_index, r.fields[0], r.fields[1], r.fields[2], r.fields[3]);
		}
	}
}

static void UpdateGraphicsDynamicState(const CommandBuffer& buffer, DynamicState& dynamic_state,
                                       const ShaderVertexInputInfo& vs_input_info,
                                       const RenderDepthInfo& depth, const RenderState& rendering) {
	KYTY_PROFILER_FUNCTION();
	FrameBreakdown::VAdd(FrameBreakdown::g_pl.dyn_calls);

	const auto& ctx = buffer.GetRegisters();
	const auto&        vp  = ctx.GetScreenViewport();
	const vk::Extent2D framebuffer_extent {rendering.width, rendering.height};
	const auto& outputs = vs_input_info.stage.program->info.outputs;
	const bool  indexed_viewports =
	    std::any_of(outputs.begin(), outputs.end(), [](const auto& output) {
		    return output.kind == ShaderRecompiler::IR::StageOutputKind::ViewportIndex;
	    });
	constexpr uint32_t viewport_slots = std::size(HW::ScreenViewport {}.viewports);
	std::array<vk::Viewport, viewport_slots> viewports {};
	std::array<vk::Rect2D, viewport_slots>   scissors {};
	const uint32_t viewport_count = indexed_viewports ? viewport_slots : 1;
	const bool     menu_draw      = vs_input_info.clip_space.enabled && !ctx.GetClipControl().clip_disable;
	for (uint32_t i = 0; i < viewport_count; i++) {
		const auto& guest    = vp.viewports[i];
		auto&       viewport = viewports[i];
		if (ctx.GetClipControl().clip_disable) {
			const auto& limits = buffer.GetGraphics().GetPhysicalDeviceProperties().limits;
			viewport.width  = static_cast<float>(std::min(limits.maxViewportDimensions[0], 16384u));
			viewport.height = static_cast<float>(std::min(limits.maxViewportDimensions[1], 16384u));
		} else {
			viewport.x      = guest.xoffset - guest.xscale;
			viewport.y      = guest.yoffset - guest.yscale;
			viewport.width  = guest.xscale * 2.0f;
			viewport.height = guest.yscale * 2.0f;
		}
		viewport.minDepth =
		    guest.zoffset - (ctx.GetClipControl().dx_clip_space ? 0.0f : guest.zscale);
		viewport.maxDepth = guest.zscale + guest.zoffset;

		auto final_scissor =
		    calc_final_scissor(vp, ctx.GetScanModeControl(), framebuffer_extent, i);
		if (menu_draw) [[unlikely]] {
			const auto& output = Nhl27Wide::GetOutput();
			const auto  fit    = [&output](int value, uint32_t size) {
				const float centre = static_cast<float>(size) * 0.5f;
				return static_cast<int>(std::lround((static_cast<float>(value) - centre) * output.scale + centre));
			};
			// A side at the edge of the picture stays there.
			if (final_scissor.left > 0) final_scissor.left = fit(final_scissor.left, output.width);
			if (final_scissor.top > 0) final_scissor.top = fit(final_scissor.top, output.height);
			if (final_scissor.right < static_cast<int>(output.width)) final_scissor.right = fit(final_scissor.right, output.width);
			if (final_scissor.bottom < static_cast<int>(output.height)) final_scissor.bottom = fit(final_scissor.bottom, output.height);
		}
		auto& scissor  = scissors[i];
		scissor.offset = {final_scissor.left, final_scissor.top};
		scissor.extent = {static_cast<uint32_t>(final_scissor.right - final_scissor.left),
		                  static_cast<uint32_t>(final_scissor.bottom - final_scissor.top)};
		if (viewport.width == 0.0f) {
			// Keep empty slots at their guest index; Vulkan requires a positive viewport width.
			viewport.width = 1.0f;
			scissor.extent = {0, 0};
		}
	}
	dynamic_state.SetViewports(std::span {viewports}.first(viewport_count));
	dynamic_state.SetScissors(std::span {scissors}.first(viewport_count));

	float line_width = ctx.GetLineWidth();
	if (line_width != 1.0f) {
		static bool logged = false;
		if (!logged) {
			LOGF("Render: temporary: clamping Vulkan line width %f to 1.0 because wideLines is "
			     "not enabled\n",
			     line_width);
			logged = true;
		}
		line_width = 1.0f;
	}
	dynamic_state.SetLineWidth(line_width);
	const auto&      blend = ctx.GetBlendColor();
	const std::array blend_constants {blend.red, blend.green, blend.blue, blend.alpha};
	dynamic_state.SetBlendConstants(blend_constants);
	dynamic_state.SetDepthTestEnabled(depth.depth_test_enable);
	dynamic_state.SetDepthWriteEnabled(depth.depth_write_enable);
	dynamic_state.SetDepthCompareOp(depth.depth_compare_op);
#if !defined(__APPLE__)
	dynamic_state.SetDepthBoundsTestEnabled(depth.depth_bounds_test_enable);
	if (depth.depth_bounds_test_enable) {
		dynamic_state.SetDepthBounds(ctx.GetDepthBoundsMin(), ctx.GetDepthBoundsMax());
	}
#endif

	const auto& mode              = ctx.GetModeControl();
	const auto& poly_offset       = ctx.GetPolyOffset();
	const bool  use_front         = mode.poly_offset_front_enable && !mode.cull_front;
	const bool  use_back          = mode.poly_offset_back_enable && !mode.cull_back;
	const bool  depth_bias_enable = use_front || use_back;
	dynamic_state.SetDepthBiasEnabled(depth_bias_enable);
	if (depth_bias_enable) {
		// Vulkan has one bias for both faces. Prefer a visible front face when both are enabled.
		const float guest_constant_factor =
		    use_front ? poly_offset.front_offset : poly_offset.back_offset;
		const float constant_factor = ConvertPolygonOffsetConstantFactor(
		    guest_constant_factor, poly_offset, depth.desc.view_info.format);
		const float slope_factor =
		    (use_front ? poly_offset.front_scale : poly_offset.back_scale) / 16.0f;
		dynamic_state.SetDepthBias(constant_factor, poly_offset.clamp, slope_factor);
	}

	dynamic_state.SetStencilTestEnabled(depth.stencil_test_enable);
	if (depth.stencil_test_enable) {
		const auto& front = depth.stencil_front;
		const auto& back  = depth.stencil_back;
		dynamic_state.SetStencilOps({front.failOp, front.passOp, front.depthFailOp, front.compareOp},
		                            {back.failOp, back.passOp, back.depthFailOp, back.compareOp});
		dynamic_state.SetStencilCompareMasks(front.compareMask, back.compareMask);
		dynamic_state.SetStencilWriteMasks(front.writeMask, back.writeMask);
		dynamic_state.SetStencilReferences(front.reference, back.reference);
	}

#if defined(__APPLE__)
	// MoltenVK has no VK_EXT_color_write_enable; the pipeline is created without the
	// eColorWriteEnableEXT dynamic state and relies on the static colorWriteMask instead.
#else
	vk::Bool32 enable[RENDER_COLOR_ATTACHMENTS_MAX] = {};
	for (uint32_t slot = 0; slot < rendering.num_color_attachments; slot++) {
		enable[slot] = rendering.color_attachments[slot].image_view != nullptr;
	}
	dynamic_state.SetColorWriteEnables(std::span {enable}.first(rendering.num_color_attachments));
#endif
}

static bool DrawHasValidVertexShader(const HW::Shader& sh_ctx) {

	const auto& vs = sh_ctx.GetVs();
	return vs.es_regs.data_addr != 0;
}

static bool PixelShaderHasDepthOrCoverageSideEffects(const HW::ShaderRegisters& sh_regs) {
	const auto& db = sh_regs.db_shader_control;
	return db.shader_kill_enable || db.shader_z_export_enable || db.shader_mask_export_enable ||
	       db.shader_dual_export_enable || db.shader_execute_on_noop || sh_regs.AlphaToMask();
}

// RenderExecutor::AcquireDrawRenderState() restores each member: keep it in sync.
struct DrawRenderState {
	RenderDepthInfo       depth_info;
	RenderColorInfo       color_info[RENDER_COLOR_ATTACHMENTS_MAX] = {};
	uint32_t              color_count                              = 0;
	bool                  ps_active                                = true;
	std::array<ShaderVertexInputInfo, 3> vertex_info;
	ShaderPixelInputInfo  ps_input_info;
	PipelineCache::GraphicsPrograms programs;
	// The targets of the draw: color_info and depth_info, or those of the render target memo
	// when the draw reuses the targets of the draw before.
	RenderColorInfo* colors = color_info;
	RenderDepthInfo* depth  = &depth_info;
};
static_assert(std::is_trivially_destructible_v<DrawRenderState>);

struct RenderExecutor::DrawRenderStorage {
	DrawRenderState state {};
	// Only tessellation draws write the input infos of the second and third vertex stages.
	bool tessellation_stages_written = false;
};

template <typename T>
static void ValueInitialize(T& object) {
	::new (static_cast<void*>(std::addressof(object))) T {};
}

// A draw state is 36 KB, 30 KB of it the input infos of the three vertex stages, and
// value-initializing one on the stack took ~0.6 us per draw. Reuse one state and restore its
// value-initialized contents, skipping the tessellation stages when no draw wrote them.
// A resolution ahead of execution (see ResolveDrawAhead): the draw state with its shader
// programs, the storage their stages point to, and whether the execution thread still uses it.
struct RenderExecutor::ResolvedDraw {
	DrawRenderStorage storage;
	ProgramResolution programs;
	std::atomic_bool  busy {false};
};

// A resolver that gets this far ahead of the execution thread waits for the oldest resolution to be
// released. Each resolution is about 38 KB: 320 of them (12 MB) did not stay in cache or in the TLB's
// reach, and the execution thread read them cold (paused in-boot A/B, 48 per draw resolver instead of
// 160: draw -1.2%, dispatch -1.9%). In play the resolvers need the slack: at 48 the execution thread
// waited for them (idle 163 vs 94 ms/s, about -6% fps); 96 did not (idle 171 vs 212 ms/s).
struct RenderExecutor::ResolvedDrawRing {
	static constexpr size_t Size = 192;

	std::array<ResolvedDraw, Size> draws;
	size_t                         next = 0;
};

void RenderExecutor::PrefetchResolvedDraw(const ResolvedDraw* resolved, int step) {
	resolved->programs.Prefetch(step);
	if (step != 0) {
		return;
	}
	// The parts of the draw state the execution thread reads first (the state is about 36 KB).
	const auto lines = [](const void* data, size_t bytes) {
		const auto* p = static_cast<const char*>(data);
		for (size_t at = 0; at < bytes; at += 64) {
			_mm_prefetch(p + at, _MM_HINT_T0);
		}
	};
	const auto& state = resolved->storage.state;
	lines(&state.programs, sizeof(state.programs));
	lines(&state.depth_info, sizeof(state.depth_info));
	lines(&state.color_info[0], std::min(sizeof(state.color_info), size_t {1024}));
	lines(&state.vertex_info[0], std::min(sizeof(state.vertex_info[0]), size_t {1024}));
	lines(&state.ps_input_info, std::min(sizeof(state.ps_input_info), size_t {512}));
}

void RenderExecutor::ReleaseResolvedDraw(ResolvedDraw* resolved) noexcept {
	resolved->busy.store(false, std::memory_order_release);
}

// The render targets the last draw acquired. Nearly every draw renders to the targets of the
// draw before it, with the same target registers, and acquiring them again repeats the same
// lookups (image discovery, color metadata, attachment views, HTile state) with the same results.
// A draw reuses them while nothing those lookups depend on can have changed:
//  - only draws executed since the targets were acquired: any other operation and any
//    submission invalidate them, so no guest-visible effect let the guest write in between;
//  - the target registers and the slice offset are the same;
//  - no image was registered or unregistered, and each target image (and stencil association)
//    still has the tracking, dirty and ownership state the acquisition left it in;
//  - no work wrote cached buffers since, and no page of the color/HTile metadata became CPU
//    dirty. The guest writes metadata through the GPU; a CPU write between two draws would need
//    the GPU to wait for it (WAIT_REG_MEM), and the first operation after a wait invalidates the
//    targets too.
// Draws with depth or stencil clears are not reused. Image layout transitions, attachment
// layouts and binding state are still set by every draw.
struct RenderExecutor::RenderTargetMemo {
	struct MetadataEpoch {
		GuestRange range;
		uint64_t   epoch = 0;
	};

	// Registers ResolveRenderColorTarget() and ResolveRenderDepthTarget() read.
	uint64_t                                                   context_id   = 0;
	uint32_t                                                   mrt_mask     = 0;
	uint32_t                                                   slice_offset = 0;
	uint32_t                                                   target_mask  = 0;
	std::array<HW::RenderTarget, RENDER_COLOR_ATTACHMENTS_MAX> targets {};
	HW::DepthRenderTarget                                      depth {};
	HW::RenderControl                                          render_control {};
	std::array<float, 3>                                       depth_values {};
	uint8_t                                                    stencil_clear = 0;
	bool                                                       depth_wanted  = false;

	// A draw captured its registers and is acquiring its targets.
	bool pending = false;
	// The outputs below are the targets of the last draw.
	bool                                                           valid                = false;
	uint64_t                                                       tick                 = 0;
	uint64_t                                                       image_set_epoch      = 0;
	uint64_t                                                       gpu_write_generation = 0;
	std::array<MetadataEpoch, RENDER_COLOR_ATTACHMENTS_MAX + 1>    metadata {};
	uint32_t                                                       metadata_count = 0;
	std::array<ImageLookupState, RENDER_COLOR_ATTACHMENTS_MAX + 2> images {};
	uint32_t                                                       image_count = 0;
	std::array<RenderColorInfo, RENDER_COLOR_ATTACHMENTS_MAX>      colors {};
	uint32_t                                                       color_count = 0;
	RenderDepthInfo                                                depth_info;
	std::array<vk::ImageView, RENDER_COLOR_ATTACHMENTS_MAX>        color_views {};
	vk::ImageView                                                  depth_view = nullptr;
};

template <typename T>
static bool SameBytes(const T& a, const T& b) {
	static_assert(std::is_trivially_copyable_v<T>);
	return std::memcmp(&a, &b, sizeof(T)) == 0;
}

template <typename T>
static void CopyBytes(T& destination, const T& source) {
	static_assert(std::is_trivially_copyable_v<T>);
	std::memcpy(&destination, &source, sizeof(T));
}

void RenderExecutor::InvalidateRenderTargetMemo() noexcept {
	m_draw_window++;
	if (m_render_target_memo != nullptr) {
		m_render_target_memo->valid   = false;
		m_render_target_memo->pending = false;
	}
	m_render_targets_reused = false;
}

void RenderExecutor::CaptureRenderTargetKey(const HW::Context& hw, uint32_t mrt_mask,
                                            uint32_t slice_offset) {
	if (m_render_target_memo == nullptr) {
		m_render_target_memo = {new RenderTargetMemo {},
		                        [](RenderTargetMemo* memo) { delete memo; }};
	}
	auto& memo   = *m_render_target_memo;
	memo.valid   = false;
	memo.pending = !graphics_debug_dump_enabled();
	if (!memo.pending) {
		return;
	}
	memo.context_id   = m_context_id;
	memo.mrt_mask     = mrt_mask;
	memo.slice_offset = slice_offset;
	memo.target_mask  = hw.GetRenderTargetMask();
	for (uint32_t slot = 0; slot < RENDER_COLOR_ATTACHMENTS_MAX; slot++) {
		if ((mrt_mask & (1u << slot)) != 0) {
			CopyBytes(memo.targets[slot], hw.GetRenderTarget(slot));
		}
	}
	CopyBytes(memo.depth, hw.GetDepthRenderTarget());
	CopyBytes(memo.render_control, hw.GetRenderControl());
	memo.depth_wanted  = DepthStencilTargetWanted(hw);
	memo.depth_values  = {hw.GetDepthClearValue(), hw.GetDepthBoundsMin(), hw.GetDepthBoundsMax()};
	memo.stencil_clear = hw.GetStencilClearValue();
}

bool RenderExecutor::RenderTargetMemoCurrent() {
	const auto& memo  = *m_render_target_memo;
	auto&       cache = m_context.GetTextureCache();
	if (memo.tick != m_context.GetCommandScheduler().CurrentTick() ||
	    memo.image_set_epoch != cache.ImageSetEpoch() ||
	    memo.gpu_write_generation != m_context.GetBufferCache().GpuWriteGeneration()) {
		return false;
	}
	for (uint32_t i = 0; i < memo.image_count; i++) {
		const auto& state = memo.images[i];
		const auto* image = cache.m_slot_images.try_get(state.id);
		if (image == nullptr || !image->registered || image->binding.needs_rebind ||
		    ImageLookupState::Of(state.id, *image) != state) {
			return false;
		}
	}
	auto& buffers = m_context.GetBufferCache();
	for (uint32_t i = 0; i < memo.metadata_count; i++) {
		const auto& metadata = memo.metadata[i];
		if (buffers.CpuDirtyEpoch(metadata.range.address, metadata.range.size) != metadata.epoch) {
			return false;
		}
	}
	return true;
}

bool RenderExecutor::TryReuseRenderTargets(const HW::Context& hw, uint32_t mrt_mask,
                                           uint32_t slice_offset, DrawRenderState& state) {
	if (m_render_target_memo == nullptr || !m_render_target_memo->valid) {
		return false;
	}
	auto& memo = *m_render_target_memo;
	if (memo.mrt_mask != mrt_mask || memo.slice_offset != slice_offset) {
		return false;
	}
	// Operations with the same context snapshot have the same registers.
	if (m_context_id == 0 || memo.context_id != m_context_id) {
		// The depth bounds only set dynamic state: draws that differ in them (a deferred light
		// each) reuse the targets and take the bounds below.
		// Neither do the depth and stencil test controls, as long as the draw still wants a
		// depth/stencil target: they are refreshed below (layouts follow per draw).
		const float depth_clear = hw.GetDepthClearValue();
		if (memo.target_mask != hw.GetRenderTargetMask() ||
		    !SameBytes(memo.depth, hw.GetDepthRenderTarget()) ||
		    !SameBytes(memo.render_control, hw.GetRenderControl()) ||
		    memo.depth_wanted != DepthStencilTargetWanted(hw) ||
		    !SameBytes(memo.depth_values[0], depth_clear) ||
		    memo.stencil_clear != hw.GetStencilClearValue()) {
			return false;
		}
		for (uint32_t slot = 0; slot < RENDER_COLOR_ATTACHMENTS_MAX; slot++) {
			if ((mrt_mask & (1u << slot)) != 0 &&
			    !SameBytes(memo.targets[slot], hw.GetRenderTarget(slot))) {
				return false;
			}
		}
		memo.context_id = m_context_id;
	}
	if (!RenderTargetMemoCurrent()) {
		return false;
	}
	// The draw uses the memo's targets in place: only a draw that acquires its targets itself
	// stores new ones.
	if (memo.depth_info.image_id) {
		ApplyDepthStencilTestState(hw, memo.depth_info);
	}
	state.color_count = memo.color_count;
	state.colors      = memo.colors.data();
	state.depth       = &memo.depth_info;
	for (uint32_t i = 0; i < memo.color_count; i++) {
		BindRenderTarget(memo.colors[i].image_id);
	}
	if (memo.depth_info.image_id) {
		BindRenderTarget(memo.depth_info.image_id);
	}
	return true;
}

void RenderExecutor::StoreRenderTargetMemo(const RenderColorInfo* colors, uint32_t color_count,
                                           const RenderDepthInfo& depth, const vk::ImageView* views,
                                           vk::ImageView depth_view, ImageId stencil) {
	auto& memo   = *m_render_target_memo;
	memo.pending = false;
	// Clears consume their state; the next draw acquires its targets itself.
	if (depth.depth_clear_enable || depth.load_clear_aspects || depth.stencil_clear_enable) {
		return;
	}
	auto& cache             = m_context.GetTextureCache();
	auto& buffers           = m_context.GetBufferCache();
	memo.metadata_count     = 0;
	memo.image_count        = 0;
	const auto add_metadata = [&](const ImageInfo& info) {
		if (info.metadata.kind == ImageMetadataKind::None || info.metadata.range.Empty()) {
			return true;
		}
		const auto range                     = info.metadata.range;
		memo.metadata[memo.metadata_count++] = {range,
		                                        buffers.CpuDirtyEpoch(range.address, range.size)};
		return true;
	};
	const auto add_image = [&](ImageId id) {
		memo.images[memo.image_count++] = ImageLookupState::Of(id, cache.m_slot_images[id]);
	};
	for (uint32_t i = 0; i < color_count; i++) {
		if (!add_metadata(colors[i].desc.info)) {
			return;
		}
		add_image(colors[i].image_id);
		memo.colors[i]      = colors[i];
		memo.color_views[i] = views[i];
	}
	if (depth.image_id) {
		if (!add_metadata(depth.desc.info)) {
			return;
		}
		add_image(depth.image_id);
		if (stencil) {
			add_image(stencil);
		}
	}
	memo.color_count          = color_count;
	memo.depth_info           = depth;
	memo.depth_view           = depth_view;
	memo.tick                 = m_context.GetCommandScheduler().CurrentTick();
	memo.image_set_epoch      = cache.ImageSetEpoch();
	memo.gpu_write_generation = buffers.GpuWriteGeneration();
	memo.valid                = true;
}

// A vertex input info is 9.6 KB, nearly all of it three arrays of RES_MAX entries that its
// writers fill from the front and its readers read only up to resources_num and buffers_num:
// restore the entries its last use filled and the members after the arrays (value-initializing
// all of it for every draw resolution wrote 1.5 GB/s; resolve thread -9% busy in play).
// P14 diagnostic: an attachment smaller than the render area built from its desc is a GPU fault.
static void NoteAttachmentMismatch(const char* prefix, uint64_t tick, uint64_t address, uint32_t desc_width,
                                   uint32_t desc_height, const vk::Extent3D& image_extent,
                                   uint32_t base_level, uint32_t area_width, uint32_t area_height) {
	const auto image_width  = std::max(image_extent.width >> base_level, 1u);
	const auto image_height = std::max(image_extent.height >> base_level, 1u);
	if ((image_width == desc_width && image_height == desc_height) ||
	    !NoteExtentPairOnce(prefix, address, desc_width, image_width)) {
		return;
	}
	std::printf("%s: tick=%llu addr=0x%llx desc=%ux%u image=%ux%u base_level=%u area=%ux%u\n", prefix,
	            static_cast<unsigned long long>(tick), static_cast<unsigned long long>(address),
	            desc_width, desc_height, image_width, image_height, base_level, area_width, area_height);
	std::fflush(stdout);
}

// The render area must lie inside every attachment. The guest extent comes from discovery, the
// attachment is a view of a cache image: should the image be smaller (a depth target asked for
// 512x512 over a 400x512 image), rendering the guest extent writes past it, which the NVIDIA
// driver reports as a "3D WIDTH ZT violation" before the GPU times out. Bounded to the smaller of
// the cache's extent and the extent really allocated, and logged (the first 32).
// Upstream KytyPS5 22c02672, from usa-ratt/KytyPS5-GT7 15cddeb.
static vk::Extent2D ClampToBacking(const Image& image, uint32_t base_level, vk::Extent2D extent,
                                   uint64_t address, const char* kind) {
	vk::Extent2D backing {std::max(image.info.extent.width >> base_level, 1u),
	                      std::max(image.info.extent.height >> base_level, 1u)};
	if (image.backing.image != nullptr) {
		backing.width  = std::min(backing.width, std::max(image.backing.extent.width >> base_level, 1u));
		backing.height = std::min(backing.height, std::max(image.backing.extent.height >> base_level, 1u));
	}
	if (backing.width >= extent.width && backing.height >= extent.height) {
		return extent;
	}
	static std::atomic<uint32_t> reports {0};
	if (reports.fetch_add(1, std::memory_order_relaxed) < 32u) {
		std::printf("NHL27RTCLAMP: %s 0x%016" PRIx64 " is %ux%u but its image is %ux%u (level %u): "
		            "render area bounded to the image\n",
		            kind, address, extent.width, extent.height, backing.width, backing.height,
		            base_level);
		std::fflush(stdout);
	}
	return {std::min(extent.width, backing.width), std::min(extent.height, backing.height)};
}

// The same for array layers: a layered pass (a shadow cascade) over more layers than the image
// has writes past its end. Bounded to the allocated layers, and logged (the first 32).
static uint32_t ClampLayersToBacking(const Image& image, uint32_t base_layer, uint32_t layer_count,
                                     uint64_t address, const char* kind) {
	if (image.backing.image == nullptr) {
		return layer_count;
	}
	const uint32_t available = image.backing.layers > base_layer ? image.backing.layers - base_layer : 1u;
	if (layer_count <= available) {
		return layer_count;
	}
	static std::atomic<uint32_t> reports {0};
	if (reports.fetch_add(1, std::memory_order_relaxed) < 32u) {
		std::printf("NHL27RTCLAMP: %s 0x%016" PRIx64 " renders %u layers from layer %u but its image "
		            "has %u: layers bounded to the image\n",
		            kind, address, layer_count, base_layer, image.backing.layers);
		std::fflush(stdout);
	}
	return available;
}

static void ResetVertexInputInfo(ShaderVertexInputInfo& info) {
	static_assert(std::is_trivially_copyable_v<ShaderVertexInputInfo>);
	static const ShaderVertexInputInfo defaults {};
	const auto resources = static_cast<size_t>(std::clamp(info.resources_num, 0, ShaderVertexInputInfo::RES_MAX));
	const auto buffers   = static_cast<size_t>(std::clamp(info.buffers_num, 0, ShaderVertexInputInfo::RES_MAX));
	std::copy_n(defaults.resources, resources, info.resources);
	std::copy_n(defaults.resources_dst, resources, info.resources_dst);
	std::copy_n(defaults.buffers, buffers, info.buffers);
	info.native_draw = defaults.native_draw;
	constexpr auto tail = offsetof(ShaderVertexInputInfo, stage);
	static_assert(tail >= offsetof(ShaderVertexInputInfo, buffers) + sizeof(ShaderVertexInputInfo::buffers));
	std::memcpy(reinterpret_cast<uint8_t*>(&info) + tail, reinterpret_cast<const uint8_t*>(&defaults) + tail,
	            sizeof(ShaderVertexInputInfo) - tail);
}

static void ResetDrawRenderState(DrawRenderState& state, bool tessellation_stages) {
	ValueInitialize(state.depth_info);
	// Only the first color_count targets are read, and resolving a target resets it first; the
	// first one is also logged for draws without targets.
	ValueInitialize(state.color_info[0]);
	state.color_count = 0;
	state.ps_active   = true;
	ResetVertexInputInfo(state.vertex_info[0]);
	if (tessellation_stages) {
		ResetVertexInputInfo(state.vertex_info[1]);
		ResetVertexInputInfo(state.vertex_info[2]);
	}
	ValueInitialize(state.ps_input_info);
	ValueInitialize(state.programs);
	state.colors = state.color_info;
	state.depth  = &state.depth_info;
}

DrawRenderState& RenderExecutor::AcquireDrawRenderState(bool tessellation, bool& shaders_resolved) {
	// The operations before this draw executed: the resolution holds when the guest memory it
	// read still has the same bytes.
	auto* resolved = std::exchange(m_resolved_draw, nullptr);
	if (resolved == nullptr || tessellation) {
		GuestReadLog::NoteNoResolution();
	}
	shaders_resolved =
	    resolved != nullptr && !tessellation && resolved->programs.reads.StillValid();
	// KYTY_DBG_CP_READS=1: how many draws use the resolve thread's read-ahead (NHL27AHEAD, 2 s).
	if (Libs::Graphics::CpReadDebugEnabled()) {
		static uint64_t counts[3] {};
		static auto     last = std::chrono::steady_clock::now();
		counts[resolved == nullptr ? 0 : shaders_resolved ? 1 : 2]++;
		if ((counts[0] + counts[1] + counts[2]) % 1024 == 0 && std::chrono::steady_clock::now() - last > std::chrono::seconds(2)) {
			last = std::chrono::steady_clock::now();
			std::printf("NHL27AHEAD: draws resolved ahead=%llu stale=%llu not resolved=%llu\n",
			            static_cast<unsigned long long>(counts[1]), static_cast<unsigned long long>(counts[2]),
			            static_cast<unsigned long long>(counts[0]));
			std::fflush(stdout);
			counts[0] = counts[1] = counts[2] = 0;
		}
	}
	if (shaders_resolved) {
		return resolved->storage.state;
	}
	if (m_draw_state == nullptr) {
		m_draw_state = {new DrawRenderStorage {},
		                [](DrawRenderStorage* storage) { delete storage; }};
	} else {
		ResetDrawRenderState(m_draw_state->state, m_draw_state->tessellation_stages_written);
	}
	m_draw_state->tessellation_stages_written = tessellation;
	return m_draw_state->state;
}

struct DrawCallInfo {
	CommandBufferDebugOp debug_op       = CommandBufferDebugOp::DrawIndex;
	uint32_t             index_count    = 0;
	uint32_t             instance_count = 0;
	uint32_t             first_instance = 0;
	const NativeIndirectDraw* native_source = nullptr;

	[[nodiscard]] bool IsIndexed() const { return debug_op == CommandBufferDebugOp::DrawIndex; }
	[[nodiscard]] const char* Name() const { return IsIndexed() ? "DrawIndex" : "DrawIndexAuto"; }
};

// Debug: KYTY_DBG_LOG_SMALL_TEX=1 logs, once per unique (vs, ps) pair:
//  NHL27TEX1x1:  the PS binds at least one <=1x1 image (any render target size)
//  NHL27TEXFS:   no 1x1 image, rt0 >= 1920 wide, 3/4 vertices or 3/6 indices (max 300)
//  NHL27TEXENV:  rt0 square with side 32..1024 (environment/cube capture candidates, max 300)
static void DbgLogSmallTextureDraw(const PreparedBindings* ps, const DrawRenderState& state,
                                   const DrawCallInfo& draw, uint64_t vs_hash, uint64_t ps_hash) {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_DBG_LOG_SMALL_TEX");
		return value != nullptr && *value != '\0' && *value != '0';
	}();
	if (!enabled || ps == nullptr) {
		return;
	}

	static std::mutex                              mutex;
	static std::set<std::pair<uint64_t, uint64_t>> seen_tex;
	static std::set<std::pair<uint64_t, uint64_t>> seen_fs;
	static std::set<std::pair<uint64_t, uint64_t>> seen_env;
	static uint32_t                                fs_logged  = 0;
	static uint32_t                                env_logged = 0;

	bool has_small = false;
	for (const auto& image: ps->images) {
		if (image.desc.info.extent.width <= 1 && image.desc.info.extent.height <= 1) {
			has_small = true;
			break;
		}
	}

	const bool     rt0_valid = state.color_count != 0;
	const auto&    rt0_info  = state.colors[0];
	const auto     rt0       = rt0_info.Extent();
	const uint32_t rt0_w     = rt0_valid ? rt0.width : 0;
	const uint32_t rt0_h     = rt0_valid ? rt0.height : 0;
	const bool     indexed   = draw.IsIndexed();
	const bool     fs_count  = indexed ? (draw.index_count == 3 || draw.index_count == 6)
	                                   : (draw.index_count == 3 || draw.index_count == 4);
	const bool     fs_like   = rt0_valid && rt0_w >= 1920 && fs_count;
	const bool     env_like  = rt0_valid && rt0_w == rt0_h && rt0_w >= 32 && rt0_w <= 1024;

	const auto key = std::make_pair(vs_hash, ps_hash);
	std::lock_guard lock(mutex);

	const char* tag = nullptr;
	if (has_small) {
		if (!seen_tex.insert(key).second) {
			return;
		}
		tag = "NHL27TEX1x1";
	} else if (fs_like && fs_logged < 300) {
		if (!seen_fs.insert(key).second) {
			return;
		}
		++fs_logged;
		tag = "NHL27TEXFS";
	}

	std::string images;
	for (uint32_t i = 0; i < ps->images.size(); i++) {
		const auto& image = ps->images[i];
		const auto& info  = image.desc.info;
		const bool  is_tiny = info.extent.width <= 1 && info.extent.height <= 1;
		char        buf[192];
		std::snprintf(buf, sizeof(buf), "%s%u:%ux%ux%u fmt=%u addr=0x%llx%s", i == 0 ? "" : ", ",
		              i, info.extent.width, info.extent.height, info.extent.depth,
		              static_cast<unsigned>(info.guest_format),
		              static_cast<unsigned long long>(info.data.address), is_tiny ? " SMALL" : "");
		images += buf;
	}

	if (tag == nullptr) {
		// Environment-capture candidate: only when no 1x1 image matched above.
		if (!env_like || env_logged >= 300 || !seen_env.insert(key).second) {
			return;
		}
		++env_logged;
		tag = "NHL27TEXENV";
	}

	const char* rt0_type = "none";
	switch (rt0_info.desc.info.type) {
		case Prospero::ImageType::kColor2D: rt0_type = "2D"; break;
		case Prospero::ImageType::kColor2DArray: rt0_type = "2DArray"; break;
		case Prospero::ImageType::kCube: rt0_type = "Cube"; break;
		default: rt0_type = "other"; break;
	}
	std::printf("%s: vs=0x%016llx ps=0x%016llx verts=%u inst=%u rt0=%ux%u fmt=%u "
	            "rt0_type=%s rt0_layer=%u rt0_mip=%u rt0_layers=%u images=[%s]\n",
	            tag, static_cast<unsigned long long>(vs_hash),
	            static_cast<unsigned long long>(ps_hash), draw.index_count, draw.instance_count,
	            rt0_w, rt0_h, static_cast<unsigned>(rt0_info.desc.info.guest_format), rt0_type,
	            rt0_info.guest_array_layer, rt0_info.guest_mip_level,
	            rt0_info.desc.info.resources.layers, images.c_str());
	std::fflush(stdout);
}

// DIAGNOSTIC (KYTY_DBG_DEPTH_ALIAS_ADDR): sampled/storage bindings of a draw that overlap the
// address filter. Only called while the filter is set.
static void LogDepthAliasBinds(uint64_t seq, std::span<PreparedBindings* const> stages) {
	for (const auto* stage: stages) {
		for (const auto& binding: stage->images) {
			const auto& info = binding.desc.info;
			if (!DepthAliasLog::Want(info.data.address, info.data.size) ||
			    !DepthAliasLog::TakeLine()) {
				continue;
			}
			std::printf("NHL27DEPTH: bind #%llu draw addr=0x%llx size=0x%llx fmt=%s extent=%ux%u "
			            "usage=%s\n",
			            static_cast<unsigned long long>(seq),
			            static_cast<unsigned long long>(info.data.address),
			            static_cast<unsigned long long>(info.data.size),
			            vk::to_string(info.pixel_format).c_str(), info.extent.width,
			            info.extent.height,
			            binding.desc.type == TextureCache::BindingType::Texture ? "sampled"
			                                                                    : "storage");
		}
	}
}

// Depth targets whose clear to 1.0 came with a draw that does not write depth (stencil only), and whose next draw tested
// "greater": that draw was hidden, so the target is cleared to 0.0 from then on.
class ReversedTargets {
public:
	// Every draw with a depth target; one load when nothing is open.
	void Next(const RenderDepthInfo& depth) {
		const auto open = m_open.load(std::memory_order_relaxed);
		if (open == 0 || open != depth.desc.info.data.address || !depth.depth_test_enable || !depth.depth_write_enable) {
			return;
		}
		m_open.store(0, std::memory_order_relaxed);
		const bool reversed = IsReversed(depth);
		std::lock_guard lock(m_mutex);
		const auto      known = std::ranges::find(m_known, open);
		if (reversed == (known != m_known.end())) {
			return;
		}
		if (reversed) {
			m_known[m_next++ % m_known.size()] = open;
		} else {
			*known = 0;
		}
		if (m_lines++ < 40) {
			std::printf("NHL27METAREV: %ux%u addr=0x%llx zfunc=%u: cleared to %s from now on\n", depth.desc.info.extent.width,
			            depth.desc.info.extent.height, static_cast<unsigned long long>(open),
			            static_cast<unsigned>(depth.depth_compare_op), reversed ? "0" : "the register");
			std::fflush(stdout);
		}
	}
	void Open(uint64_t address) { m_open.store(address, std::memory_order_relaxed); }
	bool Known(uint64_t address) {
		std::lock_guard lock(m_mutex);
		return std::ranges::find(m_known, address) != m_known.end();
	}
	static bool IsReversed(const RenderDepthInfo& depth) {
		return depth.depth_compare_op == vk::CompareOp::eGreater || depth.depth_compare_op == vk::CompareOp::eGreaterOrEqual;
	}

private:
	std::atomic<uint64_t>   m_open {0};
	std::mutex              m_mutex;
	std::array<uint64_t, 8> m_known {};
	uint32_t                m_next  = 0;
	uint32_t                m_lines = 0;
};

// The value a depth target is cleared to. A clear that comes from its HTile memory (not from a clear draw) takes the
// DB_DEPTH_CLEAR register, and the register can be old: 1.0 from another pass in front of draws that test "greater or
// equal" hides all of them (the full-screen player card of NHL 27). The console reads the register at each such draw, the
// emulator once. So: 0.0 for a draw that writes depth with "greater" or "greater or equal", for an HTile word of 0 (cleared
// to 0.0), and for a target where that was the order of the draws before. KYTY_META_CLEAR_VALUE=0: the register, as before.
[[gnu::noinline]] static uint32_t DepthClearBits(TextureCache& cache, const RenderDepthInfo& depth) {
	static ReversedTargets targets;
	const auto             value = std::bit_cast<uint32_t>(depth.depth_clear_value);
	if (depth.depth_clear_enable || !(depth.load_clear_aspects & vk::ImageAspectFlagBits::eDepth)) {
		targets.Next(depth);
		return value;
	}
	static const bool on = [] {
		const char* text = std::getenv("KYTY_META_CLEAR_VALUE");
		return text == nullptr || text[0] != '0';
	}();
	const auto address = depth.desc.info.data.address;
	const auto fill    = cache.MetaFill(depth.desc.info.metadata.range.address);
	const bool one     = depth.depth_clear_value == 1.0f;
	const bool writes  = depth.depth_test_enable && depth.depth_write_enable;
	bool       replace = one && (fill == 0 || (writes && ReversedTargets::IsReversed(depth)));
	if (one && !writes) {
		replace = replace || targets.Known(address);
		targets.Open(address);
	}
	replace = replace && on;
	{
		const auto&                              extent = depth.desc.info.extent;
		const auto                               zfunc  = static_cast<uint32_t>(depth.depth_compare_op);
		static std::mutex                        mutex;
		static std::set<std::array<uint64_t, 3>> seen;
		const std::array<uint64_t, 3>            key {
            (static_cast<uint64_t>(extent.width) << 32) | extent.height, (static_cast<uint64_t>(value) << 32) | fill,
            static_cast<uint64_t>(zfunc) | (depth.depth_test_enable ? 8u : 0u) | (depth.depth_write_enable ? 16u : 0u) |
                (replace ? 32u : 0u)};
		std::lock_guard lock(mutex);
		if (seen.size() < 200 && seen.insert(key).second) {
			std::printf("NHL27METAUSE: %ux%u addr=0x%llx fill=0x%x clear=%g zfunc=%u ztest=%d zwrite=%d used=%g\n", extent.width,
			            extent.height, static_cast<unsigned long long>(address), fill,
			            static_cast<double>(depth.depth_clear_value), zfunc, depth.depth_test_enable ? 1 : 0,
			            depth.depth_write_enable ? 1 : 0, replace ? 0.0 : static_cast<double>(depth.depth_clear_value));
			std::fflush(stdout);
		}
	}
	return replace ? 0u : value;
}

RenderState RenderExecutor::AcquireRenderTargets(CommandBuffer& buffer, RenderColorInfo* colors,
                                                 uint32_t color_count, RenderDepthInfo& depth,
                                                 vk::ImageAspectFlags& feedback_aspects,
                                                 std::span<PreparedBindings* const> stages,
                                                 DepthMerge::Key* candidate) {
	EXIT_IF(colors == nullptr || color_count > RENDER_COLOR_ATTACHMENTS_MAX);
	feedback_aspects = {};
	auto&       cache = m_context.GetTextureCache();
	// The targets of the draw before, when this draw reused them and they are still current (the
	// texture bindings of this draw may have rediscovered them).
	const RenderTargetMemo* memo = nullptr;
	if (m_render_targets_reused && m_render_target_memo->valid &&
	    m_render_target_memo->color_count == color_count &&
	    m_render_target_memo->depth_info.image_id == depth.image_id && RenderTargetMemoCurrent()) {
		memo = m_render_target_memo.get();
		for (uint32_t i = 0; i < color_count && memo != nullptr; i++) {
			if (memo->colors[i].image_id != colors[i].image_id) {
				memo = nullptr;
			}
		}
	}
	if (m_render_targets_reused && memo == nullptr) {
		// The draw acquires the memo's targets in place (see TryReuseRenderTargets()) and may
		// update them: the memo no longer describes the draw before.
		m_render_target_memo->valid = false;
	}
	const bool store =
	    memo == nullptr && m_render_target_memo != nullptr && m_render_target_memo->pending;
	std::array<vk::ImageView, RENDER_COLOR_ATTACHMENTS_MAX> color_views {};
	vk::ImageView                                           depth_view = nullptr;
	ImageId                                                 stencil_id {};
	RenderState state {};
	state.width                 = std::numeric_limits<uint32_t>::max();
	state.height                = std::numeric_limits<uint32_t>::max();
	state.num_layers            = std::numeric_limits<uint32_t>::max();
	state.num_color_attachments = 0;
	// DIAGNOSTIC (KYTY_DBG_DEPTH_ALIAS): one sequence number per draw, shared by its depth,
	// colour and bind lines. Without the address filter only depth-target draws take one.
	const uint64_t dbg_seq = DepthAliasLog::Enabled() && (depth.image_id || DepthAliasLog::Filtered())
	                             ? DepthAliasLog::NextSeq()
	                             : 0;
	if (DepthAliasLog::Enabled() && DepthAliasLog::Filtered()) {
		LogDepthAliasBinds(dbg_seq, stages);
	}
	for (uint32_t i = 0; i < color_count; i++) {
		auto& target = colors[i];
		if (DepthAliasLog::Enabled() && DepthAliasLog::Filtered() &&
		    DepthAliasLog::Want(target.desc.info.data.address, target.desc.info.data.size) &&
		    DepthAliasLog::TakeLine()) {
			// DIAGNOSTIC (KYTY_DBG_DEPTH_ALIAS_ADDR): colour render target overlapping the window.
			const auto ext = target.Extent();
			std::printf("NHL27DEPTH: color_draw #%llu rt%u addr=0x%llx size=0x%llx fmt=%s "
			            "extent=%ux%u mip=%u layer=%u\n",
			            static_cast<unsigned long long>(dbg_seq), target.target_slot,
			            static_cast<unsigned long long>(target.desc.info.data.address),
			            static_cast<unsigned long long>(target.desc.info.data.size),
			            vk::to_string(target.desc.info.pixel_format).c_str(), ext.width, ext.height,
			            target.guest_mip_level, target.guest_array_layer);
		}
		EXIT_IF(!target.image_id);
		const auto owner = cache.m_slot_images.try_get(target.image_id);
		if (owner == nullptr || (!owner->registered && !owner->info.data.Empty()) ||
		    owner->binding.needs_rebind) {
			EXIT("color target changed after render-state discovery\n");
		}
		const auto image_view = memo != nullptr
		                            ? memo->color_views[i]
		                            : cache.FindRenderTarget(target.image_id, target.desc);
		color_views[i]        = image_view;
		auto&      image      = cache.GetImage(target.image_id);
		if (image.download_still) {
			cache.ArmStillPublish(target.image_id);
		}
		EXIT_IF(image.backing.samples != target.desc.info.samples || image_view == nullptr);
		NoteAttachmentMismatch("NHL27RTMISMATCH", m_context.GetCommandScheduler().CurrentTick(),
		                       target.desc.info.data.address, target.Extent().width,
		                       target.Extent().height, image.info.extent,
		                       target.desc.view_info.base_level, state.width, state.height);
		const auto& view   = target.desc.view_info;
		const auto  layout = image.binding.is_bound ? vk::ImageLayout::eGeneral
		                                            : vk::ImageLayout::eColorAttachmentOptimal;
		image.binding.attachment_layout = layout;
		image.binding.attachment_access =
		    vk::AccessFlagBits2::eColorAttachmentRead | vk::AccessFlagBits2::eColorAttachmentWrite;
		image.Transit(layout, image.binding.attachment_access,
		              ImageSubresourceRange {view.base_level, view.level_count, view.base_layer,
		                                     view.layer_count},
		              buffer.Handle());
		const auto extent       = ClampToBacking(image, view.base_level, target.Extent(),
		                                         target.desc.info.data.address, "color");
		state.width             = std::min(state.width, extent.width);
		state.height            = std::min(state.height, extent.height);
		state.num_layers        = std::min(state.num_layers,
		                                   ClampLayersToBacking(image, view.base_layer, view.layer_count,
		                                                        target.desc.info.data.address, "color"));
		state.num_color_attachments = std::max(state.num_color_attachments, target.target_slot + 1);
		auto& attachment            = state.color_attachments[target.target_slot];
		attachment.image_view   = image_view;
		attachment.image_layout = layout;
	}
	if (depth.image_id) {
		static const bool log_shadow = std::getenv("KYTY_DBG_LOG_SHADOW") != nullptr;
		if (log_shadow && color_count == 0) {
			// DIAGNOSTIC: depth-only (shadow-map style) passes, logged once per unique state.
			static std::mutex                           mtx;
			static std::vector<std::array<uint64_t, 4>> seen;
			const auto& dex = depth.desc.info.extent;
			const auto& dcx = buffer.GetRegisters().GetDepthControl();
			const std::array<uint64_t, 4> key {
			    depth.desc.info.data.address,
			    (static_cast<uint64_t>(dex.width) << 32) | dex.height,
			    (static_cast<uint64_t>(depth.depth_clear_enable) << 8) |
			        (static_cast<uint64_t>(dcx.zfunc) << 1) |
			        (static_cast<uint64_t>(dcx.z_write_enable) << 12) |
			        (static_cast<uint64_t>(std::bit_cast<uint32_t>(depth.depth_clear_value)) << 32),
			    static_cast<uint64_t>(depth.desc.view_info.format)};
			std::lock_guard<std::mutex> lock(mtx);
			if (std::find(seen.begin(), seen.end(), key) == seen.end()) {
				seen.push_back(key);
				printf("NHL27SHADOW: depth-only pass addr=0x%llx %ux%u fmt=%s clear=%d clearval=%g "
				       "zfunc=%u zwrite=%d ztest=%d\n",
				       static_cast<unsigned long long>(depth.desc.info.data.address), dex.width,
				       dex.height, vk::to_string(depth.desc.view_info.format).c_str(),
				       depth.depth_clear_enable ? 1 : 0, depth.depth_clear_value, dcx.zfunc,
				       dcx.z_write_enable ? 1 : 0, dcx.z_enable ? 1 : 0);
			}
		}
		const auto owner = cache.m_slot_images.try_get(depth.image_id);
		if (owner == nullptr || !owner->registered || owner->binding.needs_rebind) {
			EXIT("depth target changed after render-state discovery\n");
		}
		// The image keeps the clear value for pending HTile clears applied outside a depth bind.
		depth.desc.info.metadata.clear_word = std::bit_cast<uint32_t>(depth.depth_clear_value);
		// A reused acquisition had no depth clear and no HTile clear to consume.
		const auto depth_cleared = [&] {
			const auto& metadata = depth.desc.info.metadata;
			return depth.depth_clear_enable ||
			       (metadata.kind == ImageMetadataKind::Htile &&
			        cache.IsMetaCleared(metadata.range.address, depth.desc.view_info.base_layer));
		};
		const auto image_view =
		    memo != nullptr
		        ? memo->depth_view
		        : cache.FindDepthTarget(depth.image_id, depth.desc, &stencil_id, depth_cleared());
		depth_view = image_view;
		if (memo == nullptr) {
			const auto& metadata = depth.desc.info.metadata;
			if (metadata.kind == ImageMetadataKind::Htile && depth.depth_clear_enable &&
			    !cache.ClearMeta(metadata.range.address)) {
				EXIT("failed to acquire HTile metadata for a depth clear\n");
			}
			const bool meta_clear =
			    metadata.kind == ImageMetadataKind::Htile &&
			    cache.IsMetaCleared(metadata.range.address, depth.desc.view_info.base_layer);
			depth.load_clear_aspects = {};
			if (depth.depth_clear_enable || meta_clear)
				depth.load_clear_aspects |= vk::ImageAspectFlagBits::eDepth;
			// Apply pending clears to compressed stencil as well as depth.
			if (depth.stencil_clear_enable || (meta_clear && metadata.stencil_compressed))
				depth.load_clear_aspects |= vk::ImageAspectFlagBits::eStencil;
			if (meta_clear &&
			    !cache.TouchMeta(metadata.range.address, depth.desc.view_info.base_layer, false)) {
				EXIT("failed to consume HTile clear state\n");
			}
		}
		auto& image = cache.GetImage(depth.image_id);
		EXIT_IF(image_view == nullptr || image.backing.samples != depth.desc.info.samples);
		NoteAttachmentMismatch("NHL27ZTMISMATCH", m_context.GetCommandScheduler().CurrentTick(),
		                       depth.desc.info.data.address, depth.desc.info.extent.width,
		                       depth.desc.info.extent.height, image.info.extent,
		                       depth.desc.view_info.base_level, state.width, state.height);
		const auto draw_writes = depth.AttachmentWriteAspects();
		vk::ImageAspectFlags sampled_aspects;
		for (const auto* stage: stages) {
			for (const auto& binding: stage->images) {
				if (binding.image_id != depth.image_id ||
				    binding.desc.type != TextureCache::BindingType::Texture) continue;
				const auto native =
				    std::ranges::find(image.views, binding.image_view, &CachedImageView::view);
				EXIT_IF(native == image.views.end());
				sampled_aspects |= native->info.aspect;
				feedback_aspects |= DepthFeedbackAspects(draw_writes, depth.desc.view_info,
				                                         native->info);
			}
		}
		if (feedback_aspects && !m_context.GetGraphics().attachment_feedback_loop_enabled) {
			// Without VK_EXT_attachment_feedback_loop_dynamic_state (the RX 9070 XT driver lacks it)
			// the draw samples the depth it writes in the GENERAL layout below: formally a race, in
			// practice the previous contents. Some NHL 27 scenes do this; do not terminate.
			static std::atomic_flag reported = ATOMIC_FLAG_INIT;
			if (!reported.test_and_set(std::memory_order_relaxed)) {
				std::printf("NHL27DEPTHFEEDBACK: a draw samples the depth attachment it writes; the "
				            "host lacks attachment feedback loops, using the general layout\n");
				std::fflush(stdout);
			}
			static std::atomic_bool logged = false;
			if (!logged.exchange(true, std::memory_order_relaxed)) {
				std::printf("depth attachment feedback loop is not supported by the host\n");
			}
		}
		auto layout = depth_attachment_layout(depth);
		if (sampled_aspects & ~DepthReadableAspects(layout)) {
			layout = m_context.GetGraphics().attachment_feedback_loop_enabled
			             ? vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT
			             : vk::ImageLayout::eGeneral;
		}
		// Keep the conservative tracker mask even when a read-only pass omits the store.
		const auto access = vk::AccessFlagBits2::eDepthStencilAttachmentRead |
		                    vk::AccessFlagBits2::eDepthStencilAttachmentWrite;
		image.binding.attachment_layout = layout;
		image.binding.attachment_access = access;
		const auto& view                = depth.desc.view_info;
		auto prepare_depth = [&](vk::AccessFlags2 mask) {
			image.Transit(layout, mask,
			              ImageSubresourceRange {view.base_level, view.level_count, view.base_layer,
			                                     view.layer_count}, buffer.Handle());
		};
		if (!candidate) {
			prepare_depth(access);
		}
		const auto depth_extent =
		    ClampToBacking(image, view.base_level,
		                   {depth.desc.info.extent.width, depth.desc.info.extent.height},
		                   depth.desc.info.data.address, "depth");
		state.width               = std::min(state.width, depth_extent.width);
		state.height              = std::min(state.height, depth_extent.height);
		state.num_layers          = std::min(state.num_layers,
		                                     ClampLayersToBacking(image, view.base_layer, view.layer_count,
		                                                          depth.desc.info.data.address, "depth"));
		const auto aspects        = ImageViewOps::DepthAspectMask(depth.desc.view_info.format);
		auto&      attachment     = state.depth_stencil_attachment;
		attachment.image_view     = image_view;
		attachment.image_layout   = layout;
		attachment.clear_value[0] = DepthClearBits(cache, depth);
		attachment.clear_value[1] = depth.stencil_clear_value;
		attachment.has_depth      = static_cast<bool>(aspects & vk::ImageAspectFlagBits::eDepth);
		attachment.depth_clear =
		    static_cast<bool>(depth.load_clear_aspects & vk::ImageAspectFlagBits::eDepth);
		attachment.has_stencil    = static_cast<bool>(aspects & vk::ImageAspectFlagBits::eStencil);
		attachment.stencil_clear =
		    static_cast<bool>(depth.load_clear_aspects & vk::ImageAspectFlagBits::eStencil);
		if (candidate) {
			// Compute the same final read mask as CommitBindings, but only for the
			// measured whole-image, read-only case. No descriptor is rewritten.
			auto eligible = [&]() {
				if (!DepthMerge::Shape(state) || feedback_aspects || draw_writes ||
				    depth.depth_clear_enable || depth.stencil_clear_enable ||
				    (memo && depth_cleared()) || !image.info.IsDepth() ||
				    !image.registered || image.info.data.Empty() || image.info.IsVolume() || !image.binding.is_target ||
				    image.binding.shader_write || image.binding.needs_rebind ||
				    !DepthMerge::Whole(view.base_level, view.level_count, view.base_layer, view.layer_count,
				                       image.info.HostLevels(), image.info.resources.layers))
					return false;
				const auto &color = cache.GetImage(colors[0].image_id);
				const auto planes = [](const ImageInfo& info) {
					return DepthMerge::Planes{info.data, info.stencil, info.metadata.range};
				};
				const auto z = planes(image.info), c = planes(color.info);
				if (!color.registered || color.info.data.Empty() || color.binding.shader_write ||
				    color.binding.needs_rebind || !z.Valid() || !c.Valid() || !z.Separate(c))
					return false;
				bool sampled = false;
				auto valid = [&](const TextureBinding &binding) {
					if (binding.desc.type != TextureCache::BindingType::Texture || !binding.image_id ||
					    binding.image_id == colors[0].image_id)
						return false;
					if (binding.image_id == depth.image_id) {
						const auto &v = binding.desc.view_info;
						const auto native = std::ranges::find(image.views, binding.image_view, &CachedImageView::view);
						if (native == image.views.end() || !native->info.aspect ||
						    (native->info.aspect & ~DepthReadableAspects(layout))) return false;
						sampled = true;
						return DepthMerge::Whole(v.base_level, v.level_count, v.base_layer, v.layer_count,
						                         image.info.HostLevels(), image.info.resources.layers);
					}
					const auto &other = cache.GetImage(binding.image_id);
					if (other.backing.image == image.backing.image || other.backing.image == color.backing.image ||
					    other.binding.shader_write || other.binding.needs_rebind) return false;
					const auto sample = planes(other.info);
					return sample.data.ValidOrEmpty() && z.Separate(sample) && c.Separate(sample);
				};
				for (const auto *stage : stages) {
					for (const auto& source : stage->buffer_sources) {
						const GuestRange range{source.address, source.size};
						if (!z.Disjoint(range) || !c.Disjoint(range)) return false;
					}
					if (stage->gds.buffer || HasShaderBufferWrites(*stage->runtime) ||
					    !std::ranges::all_of(stage->images, valid) ||
					    !std::ranges::all_of(stage->table_images, valid))
						return false;
				}
				if (!sampled)
					return false;
				*candidate = {color.backing.image, image.backing.image, color.image_generation,
				              image.image_generation};
				return true;
			};
			const auto &tracked = image.backing.state;
			const bool ready = eligible();
			// Select NONE from the first draw, before comparing to the open pass.
			attachment.no_depth_stencil_store = ready;
			const bool join =
			    ready && buffer.depth_gate.Arm(*candidate, buffer.CanContinueDepth(state),
			                                  tracked.layout, tracked.access_mask, tracked.pl_stage,
			                                  !image.backing.subresource_states.empty());
			prepare_depth(join ? DepthMerge::combined : access);
		}
	}
	if (color_count == 0 && !depth.image_id) {
		const auto& limits = buffer.GetGraphics().GetPhysicalDeviceProperties().limits;
		state.width        = limits.maxFramebufferWidth;
		state.height       = limits.maxFramebufferHeight;
	}
	if (state.num_layers == std::numeric_limits<uint32_t>::max()) {
		state.num_layers = 1;
	}
	EXIT_IF(state.width == 0 || state.height == 0 || state.num_layers == 0 ||
	        state.width == std::numeric_limits<uint32_t>::max() ||
	        state.height == std::numeric_limits<uint32_t>::max());
	if (store) {
		StoreRenderTargetMemo(colors, color_count, depth, color_views.data(), depth_view,
		                      stencil_id);
	}
	return state;
}

static uint32_t DrawColorOutputMask(const HW::Context& ctx) {
	const auto& sh_regs     = ctx.GetShaderRegisters();
	const auto  write_mask  = ctx.GetRenderTargetMask() & sh_regs.m_cbShaderMask;
	uint32_t    output_mask = ctx.HasObjectPrimitiveIdOutput() ? 1u << 7u : 0;
	for (uint32_t index = 0; index < RENDER_COLOR_ATTACHMENTS_MAX; index++) {
		const auto slot = ShaderPixelExportTarget(sh_regs.m_cbShaderMask, index);
		if (slot >= RENDER_COLOR_ATTACHMENTS_MAX) {
			break;
		}
		if (sh_regs.target_output_mode[index] != 0 &&
		    render_target_mask_slot(write_mask, slot) != 0) {
			output_mask |= 1u << slot;
		}
	}
	return output_mask;
}

enum class CbColorMode : uint8_t {
	Disable            = 0,
	Normal             = 1,
	EliminateFastClear = 2,
	Resolve            = 3,
	FmaskDecompress    = 5,
	DccDecompress      = 6,
};

bool RenderExecutor::ConsumeMetadataColorOperation(CommandBuffer& buffer,
                                                   uint32_t render_target_slice_offset) {
	const auto& ctx  = buffer.GetRegisters();
	const auto  mode = ctx.GetColorControl().mode;
	// KYTY_FCE_MATERIALIZE=1, off by default: NHL 27 test Oct 22 (together with KYTY_NAN_CLAMP)
	// gave pitch-black ice.
	static const bool materialize_fce = [] {
		const char* value = std::getenv("KYTY_FCE_MATERIALIZE");
		return value != nullptr && value[0] == '1';
	}();
	if (materialize_fce && mode == static_cast<uint8_t>(CbColorMode::EliminateFastClear)) {
		// FCE can precede sampling the target with no ordinary draw to it in between. Resolve the
		// target so its pending clear is written into the expanded image first (upstream 31b7be9f).
		RenderColorInfo target {};
		ResolveRenderColorTarget(buffer, target, render_target_slice_offset, 0, true);
		static std::atomic<uint32_t> fce_count {0};
		if (fce_count.fetch_add(1, std::memory_order_relaxed) == 0) {
			Log::WriteToConsoleAndLog("NHL27FCE: first eliminate-fast-clear draw materialized\n");
		}
		return true;
	}
	// These special modes run color-buffer metadata or decompression operations. The shader is a
	// vehicle for that operation, and its exported color must not be applied as a normal draw.
	// Kyty stores expanded Vulkan images rather than compressed guest surfaces, so no equivalent
	// hardware pass is emitted. Tracked DCC clear state is materialized on attachment bind;
	// future CMask/FMask support can consume its state through the same TextureCache path.
	return mode == static_cast<uint8_t>(CbColorMode::EliminateFastClear) ||
	       mode == static_cast<uint8_t>(CbColorMode::FmaskDecompress) ||
	       mode == static_cast<uint8_t>(CbColorMode::DccDecompress);
}

// vertex_offset is the first vertex of non-indexed draws.
struct DrawEmitInfo {
	uint32_t first_vertex  = 0;
	NativeIndirectDraw* indirect_stage = nullptr;
	int32_t          vertex_offset  = 0;
	uint32_t         first_instance = 0;
	DrawIndirectArgs indirect;

};

struct DrawIndexBufferSource {
	uint64_t      address   = 0;
	const void*   host_data = nullptr;
	uint64_t      size      = 0;
	vk::IndexType type      = vk::IndexType::eUint16;
	uint32_t      guest_element_size = 0;
};

struct PreparedIndexBuffer {
	vk::Buffer     buffer = nullptr;
	vk::DeviceSize offset = 0;
	vk::IndexType  type   = vk::IndexType::eUint16;
};

static uint64_t VertexBufferDescriptorSize(int binding, const ShaderVertexInputInfo& info) {
	const auto& buffer = info.buffers[binding];
	if (buffer.stride != 0 || buffer.num_records == 0) {
		return static_cast<uint64_t>(buffer.stride) * buffer.num_records;
	}

	uint64_t size = 0;
	for (int i = 0; i < info.resources_num; i++) {
		if (info.resources_dst[i].buffer_index != binding) {
			continue;
		}
		const auto& resource = info.resources[i];
		// RDNA2 OOB_SELECT=2 only checks NumRecords != 0. A constant attribute still
		// fetches its entire format; NumRecords is not a byte count in this mode.
		const uint64_t extent = resource.OutOfBounds() == 2
		                            ? resource.Base48() - buffer.addr +
		                                  ShaderRecompiler::Format::GetFormatInfo(resource.Format()).byte_size
		                            : buffer.num_records;
		size = std::max(size, extent);
	}
	return size;
}

// Trivial: draws fill only the entries they use (no 3.5 KiB of zeroing per draw).
struct VertexBufferRange {
	uint64_t base_address;
	uint64_t requested_end;
	uint64_t acquired_end;
	Buffer*  buffer;
	uint64_t buffer_offset;

	[[nodiscard]] uint64_t RequestedSize() const { return requested_end - base_address; }
};

struct PreparedVertexBuffers {
	static constexpr uint32_t MaxBuffers = ShaderVertexInputInfo::RES_MAX;

	// Entries [0, count) are set.
	std::array<vk::Buffer, MaxBuffers>     buffers;
	std::array<vk::DeviceSize, MaxBuffers> offsets;
	std::array<vk::DeviceSize, MaxBuffers> sizes;
	uint32_t                               count = 0;
};

static PreparedVertexBuffers AcquireVertexBuffers(CommandBuffer&               buffer,
                                                  const ShaderVertexInputInfo& vs_input_info) {
	EXIT_IF(vs_input_info.buffers_num < 0 ||
	        vs_input_info.buffers_num > ShaderVertexInputInfo::RES_MAX);

	// Collect the non-empty guest vertex ranges.
	std::array<uint64_t, ShaderVertexInputInfo::RES_MAX>          sizes;
	std::array<VertexBufferRange, ShaderVertexInputInfo::RES_MAX> ranges;
	uint32_t                                                      range_count = 0;
	for (int i = 0; i < vs_input_info.buffers_num; i++) {
		const auto& vertex = vs_input_info.buffers[i];
		const auto  size   = VertexBufferDescriptorSize(i, vs_input_info);
		sizes[i]           = size;
		if (size == 0) {
			continue;
		}
		if (vertex.addr == 0 || size > UINT64_MAX - vertex.addr) {
			EXIT("invalid vertex buffer range: addr=0x%016" PRIx64 " size=0x%016" PRIx64 "\n",
			     vertex.addr, size);
		}
		ranges[range_count++] = {vertex.addr, vertex.addr + size, 0, nullptr, 0};
	}

	std::sort(ranges.begin(), ranges.begin() + range_count,
	          [](const VertexBufferRange& left, const VertexBufferRange& right) {
		          return left.base_address < right.base_address;
	          });

	// Merge overlapping or touching ranges before acquiring host buffers.
	std::array<VertexBufferRange, ShaderVertexInputInfo::RES_MAX> merged_ranges;
	uint32_t                                                      merged_count = 0;
	for (uint32_t i = 0; i < range_count; i++) {
		const auto& range = ranges[i];
		if (merged_count != 0 &&
		    merged_ranges[merged_count - 1].requested_end >= range.base_address) {
			merged_ranges[merged_count - 1].requested_end =
			    std::max(merged_ranges[merged_count - 1].requested_end, range.requested_end);
			continue;
		}
		merged_ranges[merged_count++] = {range.base_address, range.requested_end, 0, nullptr, 0};
	}

	auto& cache = buffer.GetContext().GetBufferCache();
	for (uint32_t i = 0; i < merged_count; i++) {
		auto& range = merged_ranges[i];
		// PPSA20298
		const auto size =
		    Libs::LibKernel::Memory::ClampRangeSize(range.base_address, range.RequestedSize());
		range.acquired_end = range.base_address + size;
		std::tie(range.buffer, range.buffer_offset) =
		    cache.ObtainBuffer(range.base_address, size, false);
	}

	// Rebuild slot bindings, offsetting non-empty slots into their acquired merged range.
	PreparedVertexBuffers prepared;
	prepared.count         = static_cast<uint32_t>(vs_input_info.buffers_num);
	vk::Buffer null_buffer = nullptr;
	for (int i = 0; i < vs_input_info.buffers_num; i++) {
		const auto& vertex = vs_input_info.buffers[i];
		const auto  size   = sizes[i];
		if (size == 0) {
			if (null_buffer == nullptr) {
				null_buffer = cache.GetBuffer(NULL_BUFFER_ID).Handle();
			}
			prepared.buffers[i] = null_buffer;
			prepared.offsets[i] = 0;
			prepared.sizes[i]   = 0;
			continue;
		}

		const auto range = std::find_if(merged_ranges.begin(), merged_ranges.begin() + merged_count,
		                                [&](const VertexBufferRange& value) {
			                                return vertex.addr >= value.base_address &&
			                                       vertex.addr < value.acquired_end;
		                                });
		if (range == merged_ranges.begin() + merged_count) {
			EXIT("vertex buffer address is outside the acquired range: addr=0x%016" PRIx64 "\n",
			     vertex.addr);
		}

		prepared.buffers[i] = range->buffer->Handle();
		prepared.offsets[i] = range->buffer_offset + vertex.addr - range->base_address;
		prepared.sizes[i]   = std::min(size, range->acquired_end - vertex.addr);
	}

	return prepared;
}

static void SetDrawDebugPhase(CommandBuffer& buffer, uint64_t submit_id, const DrawCallInfo& draw,
                              uint32_t phase) {
	buffer.SetDebugInfo(static_cast<uint32_t>(draw.debug_op), submit_id, phase, draw.index_count, 0,
	                    draw.instance_count, draw.first_instance);
}

static bool GetDrawTopology(const HW::UserConfig& ucfg, vk::PrimitiveTopology& topology) {

	topology = vk::PrimitiveTopology::ePointList;

	switch (ucfg.GetPrimType()) {
		case Prospero::PrimitiveType::kNone: return false;
		case Prospero::PrimitiveType::kPointList:
			topology = vk::PrimitiveTopology::ePointList;
			break;
		case Prospero::PrimitiveType::kLineList: topology = vk::PrimitiveTopology::eLineList; break;
		case Prospero::PrimitiveType::kLineStrip:
			topology = vk::PrimitiveTopology::eLineStrip;
			break;
		case Prospero::PrimitiveType::kTriList:
			topology = vk::PrimitiveTopology::eTriangleList;
			break;
		case Prospero::PrimitiveType::kTriFan:
		case Prospero::PrimitiveType::kPolygon:
			topology = vk::PrimitiveTopology::eTriangleFan;
			break;
		case Prospero::PrimitiveType::kTriStrip:
			topology = vk::PrimitiveTopology::eTriangleStrip;
			break;
		case Prospero::PrimitiveType::kPatch:
			if (!Config::TessellationEnabled()) return false;
			[[fallthrough]];
		case Prospero::PrimitiveType::kRectList:
		case Prospero::PrimitiveType::kRectListLegacy:
			topology = vk::PrimitiveTopology::ePatchList;
			break;
		case Prospero::PrimitiveType::kQuadListLegacy:
			topology = vk::PrimitiveTopology::eTriangleFan;
			break;
		default: {
			static std::atomic_bool logged = false;
			if (!logged.exchange(true, std::memory_order_relaxed)) {
				std::printf("Skipping draw with unknown primitive type: %u\n",
				            static_cast<uint32_t>(ucfg.GetPrimType()));
			}
			return false;
		}
	}

	return true;
}

static bool ResolvePrimitiveRestart(const CommandBuffer& buffer,
                                    const DrawIndexBufferSource& source) {
	const auto control = buffer.GetUserConfig().GetPrimitiveResetControl();
	EXIT_NOT_IMPLEMENTED((control & ~0x3u) != 0);
	if ((control & 0x1u) == 0) {
		return false;
	}
	switch (buffer.GetUserConfig().GetPrimType()) {
		case Prospero::PrimitiveType::kLineStrip:
		case Prospero::PrimitiveType::kTriFan:
		case Prospero::PrimitiveType::kTriStrip: break;
		default: return false;
	}

	const auto element_size = source.guest_element_size;
	const auto index_mask   = UINT32_MAX >> ((4 - element_size) * 8);
	const auto reset_index  = buffer.GetRegisters().GetPrimitiveResetIndex();
	if ((control & 0x2u) != 0 && (reset_index & ~index_mask) != 0) {
		return false;
	}
	const auto restart_index = reset_index & index_mask;
	if (restart_index == index_mask) {
		// Use native restart; the 8-bit path widens its marker to 0xffff.
		return true;
	}

	// A game can set a custom reset value without using it in the index buffer.
	// Keep restart off in that case; fail if we actually find the value.
	// Scan before preparing draw resources: readback can restart the command buffer.
	EXIT_NOT_IMPLEMENTED(source.address == 0);
	const auto* indices = reinterpret_cast<const uint8_t*>(source.address);
	for (uint64_t offset = 0; offset < source.size; offset += element_size) {
		uint32_t index = 0;
		std::memcpy(&index, indices + offset, element_size);
		EXIT_NOT_IMPLEMENTED(index == restart_index);
	}
	return false;
}

static void RefreshShaderPrograms(PipelineCache& pipeline_cache, const HW::Context& ctx,
                                  const HW::Shader& sh_ctx, const HW::UserConfig& user_config,
                                  uint32_t color_output_mask, DrawRenderState& state,
	                                  ProgramResolution* ahead, const NativeDrawShaderInfo& native_draw = {}) {
	const auto& vertex_shader_info = sh_ctx.GetVs();
	const auto& pixel_shader_info  = sh_ctx.GetPs();
	const auto& shader_regs        = ctx.GetShaderRegisters();

	state.programs      = {};
	state.ps_input_info = {};
	std::array<Prospero::ColorComponentMapping, RENDER_COLOR_ATTACHMENTS_MAX>
	    target_export_mapping {};
	for (uint32_t slot = 0; slot < RENDER_COLOR_ATTACHMENTS_MAX; slot++) {
		const auto& rt = ctx.GetRenderTarget(slot);
		if ((color_output_mask & (1u << slot)) != 0 && rt.base.addr != 0) {
			target_export_mapping[slot] =
			    TextureGetRenderTargetFormat(rt.info.format, rt.info.channel_type,
			                                 rt.info.channel_order)
			        .export_mapping;
		}
	}
	state.programs = pipeline_cache.GetCheckedGraphicsPrograms(
	    vertex_shader_info, pixel_shader_info, shader_regs, ctx, user_config, target_export_mapping,
	    state.ps_active, state.vertex_info, state.ps_input_info, native_draw, ahead);
}

static void RefreshShaders(CommandBuffer& buffer, const DrawCallInfo& draw,
                           uint32_t color_output_mask, DrawRenderState& state) {
	auto& pipeline_cache = buffer.GetContext().GetPipelineCache();
	buffer.GetContext().GetImageHeap().BeginDraw();

	if (draw.IsIndexed()) {
		LogDrawPhase(draw.Name(), "GetGraphicsPrograms");
	}
	NativeDrawShaderInfo native_draw;
	if (draw.native_source != nullptr) {
		native_draw.indexed = draw.native_source->indexed;
		for (uint32_t field = 0; field < 3; ++field) {
			const auto location = draw.native_source->shader_regs[field];
			if (location != Pm4::SH_NOP) native_draw.registers[field] =
			    8u + location - Pm4::SPI_SHADER_USER_DATA_GS_0;
		}
	}
	RefreshShaderPrograms(buffer.GetContext().GetPipelineCache(), buffer.GetRegisters(),
	                      buffer.GetShaders(), buffer.GetUserConfig(), color_output_mask, state,
	                      nullptr, native_draw);
}

static bool PixelShaderActive(const HW::Context& ctx, const HW::Shader& shaders,
                              uint32_t color_output_mask) {
	return shaders.GetPs().ps_regs.data_addr != 0 &&
	       (color_output_mask != 0 ||
	        PixelShaderHasDepthOrCoverageSideEffects(ctx.GetShaderRegisters()));
}

static void PredictDrawPipeline(PipelineCache& cache, const HW::Context& context, const HW::UserConfig& user_config,
                                const DrawRenderState& state, uint32_t color_output_mask) {
	vk::PrimitiveTopology topology {};
	if (state.programs.vertex[0] && GetDrawTopology(user_config, topology)) {
		cache.NoteGraphicsAhead(context, user_config, state.vertex_info[0], state.ps_active ? &state.ps_input_info : nullptr,
		                        state.programs, topology, color_output_mask);
	}
}

// KYTY_PIPELINE_AHEAD=2: a draw whose shader is new. Once a worker has compiled it, the draw is resolved again, only
// to predict its pipeline: the draw itself is left to the execution thread, as without this.
struct RenderExecutor::AheadRetry {
	HW::Context    context;
	HW::UserConfig user_config;
	HW::Shader     shaders;

	void Run(PipelineCache& cache) const {
		static thread_local const auto storage  = std::make_unique<DrawRenderStorage>();
		static thread_local const auto programs = std::make_unique<ProgramResolution>();
		auto&      state             = storage->state;
		const auto color_output_mask = DrawColorOutputMask(context);
		// The pixel and the vertex program can each be new, and then their permutations.
		for (int tries = 0; tries < 6; tries++) {
			ResetDrawRenderState(state, false);
			programs->Reset();
			state.ps_active = PixelShaderActive(context, shaders, color_output_mask);
			PipelineCache::BeginAheadDraw();
			RefreshShaderPrograms(cache, context, shaders, user_config, color_output_mask, state, programs.get());
			if (!programs->reads.Failed()) {
				PredictDrawPipeline(cache, context, user_config, state, color_output_mask);
				return;
			}
			if (!PipelineCache::AheadDrawQueued()) {
				// Another thread has the program in use, or the draw cannot be resolved ahead.
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			} else if (!cache.AwaitAheadPrograms()) {
				return;
			}
		}
	}
};

RenderExecutor::ResolvedDraw* RenderExecutor::ResolveDrawAhead(const HW::Context&    context,
                                                               const HW::UserConfig& user_config,
                                                               const HW::Shader&     shaders,
                                                               uint32_t              ring_index) {
	if (user_config.GetPrimType() == Prospero::PrimitiveType::kPatch) {
		return nullptr;
	}
	// As for dispatches: shaders the guest has not registered yet are looked up in order.
	const auto& vs = shaders.GetVs();
	if (!ShaderMapContains({vs.es_regs.data_addr, vs.gs_regs.data_addr, vs.ls_regs.data_addr,
	                        vs.hs_regs.data_addr, shaders.GetPs().ps_regs.data_addr})) {
		return nullptr;
	}
	auto& ring_storage = ring_index == 0 ? m_resolved_ring : m_resolved_ring_second;
	if (ring_storage == nullptr) {
		ring_storage = {new ResolvedDrawRing {}, [](ResolvedDrawRing* ring) { delete ring; }};
	}
	auto& ring = *ring_storage;
	auto& draw = ring.draws[ring.next];
	// The execution thread releases resolutions in order.
	for (Common::SpinWait wait; draw.busy.load(std::memory_order_acquire);) {
		if (!wait.Spin()) {
			std::this_thread::yield();
		}
	}
	// Experiment DrawResolver: each of the two rings holds half as many resolutions, as many in
	// total as one ring without it (the resolutions are large, and more of them did not stay in
	// cache).
	const size_t size = Common::Experiments::Enabled(Common::Experiments::DrawResolver)
	                        ? ResolvedDrawRing::Size / 2
	                        : ResolvedDrawRing::Size;
	ring.next = (ring.next + 1) % size;
	auto& state = draw.storage.state;
	ResetDrawRenderState(state, false);
	draw.programs.Reset();
	const auto color_output_mask = DrawColorOutputMask(context);
	state.ps_active              = PixelShaderActive(context, shaders, color_output_mask);
	PipelineCache::BeginAheadDraw();
	RefreshShaderPrograms(m_context.GetPipelineCache(), context, shaders, user_config,
	                      color_output_mask, state, &draw.programs);
	if (PipelineCache::AheadMode() == 2 && draw.programs.reads.Failed() && PipelineCache::AheadDrawQueued()) [[unlikely]] {
		// The register snapshots end with the operation: the retry has its own.
		auto retry = std::make_shared<AheadRetry>(AheadRetry {context, user_config, shaders});
		m_context.GetPipelineCache().QueueAheadRetry(
		    [&cache = m_context.GetPipelineCache(), retry = std::move(retry)] { retry->Run(cache); });
	}
	GuestReadLog::NoteResolved(draw.programs.reads);
	if (draw.programs.reads.Failed()) {
		return nullptr;
	}
	if (PipelineCache::AheadMode() != 0) [[unlikely]] {
		PredictDrawPipeline(m_context.GetPipelineCache(), context, user_config, state, color_output_mask);
	}
	// Published to the execution thread with the operation that carries it.
	draw.busy.store(true, std::memory_order_relaxed);
	return &draw;
}

bool RenderExecutor::PrepareDrawRenderState(CommandBuffer& buffer, bool shaders_resolved,
                                            const DrawCallInfo& draw,
                                            uint32_t            render_target_slice_offset,
                                            DrawRenderState&    state) {
	const auto color_output_mask = DrawColorOutputMask(buffer.GetRegisters());
	FrameBreakdown::DrawPrepBegin();
	FrameBreakdown::Add(FrameBreakdown::g_counters.dp_prof_calls);
	if (!shaders_resolved) {
		FrameBreakdown::Timer programs_timer(FrameBreakdown::g_counters.dp_prof_programs_ns);
		FrameBreakdown::Add(FrameBreakdown::g_counters.dp_prof_programs_calls);
		state.ps_active =
		    PixelShaderActive(buffer.GetRegisters(), buffer.GetShaders(), color_output_mask);
		RefreshShaders(buffer, draw, color_output_mask, state);
	}
	if (!state.programs.vertex[0]) return false;
	FrameBreakdown::Timer targets_timer(FrameBreakdown::g_counters.dp_prof_targets_ns);
	uint32_t mrt_mask = 0;
	if (state.ps_active) {
		for (const auto& output: state.ps_input_info.stage.program->info.outputs) {
			if (output.kind == ShaderRecompiler::IR::StageOutputKind::Mrt ||
			    output.kind == ShaderRecompiler::IR::StageOutputKind::ObjectPrimitiveId) {
				mrt_mask |= 1u << output.location;
			}
		}
	}
	mrt_mask &= color_output_mask;
	m_render_targets_reused =
	    TryReuseRenderTargets(buffer.GetRegisters(), mrt_mask, render_target_slice_offset, state);
	if (!m_render_targets_reused) {
		state.colors = state.color_info;
		state.depth  = &state.depth_info;
		CaptureRenderTargetKey(buffer.GetRegisters(), mrt_mask, render_target_slice_offset);
		if (draw.IsIndexed()) {
			LogDrawPhase(draw.Name(), "ResolveRenderColorTarget");
		}
		for (uint32_t slot = 0; slot < RENDER_COLOR_ATTACHMENTS_MAX; slot++) {
			if ((mrt_mask & (1u << slot)) != 0) {
				ResolveRenderColorTarget(buffer, state.color_info[state.color_count],
				                         render_target_slice_offset, slot);
				if (state.color_info[state.color_count].image_id) {
					state.color_count++;
				}
			}
		}
		if (draw.IsIndexed()) {
			LogDrawPhase(draw.Name(), "ResolveRenderDepthTarget");
		}
		ResolveRenderDepthTarget(buffer, state.depth_info);
	}
	// TODO(PPSA09243): Vulkan passes take one sample count. Where PS5 attachments mix counts,
	// keep those matching the raster count instead of resolving multisampled shadows.
	const auto colors       = std::span {state.color_info, state.color_count};
	const auto pass_samples = state.depth_info.image_id ? state.depth_info.desc.info.samples
	                                                    : state.color_info[0].desc.info.samples;
	if (std::ranges::any_of(colors, [&](const RenderColorInfo& color) {
		    return color.desc.info.samples != pass_samples;
	    })) {
		const auto raster =
		    render_sample_count(buffer.GetRegisters().GetAaConfig().msaa_num_samples);
		const auto dropped = std::ranges::remove_if(colors, [&](const RenderColorInfo& color) {
			return color.desc.info.samples != raster;
		});
		state.color_count -= static_cast<uint32_t>(dropped.size());
		if (state.depth_info.image_id && state.depth_info.desc.info.samples != raster) {
			state.depth_info = {};
		}
		static std::atomic_bool logged = false;
		if (!logged.exchange(true, std::memory_order_relaxed)) {
			Log::WriteToConsoleAndLog(
			    "Warning: dropping attachments whose sample count differs from the raster.\n");
		}
	}


	if (state.color_count == 0 && !state.depth->image_id && !state.ps_active) {
		LogFramebufferSkip(draw.Name(), state.colors[0], *state.depth, buffer, draw.index_count, 0);
		return false;
	}

	return true;
}

static PreparedIndexBuffer PrepareIndexBuffer(CommandBuffer&               buffer,
                                              const DrawIndexBufferSource& source) {
	PreparedIndexBuffer prepared;
	if (source.size == 0) {
		return prepared;
	}
	prepared.type = source.type;
	if (source.host_data != nullptr) {
		auto& stream = buffer.GetContext().GetBufferCache().GetUtilityBuffer(MemoryUsage::Stream);
		prepared.offset = stream.Copy(source.host_data, source.size, 16);
		prepared.buffer = stream.Handle();
	} else {
		auto [buffer_ptr, offset] =
		    buffer.GetContext().GetBufferCache().ObtainBuffer(source.address, source.size, false);
		prepared.buffer = buffer_ptr->Handle();
		prepared.offset = offset;
	}
	return prepared;
}

static void CommitVertexBuffers(CommandRecorder              vk_buffer,
                                const PreparedVertexBuffers& prepared) {
	for (uint32_t i = 0; i < prepared.count; i++) {
		EXIT_IF(prepared.buffers[i] == nullptr);
	}
	if (prepared.count != 0) {
		// Guest descriptor bounds must survive allocation merging in the cache.
		vk_buffer.bindVertexBuffers2(0, prepared.count, prepared.buffers.data(),
		                             prepared.offsets.data(), prepared.sizes.data(), nullptr);
	}
}

static void CommitIndexBuffer(CommandRecorder vk_buffer, const PreparedIndexBuffer& prepared) {
	if (prepared.buffer == nullptr) {
		return;
	}
	vk_buffer.bindIndexBuffer(prepared.buffer, prepared.offset, prepared.type);
}

static void LogDrawStateIfNeeded(const CommandBuffer& buffer, const DrawCallInfo& draw,
	                             const DrawRenderState& state, uint32_t index_type_and_size,
                                 const void* index_addr) {
	if (!graphics_debug_dump_enabled()) {
		return;
	}

	if (!draw.IsIndexed() && !Prospero::IsRectList(buffer.GetUserConfig().GetPrimType())) {
		return;
	}

	if (state.ps_active) {
		LogDrawTargetState(draw.Name(), state.colors[0], *state.depth, buffer, state.ps_input_info,
		                   draw.index_count, 0);
	}
	LogDrawInputState(buffer, state.colors[0], state.vertex_info[0], index_type_and_size,
	                  draw.index_count, index_addr);
}

static void EmitDrawPrimitives(const HW::UserConfig& ucfg, CommandRecorder vk_buffer,
                               const DrawCallInfo& draw, const DrawEmitInfo& emit) {
	switch (ucfg.GetPrimType()) {
		case Prospero::PrimitiveType::kPointList:
		case Prospero::PrimitiveType::kLineList:
		case Prospero::PrimitiveType::kLineStrip:
		case Prospero::PrimitiveType::kTriList:
		case Prospero::PrimitiveType::kTriFan:
		case Prospero::PrimitiveType::kTriStrip:
		case Prospero::PrimitiveType::kRectList:
		case Prospero::PrimitiveType::kPolygon:
		case Prospero::PrimitiveType::kRectListLegacy:
		case Prospero::PrimitiveType::kPatch:
			if (draw.IsIndexed()) {
				vk_buffer.drawIndexed(draw.index_count, draw.instance_count, 0, emit.vertex_offset,
				                      emit.first_instance);
			} else {
				vk_buffer.draw(draw.index_count, draw.instance_count,
				               static_cast<uint32_t>(emit.vertex_offset), emit.first_instance);
			}
			break;
		case Prospero::PrimitiveType::kQuadListLegacy:
			EXIT_NOT_IMPLEMENTED((draw.index_count & 0x3u) != 0);
			for (uint32_t i = 0; i < draw.index_count; i += 4) {
				if (draw.IsIndexed()) {
					vk_buffer.drawIndexed(4, draw.instance_count, i, emit.vertex_offset,
					                      emit.first_instance);
				} else {
					vk_buffer.draw(4, draw.instance_count,
					               i + static_cast<uint32_t>(emit.vertex_offset),
					               emit.first_instance);
				}
			}
			break;
		default: EXIT("unknown primitive type: %u\n", static_cast<uint32_t>(ucfg.GetPrimType()));
	}
}

// Pipeline and recording that the guest draw path last bound (KYTY_PIPELINE_MEMO).
struct GfxBindState {
	const void*       cmd {};
	uint64_t          tick  = 0;
	uint64_t          epoch = 0;
	vk::Pipeline      pipeline {};
};

bool RenderExecutor::CopyDepthToColor(CommandBuffer& buffer, const DrawCallInfo& draw,
                                       const DrawEmitInfo& emit, DrawRenderState& state) {
	if (!buffer.GetRegisters().GetRenderControl().copy_depth_to_color) {
		return false;
	}
	auto& ucfg = buffer.GetUserConfig();
	const auto& hw = buffer.GetRegisters();
	auto& depth = state.depth_info;
	auto& color = state.color_info[0];
	EXIT_NOT_IMPLEMENTED(!m_context.GetGraphics().maintenance8_enabled ||

	                     !Prospero::IsRectList(ucfg.GetPrimType()) ||
	                     draw.IsIndexed() || draw.index_count != 3 || draw.instance_count != 1 ||
	                     emit.vertex_offset != 0 || emit.first_instance != 0 ||
	                     state.color_count != 1 || color.target_slot != 0 || !depth.image_id ||
	                     color.desc.info.samples != 1 ||
	                     depth.desc.info.extent.width != color.Extent().width ||
	                     depth.desc.info.extent.height != color.Extent().height ||
	                     depth.desc.view_info.layer_count != 1 ||
	                     color.desc.view_info.layer_count != 1 ||
	                     hw.GetBlendControl(0).enable || state.ps_input_info.ps_pixel_kill_enable ||
	                     state.ps_input_info.ps_depth_export_enable ||
	                     state.ps_input_info.ps_sample_mask_export_enable);
	vk::ImageAspectFlags feedback;
	const auto rendering = AcquireRenderTargets(buffer, &color, 1, depth, feedback);
	if (depth.load_clear_aspects) {
		m_context.GetCommandScheduler().BeginRendering(rendering);
	}
	auto& cache = m_context.GetTextureCache();
	auto& source = cache.GetImage(depth.image_id);
	auto& destination = cache.GetImage(color.image_id);
	EXIT_NOT_IMPLEMENTED((source.backing.format != vk::Format::eD32Sfloat &&
	                      source.backing.format != vk::Format::eD32SfloatS8Uint) ||
	                     destination.backing.format != vk::Format::eR32Sfloat);
	const auto rect = calc_final_scissor(hw.GetScreenViewport(), hw.GetScanModeControl(),
	                                    {rendering.width, rendering.height}, 0);
	if (rect.right > rect.left && rect.bottom > rect.top) {
		const vk::ImageCopy region {
		    {vk::ImageAspectFlagBits::eDepth, depth.desc.view_info.base_level,
		     depth.desc.view_info.base_layer, 1}, {rect.left, rect.top, 0},
		    {vk::ImageAspectFlagBits::eColor, color.desc.view_info.base_level,
		     color.desc.view_info.base_layer, 1}, {rect.left, rect.top, 0},
		    {static_cast<uint32_t>(rect.right - rect.left),
		     static_cast<uint32_t>(rect.bottom - rect.top), 1}};
		m_context.GetCommandScheduler().EndRendering();
		const auto command = buffer.Handle();
		source.Transit(vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead,
		               {}, command);
		destination.Transit(vk::ImageLayout::eTransferDstOptimal,
		                    vk::AccessFlagBits2::eTransferWrite, {}, command);
		command.copyImage(source.backing.image, vk::ImageLayout::eTransferSrcOptimal,
		                  destination.backing.image, vk::ImageLayout::eTransferDstOptimal,
		                  1, &region);
	}
	return true;
}

void RenderExecutor::PrepareHairGlass(const CommandBuffer& buffer, const DrawRenderState& state) noexcept {
	const auto& layout = state.ps_input_info.stage.program->bindings;
	if (layout.hair_glass_dword == ShaderRecompiler::IR::PushData::NoStart) {
		return;
	}
	HairGlassList::ShaderData data {};
	if (state.color_count != 0 && state.colors[0].target_slot == 0) {
		// The formulas of HairGlass.h hold for these blends only.
		const auto& target      = state.colors[0];
		const auto& blend       = buffer.GetRegisters().GetBlendControl(0);
		const auto  destination = state.ps_input_info.dual_source_blending
		                              ? Prospero::BlendFactor::kSrc1Color
		                              : Prospero::BlendFactor::kOneMinusSrcAlpha;
		if (blend.enable && blend.color_comb_fcn == static_cast<uint8_t>(Prospero::BlendOp::kAdd) &&
		    blend.color_srcblend == static_cast<uint8_t>(Prospero::BlendFactor::kOne) &&
		    blend.color_destblend == static_cast<uint8_t>(destination)) {
			if (m_hair_glass == nullptr) {
				m_hair_glass = std::make_shared<HairGlassList>(m_context.GetGraphics(),
				                                               m_context.GetCommandScheduler());
			}
			data = m_hair_glass->Prepare(layout.hair_glass_role, target.desc.info.data.address,
			                             target.Extent());
		}
	}
	std::copy(data.begin(), data.end(),
	          m_graphics_bindings.pixel->shader_data.begin() + layout.hair_glass_dword);
}

void RenderExecutor::RecordHairGlass(CommandBuffer& buffer) noexcept {
	if (m_hair_glass != nullptr) {
		m_hair_glass->Record(buffer);
	}
}

void RenderExecutor::OnGuestFlip() noexcept {
	if (m_hair_glass != nullptr) {
		m_hair_glass->OnGuestFlip();
	}
}

void RenderExecutor::ExecutePreparedDraw(uint64_t submit_id, CommandBuffer& buffer,
                                         const DrawCallInfo& draw, DrawRenderState& state,
                                         vk::PrimitiveTopology topology, const DrawEmitInfo& emit,
                                         const DrawIndexBufferSource& index_source,
	                                     bool primitive_restart_enable) {
	BufferCache::PerfTimerScope phase_timer(BufferCache::PerfTimer::DrawExecute);
	auto& ucfg = buffer.GetUserConfig();
	if (CopyDepthToColor(buffer, draw, emit, state)) {
		return;
	}
	const auto vertex_stages =
	    std::span {state.vertex_info.data(), state.programs.VertexStageCount()};
	const bool mesh_active = state.vertex_info[0].stage.program->stage == ShaderType::Mesh;
	uint32_t   mesh_groups = 0;
	if (mesh_active) {
		const auto& mesh = state.vertex_info[0].mesh;
		EXIT_NOT_IMPLEMENTED(mesh.fast_launch && (draw.IsIndexed() || primitive_restart_enable));
		static std::atomic_bool restart_warned = false;
		if (primitive_restart_enable && !restart_warned.exchange(true, std::memory_order_relaxed)) {
			std::printf("Warning: primitive restart is not implemented for mesh shaders; "
			            "continuing draw (primitive=%u indexed=%u)\n",
			            static_cast<uint32_t>(ucfg.GetPrimType()), draw.IsIndexed());
		}
		if (mesh.primitives_per_group == 0) {
			EXIT("unsupported mesh draw: primitive=%u indexed=%u restart=%u\n",
			     static_cast<uint32_t>(ucfg.GetPrimType()), draw.IsIndexed(), primitive_restart_enable);
		}
		const auto primitives = mesh.InputPrimitiveCount(draw.index_count);
		if (primitives == 0 || draw.instance_count == 0) {
			return;
		}
		mesh_groups        = (primitives - 1u) / mesh.primitives_per_group + 1u;
		const auto& limits = m_context.GetGraphics().mesh_shader_properties;
		if (mesh_groups > limits.maxMeshWorkGroupCount[0] ||
		    draw.instance_count > limits.maxMeshWorkGroupCount[1] ||
		    static_cast<uint64_t>(mesh_groups) * draw.instance_count >
		        limits.maxMeshWorkGroupTotalCount) {
			EXIT("mesh draw exceeds host workgroup limits: %ux%u\n", mesh_groups,
			     draw.instance_count);
		}
	}

	if (mesh_active && draw.IsIndexed()) {
		FrameBreakdown::Timer buffers_timer(FrameBreakdown::g_counters.dp_buffers_ns);
		FrameBreakdown::Timer vertex_index_timer(FrameBreakdown::g_counters.dp_vertex_index_ns);
		// Register the original guest indices for shader reads; PrepareGraphicsBindings
		// synchronizes registered BDA ranges before any draw commands are committed.
		(void)m_context.GetBufferCache().FindBuffer(
		    index_source.address, static_cast<uint64_t>(draw.index_count) *
		                              index_source.guest_element_size);
	}
	LogDrawPhase(draw.Name(), "PrepareBindings");
	BufferCache::PerfTimerScope section(BufferCache::PerfTimer::DrawBindPrepare);
	auto&                            bindings = m_graphics_bindings;
	std::array<PreparedBindings*, 4> descriptor_stages {};
	uint32_t                         stage_count = 0;
	{
		FrameBreakdown::Timer bindings_timer(FrameBreakdown::g_counters.dp_prof_bindings_ns);
		for (uint32_t i = 0; i < vertex_stages.size(); i++) {
			PrepareBindings(state.vertex_info[i].stage, bindings.vertex[i]);
			descriptor_stages[stage_count++] = &bindings.vertex[i];
		}
		if (state.ps_active) {
			if (!bindings.pixel) bindings.pixel.emplace();
			PrepareBindings(state.ps_input_info.stage, *bindings.pixel);
			descriptor_stages[stage_count++] = &*bindings.pixel;
			PrepareHairGlass(buffer, state);
		}
	}
	const auto stages = std::span {descriptor_stages.data(), stage_count};
	if (emit.indirect_stage != nullptr && state.vertex_info[0].stage.program->info.native_draw &&
	    emit.indirect_stage->snapshot->HasDeviceAddress()) {
		const auto dword = state.vertex_info[0].stage.program->bindings.native_draw_dword;
		const auto address = emit.indirect_stage->snapshot->BufferDeviceAddress();
		bindings.vertex[0].shader_data[dword] = static_cast<uint32_t>(address);
		bindings.vertex[0].shader_data[dword + 1] = static_cast<uint32_t>(address >> 32u);
		bindings.vertex[0].shader_data[dword + 2] = emit.indirect_stage->stride;
	}
	// Discover indirect ranges before finalizing descriptors and vertex buffer handles.
	if (emit.indirect_stage != nullptr) {
		FrameBreakdown::Timer buffers_timer(FrameBreakdown::g_counters.dp_buffers_ns);
		FrameBreakdown::Timer indirect_timer(FrameBreakdown::g_counters.dp_indirect_ns);
		auto& source = *emit.indirect_stage;
		auto& cache = m_context.GetBufferCache();
		(void)cache.FindBuffer(source.args_addr, source.ArgsSize());
		if (source.count_addr != 0) (void)cache.FindBuffer(source.count_addr, sizeof(uint32_t));
	}
	section.Stop();
	BufferCache::PerfTimerScope resolve_section(BufferCache::PerfTimer::DrawBindResolve);
	PrepareGraphicsBindings(stages, std::span {state.colors, state.color_count});
	resolve_section.Stop();
	BufferCache::PerfTimerScope vertex_section(BufferCache::PerfTimer::DrawVertex);
	PreparedVertexBuffers vertex_bindings;
	PreparedIndexBuffer   index_binding;
	if (!mesh_active) {
		FrameBreakdown::Timer buffers_timer(FrameBreakdown::g_counters.dp_buffers_ns);
		FrameBreakdown::Timer vertex_index_timer(FrameBreakdown::g_counters.dp_vertex_index_ns);
		LogDrawPhase(draw.Name(), "PrepareVertexBuffers");
		vertex_bindings = AcquireVertexBuffers(buffer, state.vertex_info[0]);
		index_binding   = PrepareIndexBuffer(buffer, index_source);
	}
	// Upstream's DrawIndirectArgs records are never produced here: indirect draws take
	// emit.indirect_stage (NativeIndirectDraw).
	EXIT_IF(emit.indirect.address != 0);
	if (draw.IsIndexed()) {
		LogDrawPhase(draw.Name(), "CreatePipeline");
	}
	if (emit.indirect_stage != nullptr) {
		FrameBreakdown::Timer buffers_timer(FrameBreakdown::g_counters.dp_buffers_ns);
		FrameBreakdown::Timer indirect_timer(FrameBreakdown::g_counters.dp_indirect_ns);
		auto& source = *emit.indirect_stage;
		auto& cache = m_context.GetBufferCache();
		const auto [args, args_offset] = cache.ObtainBuffer(source.args_addr, source.ArgsSize(), false);
		Buffer* count = nullptr;
		uint64_t count_offset = 0;
		if (source.count_addr != 0) {
			const auto obtained = cache.ObtainBuffer(source.count_addr, sizeof(uint32_t), false);
			count = obtained.first;
			count_offset = obtained.second;
		}
		const auto vk_copy = buffer.Handle();
		buffer.EndRendering();
		vk::MemoryBarrier ready {};
		ready.srcAccessMask = vk::AccessFlagBits::eMemoryWrite;
		ready.dstAccessMask = vk::AccessFlagBits::eTransferRead;
		vk_copy.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
		                        vk::PipelineStageFlagBits::eTransfer, {}, 1, &ready, 0, nullptr, 0, nullptr);
		vk::BufferCopy copy {args_offset, 0, source.ArgsSize()};
		const HostTiming timing(vk_copy, "h-args", source.count_addr != 0 ? 1 : 0, source.ArgsSize());
		vk_copy.copyBuffer(args->Handle(), source.snapshot->Handle(), 1, &copy);
		if (count != nullptr) {
			copy = vk::BufferCopy {count_offset, source.ArgsSize(), sizeof(uint32_t)};
			vk_copy.copyBuffer(count->Handle(), source.snapshot->Handle(), 1, &copy);
		} else {
			vk_copy.updateBuffer(source.snapshot->Handle(), source.ArgsSize(), sizeof(uint32_t), &source.max_count);
		}
		if (source.prep) {
			if (!m_native_indirect_prep) m_native_indirect_prep = std::make_shared<NativeIndirectPrep>(m_context.GetGraphics(), m_context.GetCommandScheduler());
			m_native_indirect_prep->Record(buffer, source);
		}
		vk::MemoryBarrier copied {};
		copied.srcAccessMask = vk::AccessFlagBits::eTransferWrite | vk::AccessFlagBits::eShaderWrite;
		copied.dstAccessMask = vk::AccessFlagBits::eIndirectCommandRead | vk::AccessFlagBits::eHostRead | vk::AccessFlagBits::eShaderRead;
		vk_copy.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer | vk::PipelineStageFlagBits::eComputeShader,
		                        vk::PipelineStageFlagBits::eDrawIndirect | vk::PipelineStageFlagBits::eHost | vk::PipelineStageFlagBits::eVertexShader,
		                        {}, 1, &copied, 0, nullptr, 0, nullptr);
	}
	vertex_section.Stop();
	// Upstream PR 2224: bind the shader buffers only after the draw inputs. The vertex, index and
	// indirect argument lookups can join cache buffers, which retires the buffers RebindBuffers had
	// just picked, and the draw then wrote its storage buffers through the old handles.
	// Discovery can read back PS5 metadata and submit the scheduler. Reserve draw buffers only
	// after image identities are final; attachment layout transitions follow buffer alias copies.
	{
		BufferCache::PerfTimerScope rebind_section(BufferCache::PerfTimer::DrawBindResolve);
		FrameBreakdown::Timer buffers_timer(FrameBreakdown::g_counters.dp_buffers_ns);
		FrameBreakdown::Timer rebind_timer(FrameBreakdown::g_counters.dp_rebind_ns);
		for (auto* stage: stages) {
			RebindBuffers(*stage);
		}
	}
	BufferCache::PerfTimerScope pipeline_section(BufferCache::PerfTimer::DrawPipeline);
	// Pipeline bucket: paused around CommitBindings (its own bucket) and stopped after the draw.
	std::optional<FrameBreakdown::Timer> pipeline_timer;
	pipeline_timer.emplace(FrameBreakdown::g_counters.dp_pipeline_ns);
	FrameBreakdown::Timer pipefetch_timer(FrameBreakdown::g_counters.dp_prof_pipefetch_ns);
	auto& pipeline = m_context.GetPipelineCache().GetGraphicsPipeline(
	    std::span {state.colors, state.color_count}, *state.depth, vertex_stages, buffer,
	    state.ps_active ? &state.ps_input_info : nullptr, topology, primitive_restart_enable,
	    state.programs);
	pipefetch_timer.Stop();
	pipeline_section.Stop();
	BufferCache::PerfTimerScope attachments_section(BufferCache::PerfTimer::DrawAttachments);
	vk::ImageAspectFlags feedback_aspects;
	FrameBreakdown::Timer targets_timer(FrameBreakdown::g_pl.targets_ns, FrameBreakdown::Verbose());
	FrameBreakdown::Timer attach_timer(FrameBreakdown::g_counters.dp_prof_attach_ns);
	DepthMerge::Key depth_key {};
	const bool consider_depth =
	    DepthMerge::Enabled() && state.ps_active && state.ps_input_info.stage &&
	    vertex_stages.size() == 1 && state.vertex_info[0].stage && !mesh_active &&
	    state.depth->image_id && state.color_count == 1 && state.colors[0].target_slot == 0 &&
	    state.colors[0].desc.info.pixel_format == vk::Format::eB10G11R11UfloatPack32 &&
	    DepthMerge::Pair(state.vertex_info[0].stage.program->shader_hash,
	                     state.ps_input_info.stage.program->shader_hash) &&
	    !FrameDump::Active();
	const auto rendering =
	    AcquireRenderTargets(buffer, state.colors, state.color_count, *state.depth, feedback_aspects,
	                         stages, consider_depth ? &depth_key : nullptr);
	attach_timer.Stop();
	attachments_section.Stop();
	BufferCache::PerfTimerScope commit_section(BufferCache::PerfTimer::DrawCommit);
	targets_timer.Stop();

	// Resource preparation above may synchronously finish and restart the scheduler. From this
	// point onward, every operation targets the current command buffer and cannot touch guest
	// memory.
	auto vk_buffer = buffer.Handle();
	g_work_epoch.fetch_add(1, std::memory_order_relaxed);
	SetDrawDebugPhase(buffer, submit_id, draw, draw.IsIndexed() ? 0x100u : 0x200u);
	if (!mesh_active) {
		FrameBreakdown::Timer vcommit_timer(FrameBreakdown::g_pl.vcommit_ns, FrameBreakdown::Verbose());
		CommitVertexBuffers(vk_buffer, vertex_bindings);
	}
	if (state.ps_active && !draw.IsIndexed()) {
		SetDrawDebugPhase(buffer, submit_id, draw, 0x300u);
	}
	pipeline_timer.reset();
	{
		FrameBreakdown::Timer descriptors_timer(FrameBreakdown::g_counters.dp_descriptors_ns);
		CommitBindings(buffer, vk::PipelineBindPoint::eGraphics, pipeline, stages);
	}
	pipeline_timer.emplace(FrameBreakdown::g_counters.dp_pipeline_ns);
	std::optional<FrameBreakdown::Timer> vcommit2_timer;
	vcommit2_timer.emplace(FrameBreakdown::g_pl.vcommit_ns, FrameBreakdown::Verbose());
	if (mesh_active) {
		FrameBreakdown::Timer constants_timer(FrameBreakdown::g_counters.dp_prof_constants_ns);
		const uint32_t draw_data[] {
		    draw.index_count,
		    draw.IsIndexed() ? static_cast<uint32_t>(emit.vertex_offset) : emit.first_vertex,
		    emit.first_instance, index_source.guest_element_size,
		    static_cast<uint32_t>(index_source.address),
		    static_cast<uint32_t>(index_source.address >> 32u)};
		static_assert(std::size(draw_data) == ShaderRecompiler::IR::PushData::MeshDrawDwordCount);
		InvalidateRedundantBinds();
		vk_buffer.pushConstants(pipeline.pipeline_layout,
		                        vk::ShaderStageFlagBits::eMeshEXT |
		                            vk::ShaderStageFlagBits::eFragment,
		                        0, sizeof(draw_data), draw_data);
	} else {
		CommitIndexBuffer(vk_buffer, index_binding);
	}
	vcommit2_timer.reset();
	using ShaderRecompiler::IR::PushData;
	FrameBreakdown::Timer constants_timer(FrameBreakdown::g_counters.dp_prof_constants_ns);
	const auto draw_stages =
	    vk::ShaderStageFlagBits::eFragment |
	    (mesh_active ? vk::ShaderStageFlagBits::eMeshEXT : vk::ShaderStageFlagBits::eVertex);
	const auto draw_dwords =
	    PushData::GraphicsDrawDwords(mesh_active, state.ps_input_info.object_primitive_id);
	if (draw_dwords != 0) {
		std::array<uint32_t, PushData::MeshDrawDwordCount> draw_data {};
		if (mesh_active) {
			draw_data = {draw.index_count,
			             static_cast<uint32_t>(emit.vertex_offset),
			             emit.first_instance,
			             index_source.guest_element_size,
			             static_cast<uint32_t>(index_source.address),
			             static_cast<uint32_t>(index_source.address >> 32u)};
		} else {
			draw_data[0] = buffer.GetUserConfig().GetObjectId();
		}
		vk_buffer.pushConstants(pipeline.pipeline_layout, draw_stages, 0,
		                        draw_dwords * sizeof(uint32_t), draw_data.data());
	}
	if (const auto planes = vertex_stages.back().user_clip_planes; planes != 0) {
		vk_buffer.pushConstants(pipeline.pipeline_layout, draw_stages,
		                        PushData::UserClipPlaneDword * sizeof(uint32_t),
		                        std::bit_width(planes) * 4u * sizeof(uint32_t),
		                        buffer.GetRegisters().GetUserClipPlanes().data());
	}
	constants_timer.Stop();


	// KYTY_PIPELINE_MEMO. The pipeline bound by this path is remembered together with the recording it was bound
	// in: (VkCommandBuffer, scheduler tick, graphics epoch). The tick advances on every submit, so a recycled
	// VkCommandBuffer handle never matches; every other graphics bind in the renderer (blit helper) bumps
	// g_graphics_pipeline_epoch. While the same pipeline is still the bound one, binding it again is a no-op.
	static GfxBindState gfx_bound;
	const bool pipeline_memo = Common::RuntimeFlags::CurrentBit(Common::RuntimeFlags::kBitPipelineMemo);
	const uint64_t gfx_tick  = m_context.GetCommandScheduler().CurrentTick();
	const uint64_t gfx_epoch = g_graphics_pipeline_epoch.load(std::memory_order_relaxed);
	const bool same_bound = gfx_bound.cmd == vk_buffer.Key() && gfx_bound.tick == gfx_tick &&
	                        gfx_bound.epoch == gfx_epoch && gfx_bound.pipeline == pipeline.pipeline &&
	                        pipeline.pipeline != vk::Pipeline {};
	// The blit helper sets viewport and scissor directly and bumps the epoch; the tracked
	// dynamic state no longer mirrors the command buffer after it.
	const bool foreign_state = gfx_bound.epoch != gfx_epoch;
	gfx_bound.cmd      = vk_buffer.Key();
	gfx_bound.tick     = gfx_tick;
	gfx_bound.epoch    = gfx_epoch;
	gfx_bound.pipeline = pipeline.pipeline;
	if (same_bound) {
		FrameBreakdown::VAdd(FrameBreakdown::g_pl.bind_same);
	}

	{
		FrameBreakdown::Timer dyn_timer(FrameBreakdown::g_pl.dyn_ns, FrameBreakdown::Verbose());
		FrameBreakdown::Timer prof_dyn_timer(FrameBreakdown::g_counters.dp_prof_dynstate_ns);
		auto& dynamic_state = m_context.GetCommandScheduler().GetDynamicState();
		if (foreign_state) {
			dynamic_state.Invalidate();
		}
		UpdateGraphicsDynamicState(buffer, dynamic_state, vertex_stages.back(), *state.depth,
		                           rendering);
		dynamic_state.SetAttachmentFeedbackLoopAspects(feedback_aspects);
		dynamic_state.Commit(m_context.GetGraphics(), vk_buffer);
	}

	commit_section.Stop();
	BufferCache::PerfTimerScope record_section(BufferCache::PerfTimer::DrawRecord);
	vk::PipelineStageFlags shader_write_stages = {};
	for (const auto& stage: vertex_stages) {
		if (HasShaderBufferWrites(stage.stage)) {
			shader_write_stages |= ShaderPipelineStages(NativeShaderStage(stage.logical_stage));
		}
	}
	if (state.ps_active && HasShaderBufferWrites(state.ps_input_info.stage)) {
		shader_write_stages |= vk::PipelineStageFlagBits::eFragmentShader;
	}
	if (shader_write_stages) {
		// As for dispatches, buffer writes wait for earlier accesses to the memory.
		m_context.GetCommandScheduler().EndRendering();
		ShaderWriteHazardBarrier(vk_buffer, shader_write_stages);
	}
	RecordHairGlass(buffer);

	LogDrawPhase(draw.Name(), "BeginRendering");
	if (!draw.IsIndexed()) {
		SetDrawDebugPhase(buffer, submit_id, draw, 0x400u);
	}
	{
		FrameBreakdown::Timer begin_timer(FrameBreakdown::g_pl.begin_ns, FrameBreakdown::Verbose());
		m_context.GetCommandScheduler().BeginRendering(rendering);
	}
	if (same_bound && pipeline_memo) {
		FrameBreakdown::VAdd(FrameBreakdown::g_pl.binds_skipped);
	} else {
		FrameBreakdown::Timer bind_timer(FrameBreakdown::g_pl.bind_ns, FrameBreakdown::Verbose());
		FrameBreakdown::VAdd(FrameBreakdown::g_pl.binds);
		vk_buffer.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline.pipeline);
	}
	std::optional<FrameBreakdown::Timer> emit_timer;
	emit_timer.emplace(FrameBreakdown::g_pl.emit_ns, FrameBreakdown::Verbose());
	if (!draw.IsIndexed()) {
		SetDrawDebugPhase(buffer, submit_id, draw, 0x500u);
	}
	const uint64_t crumb_vs = vertex_stages.empty() || !state.vertex_info[0].stage
	                              ? 0
	                              : state.vertex_info[0].stage.program->shader_hash;
	const uint64_t crumb_ps =
	    state.ps_active && state.ps_input_info.stage ? state.ps_input_info.stage.program->shader_hash
	                                                 : 0;
	const uint64_t crumb_info = (static_cast<uint64_t>(draw.index_count) << 32u) |
	                            draw.instance_count;
	// KYTY_IDLE_TRACE side-file info: first colour target (format << 32 | width << 16 | height).
	uint64_t crumb_aux = 0;
	if (state.color_count != 0) {
		const auto& rt0 = state.colors[0];
		const auto  ext = rt0.Extent();
		crumb_aux = (static_cast<uint64_t>(rt0.desc.info.pixel_format) << 32u) |
		            (static_cast<uint64_t>(ext.width & 0xffffu) << 16u) | (ext.height & 0xffffu);
	}
	DbgLogSmallTextureDraw(state.ps_active ? &*bindings.pixel : nullptr, state, draw, crumb_vs,
	                       crumb_ps);
	// DLSS frame generation's camera (KYTY_DLSSG_CAMERA_SCAN=1, frameGen.h): the vertex shader's buffers.
	if (static const bool camera_scan = FrameGen::CameraScanEnabled(); camera_scan && crumb_vs != 0) {
		const auto& sources = bindings.vertex[0].buffer_sources;
		for (size_t slot = 0; slot < sources.size(); slot++) {
			FrameGen::CameraScanBuffer(crumb_vs, static_cast<uint32_t>(slot), sources[slot].address,
			                           sources[slot].size);
		}
	}
	// Debugging: KYTY_DBG_SKIP_PS=<hex hash>[,<hex hash>...] skips matching pixel shaders.
	static const std::vector<uint64_t> skip_ps = [] {
		std::vector<uint64_t> list;
		const char* value = std::getenv("KYTY_DBG_SKIP_PS");
		while (value != nullptr && *value != '\0') {
			char* end = nullptr;
			const auto hash = std::strtoull(value, &end, 16);
			if (end == value) break;
			if (hash != 0) list.push_back(hash);
			value = *end == ',' ? end + 1 : end;
		}
		return list;
	}();
	const auto skipped_shader = std::find(skip_ps.begin(), skip_ps.end(), crumb_ps);
	const bool skip_draw = skipped_shader != skip_ps.end();
	if (skip_draw) {
		static std::vector<std::atomic<uint32_t>> skipped(skip_ps.size());
		if (skipped[static_cast<size_t>(skipped_shader - skip_ps.begin())].fetch_add(1) < 8) {
			std::printf("NHL26DBG: skipping draw VS 0x%016llx PS 0x%016llx count=%u instances=%u "
			            "indexed=%d mesh=%d\n",
			            static_cast<unsigned long long>(crumb_vs),
			            static_cast<unsigned long long>(crumb_ps), draw.index_count,
			            draw.instance_count, static_cast<int>(draw.IsIndexed()),
			            static_cast<int>(mesh_active));
			std::fflush(stdout);
		}
	} else {
		if (depth_key && !shader_write_stages) {
			buffer.depth_gate.last = depth_key;
		}
		const auto crumb =
		    BreadcrumbBegin(m_context.GetGraphics(), vk_buffer, mesh_active ? "draw-mesh" : "draw",
		                    crumb_vs, crumb_ps, crumb_info, crumb_aux);
		if (mesh_active) {
			vk_buffer.drawMeshTasksEXT(mesh_groups, draw.instance_count, 1);
		} else {
			if (emit.indirect_stage != nullptr) {
				const auto& source = *emit.indirect_stage;
				if (source.indexed && source.count_addr != 0) {
					vk_buffer.drawIndexedIndirectCount(source.snapshot->Handle(), 0, source.snapshot->Handle(), source.ArgsSize(), source.max_count, source.stride);
				} else if (source.indexed) {
					vk_buffer.drawIndexedIndirect(source.snapshot->Handle(), 0, source.max_count, source.stride);
				} else if (source.count_addr != 0) {
					vk_buffer.drawIndirectCount(source.snapshot->Handle(), 0, source.snapshot->Handle(), source.ArgsSize(), source.max_count, source.stride);
				} else {
					vk_buffer.drawIndirect(source.snapshot->Handle(), 0, source.max_count, source.stride);
				}
			} else {
				EmitDrawPrimitives(ucfg, vk_buffer, draw, emit);
			}
		}
		BreadcrumbEnd(m_context.GetGraphics(), vk_buffer, crumb);
		FrameBreakdown::DrawEmitted();
	}
	emit_timer.reset();
	pipeline_timer.reset();

	if (FrameDump::TraceEnabled()) {
		for (uint32_t i = 0; i < state.color_count && i < RENDER_COLOR_ATTACHMENTS_MAX; i++) {
			const auto& d = state.colors[i].desc.info.data;
			FrameDump::TraceWrite("draw-rt", d.address, d.address + d.size, "draw", crumb_ps);
		}
	}
	if (FrameDump::Active()) {
		FrameDump::TargetRef color_refs[RENDER_COLOR_ATTACHMENTS_MAX];
		for (uint32_t i = 0; i < state.color_count && i < RENDER_COLOR_ATTACHMENTS_MAX; i++) {
			const auto& c = state.colors[i];
			auto&       r = color_refs[i];
			r.view      = rendering.color_attachments[c.target_slot].image_view;
			r.layout    = rendering.color_attachments[c.target_slot].image_layout;
			r.image_id  = c.image_id;
			r.slot      = c.target_slot;
			r.desc      = &c.desc;
			r.mip       = c.guest_mip_level;
			r.layer     = c.guest_array_layer;
			r.extent    = c.Extent();
		}
		FrameDump::TargetRef depth_ref;
		if (state.depth->image_id) {
			depth_ref.view     = rendering.depth_stencil_attachment.image_view;
			depth_ref.layout   = rendering.depth_stencil_attachment.image_layout;
			depth_ref.image_id = state.depth->image_id;
			depth_ref.desc     = &state.depth->desc;
		}
		FrameDump::DrawLog log;
		log.vs_hash       = crumb_vs;
		log.ps_hash       = crumb_ps;
		log.count         = draw.index_count;
		log.instances     = draw.instance_count;
		log.indexed       = draw.IsIndexed();
		log.mesh          = mesh_active;
		log.indirect      = emit.indirect_stage != nullptr;
		log.ps_active     = state.ps_active;
		log.depth_test    = state.depth->depth_test_enable;
		log.depth_write   = state.depth->depth_write_enable;
		log.depth_compare = state.depth->depth_compare_op;
		log.colors        = std::span<const FrameDump::TargetRef>(
            color_refs, std::min<uint32_t>(state.color_count, RENDER_COLOR_ATTACHMENTS_MAX));
		log.depth         = state.depth->image_id ? &depth_ref : nullptr;
		for (uint32_t i = 0; i < vertex_stages.size() && i < 3; i++) {
			log.vs_images[i] = &bindings.vertex[i].images;
		}
		log.ps_images = state.ps_active && bindings.pixel ? &bindings.pixel->images : nullptr;
		log.ps_bindings = state.ps_active && bindings.pixel ? &*bindings.pixel : nullptr;
		log.skipped = skip_draw;
		if (emit.indirect_stage != nullptr) {
			log.indirect_snapshot = emit.indirect_stage->snapshot;
			log.indirect_args_size = emit.indirect_stage->ArgsSize();
			log.indirect_guest_addr = emit.indirect_stage->args_addr;
			log.indirect_stride = emit.indirect_stage->stride;
			log.indirect_max_count = emit.indirect_stage->max_count;
		}
		const auto& regs = buffer.GetRegisters();
		const auto& dc = regs.GetDepthControl();
		log.state_text = fmt::format("    guest_state: rt_mask=0x{:08x} shader_mask=0x{:08x} stencil={} front_func={} back_func={}\n",
		    regs.GetRenderTargetMask(), regs.GetShaderRegisters().m_cbShaderMask,
		    dc.stencil_enable, dc.stencilfunc, dc.stencilfunc_bf);
		for (uint32_t i = 0; i < state.color_count; ++i) {
			const auto slot = state.colors[i].target_slot;
			const auto& blend = regs.GetBlendControl(slot);
			log.state_text += fmt::format("    blend[{}]: enable={} color_src={} color_dst={} color_op={} separate_alpha={} alpha_src={} alpha_dst={} alpha_op={} export_mode={}\n",
			    slot, blend.enable, blend.color_srcblend, blend.color_destblend, blend.color_comb_fcn,
			    blend.separate_alpha_blend, blend.alpha_srcblend, blend.alpha_destblend,
			    blend.alpha_comb_fcn, state.ps_input_info.target_output_mode[slot]);
		}
		const auto& viewport = regs.GetScreenViewport();
		for (uint32_t i = 0; i < std::size(viewport.viewports); ++i) {
			const auto& v = viewport.viewports[i];
			const auto sc = calc_final_scissor(viewport, regs.GetScanModeControl(),
			    vk::Extent2D {rendering.width, rendering.height}, i);
			log.state_text += fmt::format("    viewport[{}]: x={} y={} w={} h={} scissor=({},{})-({},{})\n",
			    i, v.xoffset-v.xscale, v.yoffset-v.yscale, 2*v.xscale, 2*v.yscale,
			    sc.left, sc.top, sc.right, sc.bottom);
		}
		FrameDump::OnDraw(m_context, log);
	}
	m_context.GetTextureCache().FlushStorageShadows();
	Common::DebugCounters::Add(Common::DebugCounters::Counter::Draws);
	Common::DebugCounters::Add(Common::DebugCounters::Counter::DrawInstances, draw.instance_count);


	if (!draw.IsIndexed()) {
		SetDrawDebugPhase(buffer, submit_id, draw, 0x600u);
	}
	BufferCache::PerfCount(BufferCache::PerfEvent::Draw);
	NoteShaderWork();
	if (shader_write_stages) {
		m_context.GetCommandScheduler().EndRendering();
		ShaderWriteBarrier(vk_buffer, shader_write_stages);
	}
	LogDrawPhase(draw.Name(), "DrawComplete");
	if (!draw.IsIndexed()) {
		SetDrawDebugPhase(buffer, submit_id, draw, 0x700u);
	}
}

// DIAGNOSTIC (KYTY_DBG_ZERO_INSTANCE): a draw dropped by the zero index/vertex or instance
// count check, with the instance source and the depth/colour target registers it would use.
static void LogZeroInstanceDraw(const char* kind, uint64_t submit_id, CommandBuffer& buffer,
                                uint32_t count, uint32_t instance_count, uint8_t instance_source,
                                uint64_t instance_args_addr) {
	if (!InstanceZeroDiag::Enabled() || !InstanceZeroDiag::TakeLine()) {
		return;
	}
	const auto& regs       = buffer.GetRegisters();
	const auto& depth_rt   = regs.GetDepthRenderTarget();
	const auto& depth_size = regs.GetDepthDepthSizeXY();
	const auto& dc         = regs.GetDepthControl();
	const uint64_t depth   = depth_rt.z_write_base_addr != 0 ? depth_rt.z_write_base_addr
	                                                         : depth_rt.z_read_base_addr;
	const uint64_t rt0     = regs.GetRenderTarget(0).base.addr;
	const char*    src     = instance_source == InstanceZeroDiag::kSourcePending   ? "pending"
	                         : instance_source == InstanceZeroDiag::kSourcePersist ? "persist"
	                                                                               : "explicit";
	std::printf("NHL27INST: %s #%llu count=%u instances=%u src=%s args=0x%llx depth=0x%llx "
	            "%ux%u zwrite=%d ztest=%d zfunc=%u rt0=0x%llx\n",
	            kind, static_cast<unsigned long long>(submit_id), count, instance_count, src,
	            static_cast<unsigned long long>(instance_args_addr),
	            static_cast<unsigned long long>(depth), depth_size.x_max + 1u,
	            depth_size.y_max + 1u, dc.z_write_enable ? 1 : 0, dc.z_enable ? 1 : 0,
	            static_cast<unsigned>(dc.zfunc), static_cast<unsigned long long>(rt0));
}

namespace {
// KYTY_DBG_DRAW_COST=1: CPU time of RenderExecutor::DrawIndex per shader pair (program addresses),
// printed every 5 s as NHL27DRAWCOST lines (top 16 by total time), and per render target as NHL27DRAWPASS lines:
// shaders = draws with the shaders of the draw before, mesh = those that draw the same indices again.
struct DrawCostScope {
	static bool Enabled() {
		static const bool enabled = std::getenv("KYTY_DBG_DRAW_COST") != nullptr;
		return enabled;
	}
	struct Entry {
		uint64_t ns = 0, count = 0, vs = 0, ps = 0;
	};
	static std::unordered_map<uint64_t, Entry>& Table() {
		static std::unordered_map<uint64_t, Entry> table;
		return table;
	}
	struct Pass {
		uint64_t ns = 0, count = 0, shaders = 0, mesh = 0, indices = 0, few_indices = 0, instanced = 0, runs = 0;
		uint64_t color = 0, depth = 0;
		uint32_t width = 0, height = 0;
		bool     z_write = false;
	};
	static std::unordered_map<uint64_t, Pass>& Passes() {
		static std::unordered_map<uint64_t, Pass> table;
		return table;
	}
	void SetPass(const HW::Context& hw, uint64_t index_addr, uint32_t index_count, uint32_t instances) {
		static uint64_t last_pass = 0, last_vs = 0, last_ps = 0, last_index = 0;
		const auto&     z     = hw.GetDepthRenderTarget();
		const uint64_t  depth = z.z_write_base_addr != 0 ? z.z_write_base_addr : z.z_read_base_addr;
		const uint64_t  color = hw.GetRenderTargetMask() != 0 ? hw.GetRenderTarget(0).base.addr : 0;
		pass                  = color * 0x9E3779B97F4A7C15ull ^ depth ^ (hw.GetDepthControl().z_write_enable ? 1u : 0u);
		auto& e               = Passes()[pass];
		e.color               = color;
		e.depth               = depth;
		e.width               = hw.GetDepthDepthSizeXY().x_max + 1u;
		e.height              = hw.GetDepthDepthSizeXY().y_max + 1u;
		e.z_write             = hw.GetDepthControl().z_write_enable;
		const bool same       = pass == last_pass && vs == last_vs && ps == last_ps;
		e.shaders += same ? 1 : 0;
		e.mesh += same && index_addr == last_index ? 1 : 0;
		e.runs += pass == last_pass ? 0 : 1;
		e.indices += static_cast<uint64_t>(index_count) * std::max(instances, 1u);
		e.few_indices += index_count <= 96 ? 1 : 0;
		e.instanced += instances > 1 ? 1 : 0;
		last_pass  = pass;
		last_vs    = vs;
		last_ps    = ps;
		last_index = index_addr;
	}
	static void PrintPasses() {
		std::vector<Pass> rows;
		for (const auto& [key, entry]: Passes()) {
			rows.push_back(entry);
		}
		std::sort(rows.begin(), rows.end(), [](const Pass& x, const Pass& y) { return x.ns > y.ns; });
		for (size_t i = 0; i < rows.size() && i < 24; ++i) {
			const auto& r = rows[i];
			std::printf("NHL27DRAWPASS: %7.1f ms n=%llu runs=%llu shaders=%llu mesh=%llu small=%llu instanced=%llu "
			            "indices=%llu color=0x%llx depth=0x%llx %ux%u zwrite=%d\n",
			            static_cast<double>(r.ns) / 1e6, static_cast<unsigned long long>(r.count),
			            static_cast<unsigned long long>(r.runs), static_cast<unsigned long long>(r.shaders),
			            static_cast<unsigned long long>(r.mesh), static_cast<unsigned long long>(r.few_indices),
			            static_cast<unsigned long long>(r.instanced), static_cast<unsigned long long>(r.indices),
			            static_cast<unsigned long long>(r.color), static_cast<unsigned long long>(r.depth), r.width,
			            r.height, r.z_write ? 1 : 0);
		}
		Passes().clear();
	}
	uint64_t                              vs = 0, ps = 0, pass = 0;
	std::chrono::steady_clock::time_point start;
	DrawCostScope(uint64_t vs_addr, uint64_t ps_addr): vs(vs_addr), ps(ps_addr), start(std::chrono::steady_clock::now()) {}
	~DrawCostScope() {
		const auto now = std::chrono::steady_clock::now();
		auto&      e   = Table()[vs * 0x9E3779B97F4A7C15ull ^ ps];
		e.ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - start).count());
		e.count++;
		e.vs = vs;
		e.ps = ps;
		auto& p = Passes()[pass];
		p.ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - start).count());
		p.count++;
		static auto last = now;
		if (now - last < std::chrono::seconds(5)) return;
		last = now;
		std::vector<Entry> rows;
		uint64_t           total = 0, draws = 0;
		for (const auto& [key, entry]: Table()) {
			rows.push_back(entry);
			total += entry.ns;
			draws += entry.count;
		}
		std::sort(rows.begin(), rows.end(), [](const Entry& x, const Entry& y) { return x.ns > y.ns; });
		std::printf("NHL27DRAWCOST: ---- total=%.1f ms draws=%llu pairs=%zu\n", static_cast<double>(total) / 1e6,
		            static_cast<unsigned long long>(draws), rows.size());
		for (size_t i = 0; i < rows.size() && i < 16; ++i) {
			std::printf("NHL27DRAWCOST: %7.1f ms %5.1f%% n=%7llu avg=%6.2f us vs=0x%llx ps=0x%llx\n",
			            static_cast<double>(rows[i].ns) / 1e6, 100.0 * static_cast<double>(rows[i].ns) / std::max<double>(1.0, static_cast<double>(total)),
			            static_cast<unsigned long long>(rows[i].count),
			            static_cast<double>(rows[i].ns) / 1e3 / static_cast<double>(std::max<uint64_t>(1, rows[i].count)),
			            static_cast<unsigned long long>(rows[i].vs), static_cast<unsigned long long>(rows[i].ps));
		}
		PrintPasses();
		std::fflush(stdout);
		Table().clear();
	}
};
} // namespace

// Vulkan offsets for a prepared draw, or nullopt when its indirect records need CPU counts, as
// mesh and quad-list draws do. Indirect records carry their own offsets.
static std::optional<DrawEmitInfo> ResolveDrawEmit(const HW::UserConfig&        ucfg,
                                                   const ShaderVertexInputInfo& vs,
                                                   DrawOffsetSource             source,
                                                   int32_t                      first_vertex,
                                                   uint32_t                     first_instance,
                                                   const DrawIndirectArgs&      indirect) {
	if (indirect.address != 0) {
		if (vs.stage.program->stage == ShaderType::Mesh ||
		    ucfg.GetPrimType() == Prospero::PrimitiveType::kQuadListLegacy) {
			return std::nullopt;
		}
		return DrawEmitInfo {.indirect = indirect};
	}
	if (source == DrawOffsetSource::IndirectArgs) {
		// Native fetches consume the patched SGPRs; rewritten fetches need Vulkan offsets.
		return vs.fetch_embedded
		           ? DrawEmitInfo {.vertex_offset = first_vertex, .first_instance = first_instance}
		           : DrawEmitInfo {};
	}
	const auto [vertex_offset, instance_offset] = ResolveDrawOffsets(ucfg.GetIndexOffset(), vs);
	return DrawEmitInfo {.vertex_offset = vertex_offset + first_vertex,
	                     .first_instance = instance_offset};
}

bool RenderExecutor::DrawIndex(uint64_t submit_id, CommandBuffer& buffer,

                               const DrawIndexArgs& args) {
	KYTY_PROFILER_FUNCTION();
	std::optional<DrawCostScope> draw_cost;
	if (DrawCostScope::Enabled()) {
		const auto& vs_info = buffer.GetShaders().GetVs();
		draw_cost.emplace(vs_info.gs_regs.data_addr != 0 ? vs_info.gs_regs.data_addr : vs_info.es_regs.data_addr,
		                  buffer.GetShaders().GetPs().ps_regs.data_addr);
		draw_cost->SetPass(buffer.GetRegisters(), reinterpret_cast<uint64_t>(args.index_addr), args.index_count,
		                   args.instance_count);
	}

	EXIT_IF(buffer.IsInvalid());
	EXIT_IF(args.offset_source == DrawOffsetSource::DrawState && args.first_instance != 0);
	m_context.GetCommandScheduler().PopPendingOperations(false);
	auto& ucfg   = buffer.GetUserConfig();
	auto& sh_ctx = buffer.GetShaders();

	buffer.SetDebugInfo(static_cast<uint32_t>(CommandBufferDebugOp::DrawIndex), submit_id,
	                    args.index_count, 0, 1, args.instance_count,
	                    reinterpret_cast<uint64_t>(args.index_addr));

	Common::LockGuard lock(m_context.GetMutex());
	if (args.index_count == 0 || (args.instance_count == 0 && args.indirect.address == 0)) {
		LogZeroInstanceDraw("index", submit_id, buffer, args.index_count, args.instance_count,
		                    args.instance_source, args.instance_args_addr);
		return true;
	}

	if (ConsumeMetadataColorOperation(buffer, args.render_target_slice_offset) ||
	    DepthStencilCopy(buffer) ||
	    ResolveColorTargets(buffer, args.render_target_slice_offset)) {
		InvalidateRenderTargetMemo();
		ResetBindings();
		return true;
	}

	if (!DrawHasValidVertexShader(sh_ctx)) {
		return true;
	}

	if (graphics_debug_dump_enabled()) {
		LOGF("GraphicsRenderDrawIndex():Shader:\n");
		uc_print("GraphicsRenderDrawIndex():UserConfig:", ucfg);
		hw_print(buffer);

		LOGF("GraphicsRenderDrawIndex():Parameters:\n"
		     "\t index_type_and_size = 0x%08" PRIx32 "\n"
		     "\t index_count         = 0x%08" PRIx32 "\n"
		     "\t index_addr          = 0x%016" PRIx64 "\n"
		     "\t instance_count      = 0x%08" PRIx32 "\n"
		     "\t base_vertex         = 0x%08" PRIx32 "\n"
		     "\t first_instance      = 0x%08" PRIx32 "\n",
		     args.index_type_and_size, args.index_count,
		     reinterpret_cast<uint64_t>(args.index_addr), args.instance_count,
		     static_cast<uint32_t>(args.base_vertex), args.first_instance);
	}

	uc_check(ucfg);

	// A pure check of the context registers: once per register snapshot.
	if (m_context_id == 0 || m_context_id != m_checked_context_id ||
	    graphics_debug_dump_enabled()) {
		hw_check(buffer);
		m_checked_context_id = m_context_id;
	}

	vk::PrimitiveTopology topology = vk::PrimitiveTopology::ePointList;
	if (!GetDrawTopology(ucfg, topology)) {
		return true;
	}

	DrawIndexBufferSource index_source {};
	index_source.address = reinterpret_cast<uint64_t>(args.index_addr);
	switch (static_cast<Prospero::IndexType>(args.index_type_and_size)) {
		case Prospero::IndexType::kIndex16:
			index_source.type               = vk::IndexType::eUint16;
			index_source.guest_element_size = 2;
			break;
		case Prospero::IndexType::kIndex32:
			index_source.type               = vk::IndexType::eUint32;
			index_source.guest_element_size = 4;
			break;
		case Prospero::IndexType::kIndex8:
			index_source.guest_element_size = 1;
			break;
		default: EXIT("unknown index_type_and_size: %u\n", args.index_type_and_size);
	}
	index_source.size = static_cast<uint64_t>(args.index_count) * index_source.guest_element_size;
	const bool primitive_restart = ResolvePrimitiveRestart(buffer, index_source);

	std::vector<uint16_t> expanded_indices;
	if (index_source.guest_element_size == 1) {
		EXIT_NOT_IMPLEMENTED(args.index_addr == nullptr);
		const auto* src = static_cast<const uint8_t*>(args.index_addr);
		expanded_indices.resize(args.index_count);
		for (uint32_t i = 0; i < args.index_count; i++) {
			expanded_indices[i] = primitive_restart && src[i] == 0xffu ? 0xffffu : src[i];
		}
		index_source.host_data = expanded_indices.data();
		index_source.size      = expanded_indices.size() * sizeof(uint16_t);
	}

	const DrawCallInfo draw {CommandBufferDebugOp::DrawIndex, args.index_count,
	                        args.instance_count, args.first_instance};
	bool               shaders_resolved = false;
	auto& state = AcquireDrawRenderState(ucfg.GetPrimType() == Prospero::PrimitiveType::kPatch,
	                                     shaders_resolved);
	if (!PrepareDrawRenderState(buffer, shaders_resolved, draw, args.render_target_slice_offset,
	                            state)) {
		ResetBindings();
		return true;
	}

	LogDrawStateIfNeeded(buffer, draw, state, args.index_type_and_size,
	                     args.index_addr);
	const auto emit = ResolveDrawEmit(ucfg, state.vertex_info[0], args.offset_source,
	                                  args.base_vertex, args.first_instance, args.indirect);
	if (emit) {
		ExecutePreparedDraw(submit_id, buffer, draw, state, topology, *emit, index_source,
		                    primitive_restart);
	}
	ResetBindings();
	return emit.has_value();
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
bool RenderExecutor::DrawAuto(uint64_t submit_id, CommandBuffer& buffer, const DrawAutoArgs& args) {
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(buffer.IsInvalid());
	EXIT_IF(args.offset_source == DrawOffsetSource::DrawState && args.first_instance != 0);
	m_context.GetCommandScheduler().PopPendingOperations(false);
	auto& ucfg   = buffer.GetUserConfig();
	auto& sh_ctx = buffer.GetShaders();

	buffer.SetDebugInfo(static_cast<uint32_t>(CommandBufferDebugOp::DrawIndexAuto), submit_id,
	                    args.vertex_count, 0, args.first_vertex, args.instance_count,
	                    args.first_instance);

	Common::LockGuard lock(m_context.GetMutex());
	if (args.indirect.address == 0 && (args.vertex_count == 0 || args.instance_count == 0)) {
		LogZeroInstanceDraw("auto", submit_id, buffer, args.vertex_count, args.instance_count,
		                    args.instance_source, args.instance_args_addr);
		return true;
	}

	if (ConsumeMetadataColorOperation(buffer, args.render_target_slice_offset) ||
	    DepthStencilCopy(buffer) ||
	    ResolveColorTargets(buffer, args.render_target_slice_offset)) {
		InvalidateRenderTargetMemo();
		ResetBindings();
		return true;
	}

	if (!DrawHasValidVertexShader(sh_ctx)) {
		return true;
	}

	if (graphics_debug_dump_enabled()) {
		LOGF("GraphicsRenderDrawIndexAuto():Shader:\n");
		uc_print("GraphicsRenderDrawIndexAuto():UserConfig:", ucfg);
		hw_print(buffer);

		LOGF("GraphicsRenderDrawIndexAuto():Parameters:\n"
		     "\t vertex_count        = 0x%08" PRIx32 "\n"
		     "\t instance_count      = 0x%08" PRIx32 "\n"
		     "\t first_vertex        = 0x%08" PRIx32 "\n"
		     "\t first_instance      = 0x%08" PRIx32 "\n",
		     args.vertex_count, args.instance_count, args.first_vertex, args.first_instance);
	}

	uc_check(ucfg);

	// A pure check of the context registers: once per register snapshot.
	if (m_context_id == 0 || m_context_id != m_checked_context_id ||
	    graphics_debug_dump_enabled()) {
		hw_check(buffer);
		m_checked_context_id = m_context_id;
	}

	const DrawCallInfo draw {CommandBufferDebugOp::DrawIndexAuto,
	                         args.vertex_count, args.instance_count, args.first_instance};

	vk::PrimitiveTopology topology = vk::PrimitiveTopology::ePointList;
	if (!GetDrawTopology(ucfg, topology)) {
		ResetBindings();
		return true;
	}
	bool  shaders_resolved = false;
	auto& state = AcquireDrawRenderState(ucfg.GetPrimType() == Prospero::PrimitiveType::kPatch,
	                                     shaders_resolved);
	if (!PrepareDrawRenderState(buffer, shaders_resolved, draw, args.render_target_slice_offset,
	                            state)) {
		ResetBindings();
		return true;
	}

	const bool rect_list = Prospero::IsRectList(ucfg.GetPrimType());
	if (rect_list && state.vertex_info[0].buffers_num == 0 &&
	    state.vertex_info[0].stage.program->param_export_mask == 0 &&
	    state.ps_input_info.input_num != 0) {
		if (graphics_debug_dump_enabled()) {
			LOGF("DrawIndexAuto: skipping rect-list draw with no VS param exports and PS inputs: "
			     "ps_inputs=%u ps=0x%016" PRIx64 " es=0x%016" PRIx64 " gs=0x%016" PRIx64 "\n",
			     state.ps_input_info.input_num, sh_ctx.GetPs().ps_regs.data_addr,
			     sh_ctx.GetVs().es_regs.data_addr, sh_ctx.GetVs().gs_regs.data_addr);
		}
		ResetBindings();
		return true;
	}

	LogDrawStateIfNeeded(buffer, draw, state, 0, nullptr);
	const auto emit = ResolveDrawEmit(ucfg, state.vertex_info[0], args.offset_source,
	                                  static_cast<int32_t>(args.first_vertex), args.first_instance,
	                                  args.indirect);
	if (emit) {
		ExecutePreparedDraw(submit_id, buffer, draw, state, topology, *emit, {}, false);
	}
	ResetBindings();
	return emit.has_value();
}

// A native indirect draw needs a small host-readable buffer for its arguments. A new one for each draw was a driver
// allocation and a driver free (0.45 ms a frame on the execution thread). A kept buffer is free again when only the list
// holds it: the scheduler and the pending draws hold theirs until the GPU and the CP are done. KYTY_INDIRECT_REUSE=0: off.
[[gnu::noinline]] std::shared_ptr<Buffer> RenderExecutor::AcquireIndirectSnapshot(bool device_address, uint64_t size) {
	static const bool reuse = [] {
		const char* value = std::getenv("KYTY_INDIRECT_REUSE");
		return value == nullptr || *value != '0';
	}();
	constexpr size_t KeptMax = 256;
	size             = Common::AlignUp(size, uint64_t {256});
	const auto found = std::ranges::find_if(m_indirect_snapshots, [&](const auto& kept) {
		return kept.use_count() == 1 && kept->Size() == size && kept->HasDeviceAddress() == device_address;
	});
	if (found != m_indirect_snapshots.end()) {
		// Pairs with the release of the last other owner.
		std::atomic_thread_fence(std::memory_order_acquire);
		return *found;
	}
	auto buffer = std::make_shared<Buffer>(m_context.GetGraphics(), m_context.GetCommandScheduler(), MemoryUsage::Download, 0,
	                                       AllFlags | (device_address ? vk::BufferUsageFlagBits::eShaderDeviceAddress
	                                                                  : vk::BufferUsageFlags {}),
	                                       size);
	if (reuse && m_indirect_snapshots.size() < KeptMax) {
		m_indirect_snapshots.push_back(buffer);
	}
	return buffer;
}

bool RenderExecutor::DrawAutoIndirect(uint64_t submit_id, CommandBuffer& buffer,
                                      NativeIndirectDraw& source) {
	const auto& graphics = m_context.GetGraphics();
	const bool patched = std::ranges::any_of(source.shader_regs, [](uint32_t reg) { return reg != Pm4::SH_NOP; });
	if (patched && (!graphics.native_draw_parameters_enabled || source.ArgsSize() > UINT32_MAX ||
	    !std::ranges::all_of(source.shader_regs, [](uint32_t reg) { return reg == Pm4::SH_NOP ||
	        (reg >= Pm4::SPI_SHADER_USER_DATA_GS_0 && reg <= Pm4::SPI_SHADER_USER_DATA_GS_31); }))) return false;
	// source.prep (set by the CP): the prep pass clamps indexed records and zeroes records over the
	// draw-args guard limit. Only reads here keep this function's control flow and its PGO profile.
	if (source.prep && (static_cast<uint64_t>(source.max_count) + 63u) / 64u >
	    graphics.GetPhysicalDeviceProperties().limits.maxComputeWorkGroupCount[0]) return false;
	if (!graphics.native_indirect_enabled || source.max_count == 0 ||
	    source.max_count > graphics.GetPhysicalDeviceProperties().limits.maxDrawIndirectCount ||
	    source.stride < source.RecordSize() || (source.stride & 3u) != 0 ||
	    (source.args_addr & 3u) != 0 || (source.count_addr & 3u) != 0 ||
	    !m_context.IsMapped(source.args_addr, source.ArgsSize()) ||
	    (source.count_addr != 0 && !m_context.IsMapped(source.count_addr, sizeof(uint32_t)))) return false;
	m_context.GetCommandScheduler().PopPendingOperations(false);
	Common::LockGuard lock(m_context.GetMutex());
	auto& ucfg = buffer.GetUserConfig();
	const auto& ctx = buffer.GetRegisters();
	// Unknown counts must not cause clear, resolve or metadata operations for an empty draw.
	const auto color_mode = ctx.GetColorControl().mode;
	if (color_mode != 1 || ucfg.GetPrimType() == Prospero::PrimitiveType::kQuadListLegacy ||
	    ucfg.GetPrimType() == Prospero::PrimitiveType::kPatch ||
	    !DrawHasValidVertexShader(buffer.GetShaders())) return false;
	vk::PrimitiveTopology topology {};
	if (!GetDrawTopology(ucfg, topology)) return false;
	DrawIndexBufferSource index_source {};
	bool restart = false;
	if (source.indexed) {
		if (source.index_type > 1 || source.index_count_limit == 0 || source.index_base == 0) return false;
		index_source.guest_element_size = source.index_type == 0 ? 2u : 4u;
		if ((source.index_base & (index_source.guest_element_size - 1u)) != 0) return false;
		index_source.type = source.index_type == 0 ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
		index_source.address = source.index_base;
		index_source.size = static_cast<uint64_t>(source.index_count_limit) * index_source.guest_element_size;
		if (!m_context.IsMapped(index_source.address, index_source.size)) return false;
		const auto control = ucfg.GetPrimitiveResetControl();
		if ((control & ~3u) != 0) return false;
		if ((control & 1u) != 0) {
			const auto primitive = ucfg.GetPrimType();
			if (primitive == Prospero::PrimitiveType::kTriStrip || primitive == Prospero::PrimitiveType::kTriFan || primitive == Prospero::PrimitiveType::kLineStrip) {
				const uint32_t mask = source.index_type == 0 ? 0xffffu : UINT32_MAX;
				const auto reset = ctx.GetPrimitiveResetIndex();
				if ((control & 2u) != 0 && (reset & ~mask) != 0) return false;
				if ((reset & mask) != mask) return false;
				restart = true;
			}
		}
	}
	const auto debug_op = source.indexed ? CommandBufferDebugOp::DrawIndex : CommandBufferDebugOp::DrawIndexAuto;
	DrawCallInfo draw {debug_op, UINT32_MAX, UINT32_MAX, 0, &source};
	DrawRenderState state {};
	ResetDrawRenderState(state, false);
	if (!PrepareDrawRenderState(buffer, false, draw, 0, state)) { ResetBindings(); return false; }
	if (state.programs.VertexStageCount() != 1 ||
	    state.vertex_info[0].logical_stage != ShaderType::Vertex ||
	    state.depth->depth_clear_enable || state.depth->stencil_clear_enable ||
	    (Prospero::IsRectList(ucfg.GetPrimType()) && state.vertex_info[0].buffers_num == 0 &&
	     state.vertex_info[0].stage.program->param_export_mask == 0 &&
	     state.ps_input_info.input_num != 0)) { ResetBindings(); return false; }
	auto& scheduler = m_context.GetCommandScheduler();
	// The snapshot needs a device address whenever the draw path below reads it through one: prepared
	// draws (NativeIndirectPrep) and vertex programs built with native draw parameters. The program can
	// carry native_draw even when this draw's native_draw info is off (Oct 18 crash: Buffer without BDA).
	const bool snapshot_bda = source.prep || state.vertex_info[0].native_draw.Enabled() ||
	                          (state.vertex_info[0].stage.program != nullptr &&
	                           state.vertex_info[0].stage.program->info.native_draw);
	source.snapshot = AcquireIndirectSnapshot(snapshot_bda, source.ArgsSize() + sizeof(uint32_t));
	// The scheduler retains ownership even if SET_NUM_INSTANCES discards the CPU snapshot early.

	DrawEmitInfo emit {};
	emit.indirect_stage = &source;
	buffer.SetDebugInfo(static_cast<uint32_t>(debug_op), submit_id,
	                    UINT32_MAX, 0, 1, UINT32_MAX, source.args_addr);
	ExecutePreparedDraw(submit_id, buffer, draw, state, topology, emit, index_source, restart);
	scheduler.DeferOperation([snapshot = source.snapshot] {});
	ResetBindings();
	static std::array<std::atomic<uint32_t>, 4> reported {};
	const auto kind = static_cast<uint32_t>(source.indexed) * 2u + static_cast<uint32_t>(patched);
	if (reported[kind].fetch_add(1, std::memory_order_relaxed) < 4) {
		std::printf("NHL27INDIRECT: native args=0x%llx max=%u counted=%u indexed=%u patched=%u\n",
		            static_cast<unsigned long long>(source.args_addr), source.max_count,
		            static_cast<unsigned>(source.count_addr != 0), static_cast<unsigned>(source.indexed), static_cast<unsigned>(patched));
		std::fflush(stdout);
	}
	return true;
}

bool RenderExecutor::ResolveColorTargets(CommandBuffer& buffer, uint32_t render_target_slice_offset) {
	const auto& hw = buffer.GetRegisters();
	if (hw.GetColorControl().mode != 3) {
		return false;
	}

	const auto& src_rt = hw.GetRenderTarget(0);
	const auto& dst_rt = hw.GetRenderTarget(1);
	if (src_rt.base.addr == 0 || dst_rt.base.addr == 0) {
		return false;
	}

	RenderColorInfo src {};
	RenderColorInfo dst {};
	ResolveRenderColorTarget(buffer, src, render_target_slice_offset, 0, true, true);
	ResolveRenderColorTarget(buffer, dst, render_target_slice_offset, 1, true, true);
	if (!src.image_id || !dst.image_id) {
		return false;
	}
	if (src.desc.info.data.address == dst.desc.info.data.address &&
	    src.guest_mip_level == dst.guest_mip_level &&
	    src.guest_array_layer == dst.guest_array_layer) {
		return true;
	}

	auto& cache = m_context.GetTextureCache();
	cache.MarkGpuWritten(dst.image_id);
	auto& source      = cache.GetImage(src.image_id);
	auto& destination = cache.GetImage(dst.image_id);
	destination.Resolve(source, {src.guest_mip_level, 1, src.guest_array_layer, 1},
	                    {dst.guest_mip_level, 1, dst.guest_array_layer, 1});
	return true;
}

} // namespace Libs::Graphics
