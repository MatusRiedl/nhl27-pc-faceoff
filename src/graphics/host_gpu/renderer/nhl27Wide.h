#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_NHL27WIDE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_NHL27WIDE_H_

#include "graphics/guest_gpu/hardwareContext.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

// NHL 27 on ultrawide monitors (KYTY_NHL_OUTPUT_SIZE wider than 16:9). The game scales its 16:9 menus and
// scoreboard until they fill the width of the output, which cuts off their top and bottom. Those draws are made
// smaller around the centre of the picture, until their full height is visible again.
namespace Libs::Graphics::Nhl27Wide {

struct Output {
	uint32_t width  = 0;
	uint32_t height = 0;
	float    scale  = 1.0f; // of the menus; 1 = nothing to do
};

[[nodiscard]] inline const Output& GetOutput() {
	static const Output output = [] {
		Output      result;
		const char* size = std::getenv("KYTY_NHL_OUTPUT_SIZE");
		const char* fit  = std::getenv("KYTY_NHL_UI_FIT"); // 0 (test) = as the game draws them
		if (size == nullptr || (fit != nullptr && fit[0] == '0') ||
		    std::sscanf(size, "%ux%u", &result.width, &result.height) != 2 || result.width == 0 ||
		    result.width * 9u <= result.height * 16u) {
			return Output {};
		}
		result.scale = static_cast<float>(result.height * 16u) / static_cast<float>(result.width * 9u);
		return result;
	}();
	return output;
}

// Menu draws go straight to the finished picture (8 bits per channel, output size), are blended over it and have no
// depth test. The masks of the menus are stencil-only draws of the same size. The game's second menu system (button
// hints, music banner; premultiplied alpha) already keeps to the 16:9 part, and the marks on the ice belong to the
// 3D picture: both have source blend factor 1 and stay as they are, like all but one shader with that factor.
[[nodiscard]] inline bool IsMenuDraw(const HW::Context& context, uint64_t vertex_shader) {
	constexpr uint64_t PremultipliedMenuImage = 0xc2cd7a8f3e3229ecu;
	const auto& output = GetOutput();
	if (output.scale == 1.0f) [[likely]] {
		return false;
	}
	const auto& viewport = context.GetScreenViewport().viewports[0];
	const auto& depth    = context.GetDepthControl();
	if (std::fabs(viewport.xscale) * 2.0f != static_cast<float>(output.width) ||
	    std::fabs(viewport.yscale) * 2.0f != static_cast<float>(output.height) || depth.z_enable ||
	    context.GetClipControl().clip_disable) {
		return false;
	}
	const uint32_t mask = context.GetRenderTargetMask();
	if (mask == 0) {
		return depth.stencil_enable;
	}
	const auto& target = context.GetRenderTarget(0);
	const auto& blend  = context.GetBlendControl(0);
	return (mask & ~0xfu) == 0 && target.base.addr != 0 && target.info.format == Prospero::ChannelLayout::k8_8_8_8 &&
	       blend.enable && blend.color_destblend == 5u &&
	       (blend.color_srcblend == 4u || (blend.color_srcblend == 1u && vertex_shader == PremultipliedMenuImage));
}

} // namespace Libs::Graphics::Nhl27Wide

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_NHL27WIDE_H_
