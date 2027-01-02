#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_HAIRGLASSLIST_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_HAIRGLASSLIST_H_

#include "common/abi.h"
#include "common/common.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/HairGlass.h"

#include <array>
#include <cstdint>
#include <memory>

namespace Libs::Graphics {

class Buffer;
class CommandBuffer;
class CommandScheduler;
struct GraphicContext;

// The panes drawn over each pixel of the scene in the current guest frame, for KYTY_HAIR_GLASS
// (shader/recompiler/HairGlass.h). GPU command thread only.
class HairGlassList {
public:
	using Role       = ShaderRecompiler::HairGlassRole;
	using ShaderData = std::array<uint32_t, ShaderRecompiler::HairGlassLayout::DataDwords>;

	HairGlassList(GraphicContext& graphics, CommandScheduler& scheduler);
	~HairGlassList();
	KYTY_CLASS_NO_COPY(HairGlassList);

	// The shader data of a draw with a role into the color target at `target` (guest address). All
	// zero: the draw takes no part. The first glass of a frame, or of another target, starts a new
	// list; hair joins the list of its target.
	[[nodiscard]] ShaderData Prepare(Role role, uint64_t target, vk::Extent2D extent);
	// Records what the draw prepared last needs before it: the cleared counters of a new list, or a
	// barrier between the panes and the hair. Ends the render pass only in these cases.
	void Record(CommandBuffer& buffer);
	void OnGuestFlip() noexcept { m_frame++; }

private:
	enum class Access : uint8_t { None, Append, Read };

	[[nodiscard]] bool Allocate(vk::Extent2D extent);
	void               LogFirstUse(Role role, vk::Extent2D extent);

	GraphicContext&         m_graphics;
	CommandScheduler&       m_scheduler;
	std::unique_ptr<Buffer> m_buffer;
	vk::Extent2D            m_extent {};
	uint64_t                m_target     = 0;
	uint64_t                m_frame      = 1;
	uint64_t                m_list_frame = 0; // the frame m_buffer holds the panes of
	Access                  m_access     = Access::None; // of the last draw in the list
	Access                  m_next       = Access::None; // of the prepared draw
	bool                    m_clear      = false;
	bool                    m_no_memory  = false;
	uint32_t                m_logged     = 0; // roles whose first use was logged
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_HAIRGLASSLIST_H_
