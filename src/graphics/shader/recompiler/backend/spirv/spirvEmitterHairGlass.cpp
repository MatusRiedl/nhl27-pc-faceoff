// The pixel shader side of KYTY_HAIR_GLASS. What it does and why: HairGlass.h.
#include "graphics/shader/recompiler/backend/spirv/spirvEmitterInternal.h"

#include <atomic>
#include <cstdio>

namespace Libs::Graphics::ShaderRecompiler::Spirv::Emitter {
namespace {

constexpr uint32_t Layers     = HairGlassLayout::Layers;
constexpr uint32_t EntryBytes = HairGlassLayout::EntryBytes;

const char* RoleName(HairGlassRole role) {
	switch (role) {
		case HairGlassRole::Glass: return "glass";
		case HairGlassRole::Hair: return "hair";
		default: return "none";
	}
}

uint32_t Extract(EmitterState& state, uint32_t type, uint32_t composite, uint32_t index) {
	const auto value = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpCompositeExtract, type, value, composite, index);
	return value;
}

uint32_t Vec3(EmitterState& state, uint32_t x, uint32_t y, uint32_t z) {
	const auto value = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpCompositeConstruct, TypeF32Vector(state, 3), value, x, y, z);
	return value;
}

uint32_t Splat3(EmitterState& state, float value) {
	const auto scalar = ConstantF32Value(state, value);
	return state.builder.Constant(spv::OpConstantComposite, TypeF32Vector(state, 3), scalar, scalar,
	                              scalar);
}

uint32_t SelectVec3(EmitterState& state, uint32_t condition, uint32_t true_value,
                    uint32_t false_value) {
	const auto conditions = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpCompositeConstruct, TypeBoolVector(state, 3), conditions,
	                          condition, condition, condition);
	return Select(state, TypeF32Vector(state, 3), conditions, true_value, false_value);
}

template <typename... Args>
uint32_t Glsl(EmitterState& state, GLSLstd450 opcode, uint32_t type, Args... args) {
	const auto value = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpExtInst, type, value, GlslStd450(state), opcode, args...);
	return value;
}

uint32_t PackHalves(EmitterState& state, uint32_t low, uint32_t high) {
	const auto pair = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpCompositeConstruct, TypeF32Vector(state, 2), pair, low, high);
	return Glsl(state, GLSLstd450PackHalf2x16, TypeU32(state), pair);
}

// The color a pixel exported (vec4 of MRT `index`).
uint32_t LoadColor(EmitterState& state, uint32_t index) {
	const auto value = state.builder.AllocateId();
	state.builder.AddFunction(
	    spv::OpLoad, TypeF32Vector(state, 4), value,
	    OutputVariableForExport(state, {.kind = IR::ExportTargetKind::Mrt, .index = index}));
	return value;
}

uint32_t ColorRgb(EmitterState& state, uint32_t color) {
	const auto rgb = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpVectorShuffle, TypeF32Vector(state, 3), rgb, color, color, 0u,
	                          1u, 2u);
	return rgb;
}

uint32_t ListPointer(EmitterState& state, uint32_t list, uint32_t byte_offset, uint32_t pointee) {
	const auto offset  = Unary(state, spv::OpUConvert, TypeU64(state), byte_offset);
	const auto address = Binary(state, spv::OpIAdd, TypeU64(state), list, offset);
	return Unary(state, spv::OpConvertUToPtr,
	             TypePointer(state, spv::StorageClassPhysicalStorageBuffer, pointee), address);
}

// Byte offsets of a pixel's counter and of its first entry (HairGlassLayout).
struct ListPixel {
	uint32_t counter = 0;
	uint32_t entries = 0;
};

