#include "graphics/host_gpu/renderer/hairGlassList.h"

#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/streamBuffer.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/render.h"

#include <cstdio>
#include <utility>

namespace Libs::Graphics {

using Layout = ShaderRecompiler::HairGlassLayout;

HairGlassList::HairGlassList(GraphicContext& graphics, CommandScheduler& scheduler)
    : m_graphics(graphics), m_scheduler(scheduler) {}

HairGlassList::~HairGlassList() = default;

bool HairGlassList::Allocate(vk::Extent2D extent) {
	const auto size = Layout::Bytes(extent.width, extent.height);
	if (m_buffer != nullptr && m_buffer->Size() >= size) {
		return true;
	}
	if (m_no_memory) {
		return false;
	}
	// The game goes first: without room for its textures as well, the hair stays as it is.
	constexpr uint64_t Reserve = uint64_t {1} << 30u;
	const auto         usage   = m_graphics.GetDeviceMemoryUsage();
	const auto         budget  = m_graphics.GetTotalMemoryBudget();
	if (usage + size + Reserve > budget) {
		m_no_memory = true;
		std::printf("NHL27HAIRGLASS: off, no video memory for %llu MB (%llu of %llu MB used)\n",
		            static_cast<unsigned long long>(size >> 20u),
		            static_cast<unsigned long long>(usage >> 20u),
		            static_cast<unsigned long long>(budget >> 20u));
		std::fflush(stdout);
		return false;
	}
	if (m_buffer != nullptr) {
		// Recorded draws still use the smaller one.
		m_scheduler.DeferHostOperation([old = std::move(m_buffer)]() mutable { old.reset(); });
	}
	m_buffer = std::make_unique<Buffer>(m_graphics, m_scheduler, MemoryUsage::DeviceLocal, 0,
	                                    AllFlags | vk::BufferUsageFlagBits::eShaderDeviceAddress, size);
	return true;
}

HairGlassList::ShaderData HairGlassList::Prepare(Role role, uint64_t target, vk::Extent2D extent) {
	m_next = Access::None;
	if (role == Role::None || extent.width == 0 || extent.height == 0 || extent.width > 0xffffu ||
	    extent.height > 0xffffu) {
		return {};
	}
	const bool same_target = m_target == target && m_extent == extent;
	if (role == Role::Glass) {
		if (m_list_frame != m_frame || !same_target) {
			if (!Allocate(extent)) {
				return {};
			}
			m_list_frame = m_frame;
			m_target     = target;
			m_extent     = extent;
			m_clear      = true;
		}
		m_next = Access::Append;
	} else {
		if (m_list_frame != m_frame || !same_target) {
			return {};
		}
		m_next = Access::Read;
	}
	LogFirstUse(role, extent);
	const auto address = m_buffer->BufferDeviceAddress();
	return {static_cast<uint32_t>(address), static_cast<uint32_t>(address >> 32u),
	        m_extent.width | (m_extent.height << 16u)};
}

void HairGlassList::Record(CommandBuffer& buffer) {
	if (m_next == Access::None) {
		return;
	}
	if (m_clear || m_access != m_next) {
		// Panes append in any order. Hair waits for the panes before it, and later panes (or the
		// list of the next frame) for the hair that still reads.
		buffer.EndRendering();
		vk::MemoryBarrier barrier {};
		barrier.srcAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
		barrier.dstAccessMask = barrier.srcAccessMask;
		buffer.Handle().pipelineBarrier(vk::PipelineStageFlagBits::eFragmentShader,
		                                vk::PipelineStageFlagBits::eFragmentShader, {}, 1, &barrier, 0,
		                                nullptr, 0, nullptr);
		if (m_clear) {
			m_buffer->Fill(0, Layout::CounterBytes(m_extent.width, m_extent.height), 0);
			m_clear = false;
		}
	}
	m_access = m_next;
	m_next   = Access::None;
}

void HairGlassList::LogFirstUse(Role role, vk::Extent2D extent) {
	const auto bit = 1u << static_cast<uint32_t>(role);
	if ((m_logged & bit) != 0) {
		return;
	}
	m_logged |= bit;
	std::printf("NHL27HAIRGLASS: first %s draw, target %ux%u, list %llu MB\n",
	            role == Role::Glass ? "glass" : "hair", extent.width, extent.height,
	            static_cast<unsigned long long>(m_buffer->Size() >> 20u));
	std::fflush(stdout);
}

} // namespace Libs::Graphics
