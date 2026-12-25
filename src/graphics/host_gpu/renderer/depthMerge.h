#pragma once
#include "graphics/host_gpu/renderer/renderTarget.h"
#include "graphics/host_gpu/regionDefinitions.h"
#include <cstdio>
#include <cstdlib>

namespace Libs::Graphics::DepthMerge {
inline bool Enabled() {
	static const bool enabled = [] {
		const auto *v = std::getenv("KYTY_DEPTH_MERGE");
		return v && v[0] == '1' && v[1] == 0;
	}();
	return enabled;
}

// Observed VS/PS combinations for PPSA34063 01.003.001 only.
inline constexpr bool Pair(uint64_t vs, uint64_t ps) {
	return (vs == 0x91ccc22f882c4ab5ULL && ps == 0x9eaaf80c6d8ef848ULL) ||
	       (vs == 0xb748f54bee57dc05ULL && ps == 0x136eed67e0cb25f8ULL) ||
	       (vs == 0x8fcb4363a830bd26ULL && ps == 0x2b39f281effff2c7ULL) ||
	       (vs == 0x6bffebc7edc296efULL && ps == 0x90706b3b8807c997ULL);
}
inline constexpr auto stages =
    vk::PipelineStageFlagBits2::eAllGraphics | vk::PipelineStageFlagBits2::eComputeShader;
inline constexpr auto combined = vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                                 vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                                 vk::AccessFlagBits2::eShaderRead;
inline constexpr auto readOnly = vk::ImageLayout::eDepthStencilReadOnlyOptimal;

struct Key {
	vk::Image color {}, depth {};
	uint64_t colorGen {}, depthGen {};
	bool operator==(const Key &) const = default;
	explicit operator bool() const {
		return color && depth && color != depth && colorGen && depthGen;
	}
};

inline constexpr bool SupportedExtent(uint32_t width, uint32_t height) {
	return (width == 2560 && height == 1440) || (width == 1920 && height == 1080);
}

// Reject aliases of any guest plane, including a separate stencil or HTile.
struct Planes {
	GuestRange data, stencil, metadata;
	bool Valid() const {
		return data.Valid() && stencil.ValidOrEmpty() && metadata.ValidOrEmpty();
	}
	bool Disjoint(GuestRange range) const {
		if (range.Empty()) return true;
		if (!range.Valid()) return false;
		const auto outside = [range](GuestRange plane) {
			return plane.Empty() || range.End() <= plane.address || plane.End() <= range.address;
		};
		return outside(data) && outside(stencil) && outside(metadata);
	}
	bool Separate(const Planes& other) const {
		return Disjoint(other.data) && Disjoint(other.stencil) && Disjoint(other.metadata);
	}
};

inline bool Shape(const RenderState &s) {
	const auto &d = s.depth_stencil_attachment;
	const auto &c = s.color_attachments[0];
	return SupportedExtent(s.width, s.height) && s.num_layers == 1 &&
	       s.num_color_attachments == 1 && c.image_view && !c.is_clear &&
	       c.image_layout == vk::ImageLayout::eColorAttachmentOptimal && d.image_view &&
	       c.image_view != d.image_view && d.image_layout == readOnly && d.has_depth && d.has_stencil && !d.depth_clear &&
	       !d.stencil_clear;
}

// STORE can race non-local samples even in a read-only layout. Vulkan 1.3
// guarantees no store access for NONE when neither aspect is written.
inline vk::AttachmentStoreOp StoreOp(const RenderAttachment& d) {
	return d.no_depth_stencil_store && d.image_layout == readOnly && !d.depth_clear && !d.stencil_clear
	           ? vk::AttachmentStoreOp::eNone
	           : vk::AttachmentStoreOp::eStore;
}

inline bool Whole(uint32_t mip, uint32_t levels, uint32_t layer, uint32_t layers,
                  uint32_t hostLevels, uint32_t hostLayers) {
	return mip == 0 && layer == 0 && levels >= hostLevels && hostLevels != 0 &&
	       layers == hostLayers && hostLayers != 0;
}
inline void Report(bool joined, const RenderState& state) {
	static thread_local uint64_t counts[2][2] {};
	auto& count = counts[joined][state.width == 1920];
	++count;
	if ((count & (count - 1)) == 0)
		std::printf("NHL27DEPTHMERGE %s=%llu extent=%ux%u\n", joined ? "joined" : "interrupted",
		            static_cast<unsigned long long>(count), state.width, state.height);
}

// Only an already open pass can lend its depth attachment to the next draw.
// Once armed, either Begin consumes the continuation or End restores a
// conservative dependency. Never carry a token across a rendering boundary.

struct Gate {
	Key last {};
	vk::Image pending {};
	bool Arm(const Key &next, bool openAndSame, vk::ImageLayout layout, vk::AccessFlags2 access,
	         vk::PipelineStageFlags2 stage, bool split) {
		if (!next || next != last || !openAndSame || layout != readOnly || split ||
		    access != combined || stage != stages || pending)
			return false;
		pending = next.depth;
		return true;
	}
	bool Continue() {
		const bool joined = bool(pending);
		pending = nullptr;
		last = {};
		return joined;
	}
	vk::ImageMemoryBarrier2 End() {
		vk::ImageMemoryBarrier2 b {};
		b.image = pending;
		last = {};
		pending = nullptr;
		if (b.image) {
			b.srcStageMask = b.dstStageMask = stages;
			b.srcAccessMask = b.dstAccessMask = combined;
			b.oldLayout = b.newLayout = readOnly;
			b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			b.subresourceRange = vk::ImageSubresourceRange {
			    vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil, 0,
			    VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
		}
		return b;
	}
};
} // namespace Libs::Graphics::DepthMerge