ListPixel LocatePixel(EmitterState& state, uint32_t dword, uint32_t frag_coord) {
	const auto u32    = TypeU32(state);
	const auto f32    = TypeF32(state);
	const auto size   = EmitShaderDataDwordLoad(state, dword + 2u);
	const auto width  = EmitAndConstant(state, size, 0xffffu);
	const auto height = EmitBinaryU32(state, spv::OpShiftRightLogical, size, ConstantU32(state, 16u));
	const auto Pixel  = [&](uint32_t axis, uint32_t extent) {
		const auto index =
		    Unary(state, spv::OpConvertFToU, u32, Extract(state, f32, frag_coord, axis));
		return Glsl(state, GLSLstd450UMin, u32, index,
		            EmitBinaryU32(state, spv::OpISub, extent, ConstantU32(state, 1u)));
	};
	const auto x     = Pixel(0u, width);
	const auto y     = Pixel(1u, height);
	const auto pixel = EmitAddU32(state, EmitBinaryU32(state, spv::OpIMul, y, width), x);
	const auto count = EmitBinaryU32(state, spv::OpIMul, width, height);
	// HairGlassLayout::CounterBytes().
	const auto counters = EmitAndConstant(
	    state,
	    EmitAddU32(state, EmitBinaryU32(state, spv::OpIMul, count, ConstantU32(state, 4u)),
	               ConstantU32(state, EntryBytes - 1u)),
	    ~(EntryBytes - 1u));
	return {.counter = EmitBinaryU32(state, spv::OpIMul, pixel, ConstantU32(state, 4u)),
	        .entries = EmitAddU32(state, counters,
	                              EmitBinaryU32(state, spv::OpIMul, pixel,
	                                            ConstantU32(state, Layers * EntryBytes)))};
}

void AppendGlass(EmitterState& state, uint32_t list, uint32_t dword, uint32_t frag_coord) {
	const auto u32   = TypeU32(state);
	const auto f32   = TypeF32(state);
	const auto vec3  = TypeF32Vector(state, 3);
	const auto color = LoadColor(state, 0u);
	// D = H + T * D: the second source, or one minus the coverage of a premultiplied color.
	const auto coverage = Extract(state, f32, color, 3u);
	const auto through  = Binary(state, spv::OpFSub, f32, ConstantF32Value(state, 1.0f), coverage);
	const auto raw_t    = state.input_info.pixel->dual_source_blending
	                          ? ColorRgb(state, LoadColor(state, 1u))
	                          : Vec3(state, through, through, through);
	const auto zero     = Splat3(state, 0.0f);
	const auto one      = Splat3(state, 1.0f);
	const auto haze     = Glsl(state, GLSLstd450NClamp, vec3, ColorRgb(state, color), zero,
	                           Splat3(state, 65504.0f));
	const auto transmittance = Glsl(state, GLSLstd450NClamp, vec3, raw_t, zero, one);
	const auto Any           = [&](spv::Op compare, uint32_t lhs, uint32_t rhs) {
		const auto lanes = Binary(state, compare, TypeBoolVector(state, 3), lhs, rhs);
		return Unary(state, spv::OpAny, TypeBool(state), lanes);
	};
	// Clear parts of a pane or a print change nothing and need no entry.
	const auto visible = EmitLogicalOrBool(state, Any(spv::OpFOrdGreaterThan, haze, zero),
	                                       Any(spv::OpFOrdLessThan, transmittance, one));
	EmitIfCondition(state, visible, [&]() {
		const auto pixel   = LocatePixel(state, dword, frag_coord);
		const auto counter = ListPointer(state, list, pixel.counter, u32);
		const auto slot    = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpAtomicIAdd, u32, slot, counter,
		                          ConstantU32(state, spv::ScopeDevice),
		                          ConstantU32(state, spv::MemorySemanticsMaskNone),
		                          ConstantU32(state, 1u));
		const auto fits = EmitCompareU32Constant(state, spv::OpULessThan, slot, Layers);
		EmitIfCondition(state, fits, [&]() {
			// Entries hold red, green, blue whatever the target stores.
			const auto mapping = state.input_info.pixel->target_export_mapping[0];
			std::array<uint32_t, 6> values {};
			for (uint32_t channel = 0; channel < 3u; channel++) {
				values[mapping.Map(channel)]      = Extract(state, f32, haze, channel);
				values[3u + mapping.Map(channel)] = Extract(state, f32, transmittance, channel);
			}
			const auto entry = state.builder.AllocateId();
			state.builder.AddFunction(
			    spv::OpCompositeConstruct, TypeU32Vector(state, 4), entry,
			    EmitBitcastF32ToU32(state, Extract(state, f32, frag_coord, 2u)),
			    PackHalves(state, values[0], values[1]), PackHalves(state, values[2], values[3]),
			    PackHalves(state, values[4], values[5]));
			const auto offset = EmitAddU32(
			    state, pixel.entries,
			    EmitBinaryU32(state, spv::OpIMul, slot, ConstantU32(state, EntryBytes)));
			state.builder.AddFunction(spv::OpStore,
			                          ListPointer(state, list, offset, TypeU32Vector(state, 4)), entry,
			                          spv::MemoryAccessAlignedMask, EntryBytes);
		});
	});
}

