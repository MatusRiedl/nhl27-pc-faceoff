#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_HAIRGLASS_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_HAIRGLASS_H_

#include <cstdint>

// KYTY_HAIR_GLASS=1 (off by default): NHL 27 draws the soft edges of hair, beards and brows after the rink
// glass. Behind a pane they lack the haze of that pane and stand out in front of it. The game itself does
// this; the PS5 shows it too, but weaker. The solid hair and the strands (162ba469, see CorrectHairPaste in
// Translate.cpp) are painted before the glass and need nothing.
//
//   pane over the background B:          D1 = T * B + H          (T transmittance, H haze)
//   hair (premultiplied C, coverage a):  D2 = D1 * (1 - a) + C
//   the pane belongs over the hair:      D2 = T * (B * (1 - a) + C) + H = D1 * (1 - a) + (T * C + a * H)
//
// The glass pixel shaders append (depth, H, T) to a list per pixel, and the hair pixel shaders write
// T * C + a * H for the panes nearer than the hair instead of C. Hair in front of the glass is unchanged.
// The renderer owns the list (host_gpu/renderer/hairGlassList.h) and hands it over per draw.
namespace Libs::Graphics::ShaderRecompiler {

enum class HairGlassRole : uint8_t {
	None,
	Glass, // appends its fragment to the list
	Hair,  // covers itself with the panes nearer than its own fragment
};

// List memory: one u32 counter per pixel, then Layers entries of EntryBytes per pixel. An entry is
// {depth, half2(H.r, H.g), half2(H.b, T.r), half2(T.g, T.b)}.
struct HairGlassLayout {
	static constexpr uint32_t Layers     = 6;
	static constexpr uint32_t EntryBytes = 16;
	// Shader data of a glass or hair pixel shader: list address (low, high; 0 = no list) and list size
	// (width | height << 16).
	static constexpr uint32_t DataDwords = 3;

	[[nodiscard]] static constexpr uint64_t CounterBytes(uint32_t width, uint32_t height) {
		return (uint64_t {width} * height * sizeof(uint32_t) + (EntryBytes - 1u)) & ~uint64_t {EntryBytes - 1u};
	}
	[[nodiscard]] static constexpr uint64_t Bytes(uint32_t width, uint32_t height) {
		return CounterBytes(width, height) + uint64_t {width} * height * Layers * EntryBytes;
	}
};

// The role of a pixel shader by its hash. None for every shader unless KYTY_HAIR_GLASS=1.
[[nodiscard]] HairGlassRole HairGlassRoleOf(uint64_t pixel_shader_hash);

// Tests only: gives a shader a role, whatever the environment says. Call before it is compiled.
void SetHairGlassRoleForTest(uint64_t pixel_shader_hash, HairGlassRole role);

} // namespace Libs::Graphics::ShaderRecompiler

#endif // EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_HAIRGLASS_H_