void CoverHair(EmitterState& state, uint32_t list, uint32_t dword, uint32_t frag_coord) {
	const auto u32   = TypeU32(state);
	const auto f32   = TypeF32(state);
	const auto vec3  = TypeF32Vector(state, 3);
	const auto pixel = LocatePixel(state, dword, frag_coord);
	const auto count = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpLoad, u32, count, ListPointer(state, list, pixel.counter, u32),
	                          spv::MemoryAccessAlignedMask, 4u);
	EmitIfCondition(state, EmitCompareU32Constant(state, spv::OpINotEqual, count, 0u), [&]() {
		const auto hair_depth = Extract(state, f32, frag_coord, 2u);
		const auto zero       = Splat3(state, 0.0f);
		const auto one        = Splat3(state, 1.0f);
		// The panes nearer than the hair (reversed depth: the larger one); the others change nothing.
		std::array<uint32_t, Layers> depth {};
		std::array<uint32_t, Layers> haze {};
		std::array<uint32_t, Layers> transmittance {};
		const auto                   mapping = state.input_info.pixel->target_export_mapping[0];
		for (uint32_t i = 0; i < Layers; i++) {
			const auto entry = state.builder.AllocateId();
			state.builder.AddFunction(
			    spv::OpLoad, TypeU32Vector(state, 4), entry,
			    ListPointer(state, list,
			                EmitAddU32(state, pixel.entries, ConstantU32(state, i * EntryBytes)),
			                TypeU32Vector(state, 4)),
			    spv::MemoryAccessAlignedMask, EntryBytes);
			depth[i] = EmitBitcastU32ToF32(state, Extract(state, u32, entry, 0u));
			std::array<uint32_t, 6> values {};
			for (uint32_t pair = 0; pair < 3u; pair++) {
				const auto unpacked = Glsl(state, GLSLstd450UnpackHalf2x16, TypeF32Vector(state, 2),
				                           Extract(state, u32, entry, pair + 1u));
				values[pair * 2u]      = Extract(state, f32, unpacked, 0u);
				values[pair * 2u + 1u] = Extract(state, f32, unpacked, 1u);
			}
			const auto Channels = [&](uint32_t first) {
				return Vec3(state, values[first + mapping.Map(0u)], values[first + mapping.Map(1u)],
				            values[first + mapping.Map(2u)]);
			};
			const auto written =
			    Binary(state, spv::OpUGreaterThan, TypeBool(state), count, ConstantU32(state, i));
			const auto nearer = EmitLogicalAndBool(
			    state, written,
			    Binary(state, spv::OpFOrdGreaterThan, TypeBool(state), depth[i], hair_depth));
			haze[i]          = SelectVec3(state, nearer, Channels(0u), zero);
			transmittance[i] = SelectVec3(state, nearer, Channels(3u), one);
		}
		// All panes over the hair: T is their product, and each haze is seen through the panes in
		// front of it. Panes of equal depth count in list order.
		auto total_t = transmittance[0];
		for (uint32_t i = 1; i < Layers; i++) {
			total_t = Binary(state, spv::OpFMul, vec3, total_t, transmittance[i]);
		}
		uint32_t total_h = 0;
		for (uint32_t i = 0; i < Layers; i++) {
			auto seen = haze[i];
			for (uint32_t j = 0; j < Layers; j++) {
				if (j == i) continue;
				const auto in_front =
				    Binary(state, j > i ? spv::OpFOrdGreaterThanEqual : spv::OpFOrdGreaterThan,
				           TypeBool(state), depth[j], depth[i]);
				seen = Binary(state, spv::OpFMul, vec3, seen,
				              SelectVec3(state, in_front, transmittance[j], one));
			}
			total_h = i == 0 ? seen : Binary(state, spv::OpFAdd, vec3, total_h, seen);
		}
		// D1 * (1 - a) + (T * C + a * H), with D1 the picture that already holds the panes.
		const auto color    = LoadColor(state, 0u);
		const auto coverage = Extract(state, f32, color, 3u);
		const auto behind   = Binary(state, spv::OpFMul, vec3, ColorRgb(state, color), total_t);
		const auto veil     = Binary(state, spv::OpVectorTimesScalar, vec3, total_h, coverage);
		const auto covered  = Binary(state, spv::OpFAdd, vec3, behind, veil);
		const auto result   = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpCompositeConstruct, TypeF32Vector(state, 4), result, covered,
		                          coverage);
		state.builder.AddFunction(
		    spv::OpStore, OutputVariableForExport(state, {.kind = IR::ExportTargetKind::Mrt, .index = 0}),
		    result);
	});
}

// Why a shader with a role cannot take part, or null.
const char* Unsupported(const EmitterState& state) {
	const auto& pixel  = *state.input_info.pixel;
	const auto  Writes = [&](IR::StageOutputKind kind, uint32_t index) {
		return std::ranges::any_of(state.program.info.outputs, [&](const IR::StageOutput& output) {
			return output.kind == kind && output.index == index;
		});
	};
	const auto PlainColor = [&](uint32_t index) {
		return Writes(IR::StageOutputKind::Mrt, index) && pixel.target_output_mode[index] != 7u &&
		       (pixel.target_packed_unorm_mask & (1u << index)) == 0u &&
		       pixel.target_export_mapping[index].Map(3u) == 3u;
	};
	if (!PlainColor(0u) || (pixel.dual_source_blending && !PlainColor(1u))) {
		return "color output";
	}
	if (pixel.alpha_blend_source != ShaderAlphaBlendSource::None) {
		return "alpha output";
	}
	if (Writes(IR::StageOutputKind::Depth, 0u) || Writes(IR::StageOutputKind::SampleMask, 0u)) {
		return "depth or sample mask output";
	}
	if (state.hair_glass != HairGlassRole::Glass && pixel.dual_source_blending) {
		return "dual source hair";
	}
	return nullptr;
}

} // namespace

void DefineHairGlass(EmitterState& state) {
	state.hair_glass = HairGlassRole::None;
	if (state.program.stage != ShaderType::Pixel || state.input_info.pixel == nullptr) {
		return;
	}
	state.hair_glass = HairGlassRoleOf(state.program.shader_hash);
	if (state.hair_glass == HairGlassRole::None) {
		return;
	}
	const auto* reason = Unsupported(state);
	static std::atomic<uint32_t> lines {0};
	if (lines.fetch_add(1, std::memory_order_relaxed) < 64u) {
		std::printf("NHL27HAIRGLASS: ps=0x%016" PRIx64 " role=%s%s%s\n", state.program.shader_hash,
		            RoleName(state.hair_glass), reason != nullptr ? " unsupported: " : "",
		            reason != nullptr ? reason : "");
		std::fflush(stdout);
	}
	if (reason != nullptr) {
		state.hair_glass = HairGlassRole::None;
	}
}

void EmitHairGlass(EmitterState& state) {
	if (state.hair_glass == HairGlassRole::None) {
		return;
	}
	const auto dword = state.program.bindings.hair_glass_dword;
	const auto low   = EmitShaderDataDwordLoad(state, dword);
	const auto high  = EmitShaderDataDwordLoad(state, dword + 1u);
	const auto bound = EmitCompareU32Constant(state, spv::OpINotEqual, EmitOrU32(state, low, high), 0u);
	EmitIfCondition(state, bound, [&]() {
		const auto list       = PackU64(state, low, high);
		const auto frag_coord = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpLoad, TypeF32Vector(state, 4), frag_coord,
		                          InputVariableForKind(state, IR::StageInputKind::FragCoord));
		if (state.hair_glass == HairGlassRole::Glass) {
			AppendGlass(state, list, dword, frag_coord);
		} else {
			CoverHair(state, list, dword, frag_coord);
		}
	});
}

} // namespace Libs::Graphics::ShaderRecompiler::Spirv::Emitter
