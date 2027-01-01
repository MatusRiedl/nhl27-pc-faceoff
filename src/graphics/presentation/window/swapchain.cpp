#include "common/eventTrace.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/freezeDump.h"
#include "common/hopTrace.h"
#include "common/hostStats.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/runtimeFlags.h"
#include "common/threads.h"
#include "gpu_blit_shaders/gpu_blit_fs_triangle_spv.h"
#include "gpu_blit_shaders/gpu_video_out_overlay_spv.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/frameDump.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/presentation/openxrHeadset.h"
#include "graphics/presentation/performanceOverlay.h"
#include "graphics/presentation/presenter.h"
#include "graphics/presentation/fsr/dlss5Pass.h"
#include "graphics/presentation/fsr/frameGen.h"
#include "graphics/presentation/fsr/fsr1.h"
#include "graphics/presentation/systemOverlay.h"
#include "graphics/presentation/videoOut.h"
#include "graphics/presentation/window/presentRect.h"
#include "graphics/presentation/window/windowInternal.h"
#include "kernel/memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <limits>
#include <memory>
#include <vector>
#include <vulkan/vk_platform.h>

// IWYU pragma: no_include <intrin.h>

namespace Libs::Graphics {

// KYTY_MINIMIZE_GUARD (default 1): while the window is minimized, no swapchain is made for the 0x0
// surface and frames are not presented. 0 = v0.30.0.
static bool MinimizeGuard() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_MINIMIZE_GUARD");
		return value == nullptr || value[0] != '0';
	}();
	return enabled;
}

// The no-swapchain line, at the 1st, 2nd, 4th, 8th... time: Present retries Create every frame
// while the surface stays 0x0. Out of line and noexcept: Create keeps its CFG (one plain call).
[[gnu::noinline]] static void PrintNoSwapchain(uint32_t width, uint32_t height) noexcept {
	static std::atomic<uint64_t> count {0};
	const uint64_t               n = count.fetch_add(1, std::memory_order_relaxed) + 1;
	if ((n & (n - 1)) == 0) {
		std::printf("NHL27MINIMIZE: no swapchain while the surface is %ux%u (n=%llu)\n", width, height,
		            static_cast<unsigned long long>(n));
		std::fflush(stdout);
	}
}

// NHL27DEVLOST: the device was lost under a present call. ReportDeviceLost prints the breadcrumbs and
// VK_EXT_device_fault data before the EXIT that follows (it only ran for semaphore waits before).
static void ReportIfDeviceLost(GraphicContext& graphics, vk::Result result, const char* call) {
	if (result != vk::Result::eErrorDeviceLost) {
		return;
	}
	std::printf("NHL27DEVLOST: %s returned VK_ERROR_DEVICE_LOST\n", call);
	std::fflush(stdout);
	ReportDeviceLost(graphics);
}

struct Presenter::Frame {
	VulkanImage   image;
	vk::ImageView view         = nullptr;
	uint64_t      present_tick = 0;
	bool          busy         = false;
	bool          hdr          = false;
	bool          blank        = false;
	uint64_t      serial       = 0; // a new value with every picture copied or cleared into it

	void Configure(GraphicContext& graphics, vk::Extent2D extent, vk::Format format);
	void Transit(CommandRecorder command, vk::ImageLayout layout, vk::AccessFlags2 access);
	void CopyFrom(CommandBuffer& command, Image& source);
	void Clear(CommandBuffer& command, const vk::ClearColorValue& color);
};

class FramePool final {
public:
	FramePool(WindowContext& window, CommandScheduler& scheduler)
	    : m_window(window), m_scheduler(scheduler) {}
	~FramePool() {
		m_scheduler.Wait(m_scheduler.CurrentTick() - 1);
		for (auto& frame: m_frames) {
			m_window.graphic_ctx.device.destroyImageView(frame->view, nullptr);
			if (frame->image.image != nullptr) {
				m_window.graphic_ctx.DeleteImage(frame->image);
			}
		}
	}
	KYTY_CLASS_NO_COPY(FramePool);

	void Initialize(uint32_t count, vk::Format format) {
		if (count == 0 || format == vk::Format::eUndefined) {
			EXIT("prepared-frame pool requires at least one frame\n");
		}
		Common::LockGuard lock(m_mutex);
		if (!m_frames.empty()) {
			EXIT("prepared-frame pool was initialized twice\n");
		}
		m_format = format;
		m_frames.reserve(count);
		m_free.reserve(count);
		for (uint32_t i = 0; i < count; i++) {
			auto frame = std::make_unique<Presenter::Frame>();
			m_free.push_back(frame.get());
			m_frames.push_back(std::move(frame));
		}
	}

	void SetFormat(vk::Format format) {
		if (format == vk::Format::eUndefined) {
			EXIT("prepared-frame pool requires a presentation format\n");
		}
		Common::LockGuard lock(m_mutex);
		m_format = format;
	}

	vk::Format GetFormat() {
		Common::LockGuard lock(m_mutex);
		if (m_format == vk::Format::eUndefined) {
			EXIT("prepared-frame pool has no presentation format\n");
		}
		return m_format;
	}

	Presenter::Frame* Acquire(vk::Extent2D extent, vk::Format format) {
		m_mutex.Lock();
		if (m_frames.empty()) {
			EXIT("prepared-frame pool was used before swapchain initialization\n");
		}
		// A synchronized flip may need more frames than the swapchain has images.
		// Queue capacity bounds growth; waiting here can prevent its master from recording.
		if (m_free.empty()) {
			auto frame = std::make_unique<Presenter::Frame>();
			m_free.push_back(frame.get());
			m_frames.push_back(std::move(frame));
		}
		const auto compatible = std::ranges::find_if(m_free, [&](const auto* frame) {
			return frame->image.extent.width == extent.width &&
			       frame->image.extent.height == extent.height && frame->image.format == format;
		});
		auto*      frame      = compatible == m_free.end() ? m_free.back() : *compatible;
		if (compatible != m_free.end()) {
			*compatible = m_free.back();
		}
		m_free.pop_back();
		if (frame->busy) {
			EXIT("prepared-frame pool returned an invalid frame\n");
		}
		frame->busy = true;
		m_mutex.Unlock();

		m_scheduler.Wait(frame->present_tick);
		return frame;
	}

	void ValidateForPresent(Presenter::Frame* frame) {
		Common::LockGuard lock(m_mutex);
		if (frame == nullptr || !frame->busy) {
			EXIT("prepared frame has invalid presentation ownership\n");
		}
	}

	void Release(Presenter::Frame* frame) {
		if (frame == nullptr) {
			EXIT("cannot release a null prepared frame\n");
		}
		Common::LockGuard lock(m_mutex);
		if (!frame->busy) {
			EXIT("prepared frame was released twice\n");
		}
		frame->busy = false;
		m_free.push_back(frame);
	}

private:
	WindowContext&                                 m_window;
	CommandScheduler&                              m_scheduler;
	Common::Mutex                                  m_mutex;
	std::vector<std::unique_ptr<Presenter::Frame>> m_frames;
	std::vector<Presenter::Frame*>                 m_free;
	vk::Format                                     m_format = vk::Format::eUndefined;
};

void Presenter::Frame::Configure(GraphicContext& graphics, vk::Extent2D extent, vk::Format format) {
	if (extent.width == 0 || extent.height == 0 || format == vk::Format::eUndefined) {
		EXIT("unsupported prepared frame, extent=%ux%u format=%d\n", extent.width, extent.height,
		     static_cast<int>(format));
	}
	auto&      dst        = image;
	const bool compatible = dst.image != nullptr && dst.extent.width == extent.width &&
	                        dst.extent.height == extent.height && dst.format == format;
	if (compatible) {
		return;
	}

	const auto features = graphics.GetFormatProperties(format).optimalTilingFeatures;
	const auto required =
	    vk::FormatFeatureFlagBits::eBlitSrc | vk::FormatFeatureFlagBits::eSampledImageFilterLinear |
	    vk::FormatFeatureFlagBits::eSampledImage | vk::FormatFeatureFlagBits::eTransferSrc |
	    vk::FormatFeatureFlagBits::eTransferDst;
	if ((features & required) != required) {
		EXIT("prepared presentation format lacks optimal blit support: format=%d features=0x%x\n",
		     static_cast<int>(format), static_cast<vk::FormatFeatureFlags::MaskType>(features));
	}

	if (dst.image != nullptr) {
		graphics.device.destroyImageView(view, nullptr);
		view = nullptr;
		graphics.DeleteImage(dst);
	}

	vk::ImageCreateInfo create {};
	create.sType         = vk::StructureType::eImageCreateInfo;
	create.imageType     = vk::ImageType::e2D;
	create.extent        = {extent.width, extent.height, 1};
	create.mipLevels     = 1;
	create.arrayLayers   = 1;
	create.format        = format;
	create.tiling        = vk::ImageTiling::eOptimal;
	create.initialLayout = vk::ImageLayout::eUndefined;
	create.usage = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst |
	               vk::ImageUsageFlagBits::eSampled;
	create.sharingMode = vk::SharingMode::eExclusive;
	create.samples     = vk::SampleCountFlagBits::e1;
	if (!graphics.CreateImage(create, dst)) {
		EXIT("failed to allocate prepared presentation image, extent=%ux%u format=%d\n",
		     extent.width, extent.height, static_cast<int>(format));
	}
}

void Presenter::Frame::Transit(CommandRecorder command, vk::ImageLayout layout,
                               vk::AccessFlags2 access) {
	const auto     stage  = access == vk::AccessFlagBits2::eTransferRead ||
	                                access == vk::AccessFlagBits2::eTransferWrite
	                            ? vk::PipelineStageFlagBits2::eTransfer
	                            : vk::PipelineStageFlagBits2::eAllCommands;
	constexpr auto writes = vk::AccessFlagBits2::eTransferWrite |
	                        vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eMemoryWrite;
	if (image.state.layout == layout && image.state.access_mask == access &&
	    !static_cast<bool>(image.state.access_mask & writes)) {
		return;
	}
	vk::ImageMemoryBarrier2 barrier {};
	barrier.srcStageMask                    = image.state.pl_stage;
	barrier.srcAccessMask                   = image.state.access_mask;
	barrier.dstStageMask                    = stage;
	barrier.dstAccessMask                   = access;
	barrier.oldLayout                       = image.state.layout;
	barrier.newLayout                       = layout;
	barrier.srcQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	barrier.image                           = image.image;
	barrier.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
	barrier.subresourceRange.baseMipLevel   = 0;
	barrier.subresourceRange.levelCount     = VK_REMAINING_MIP_LEVELS;
	barrier.subresourceRange.baseArrayLayer = 0;
	barrier.subresourceRange.layerCount     = VK_REMAINING_ARRAY_LAYERS;
	vk::DependencyInfo dependency {};
	dependency.imageMemoryBarrierCount = 1;
	dependency.pImageMemoryBarriers    = &barrier;
	command.pipelineBarrier2(dependency);
	image.state = {stage, access, layout};
	image.subresource_states.clear();
}

static std::atomic<uint64_t> g_picture_serial {0};

void Presenter::Frame::CopyFrom(CommandBuffer& command_buffer, Image& source) {
	serial = g_picture_serial.fetch_add(1, std::memory_order_relaxed) + 1;
	command_buffer.EndRendering();
	auto command = command_buffer.Handle();
	source.Transit(vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead, {},
	               command);
	Transit(command, vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite);
	vk::ImageCopy copy {};
	copy.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, source.backing.layers};
	copy.dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, image.layers};
	copy.extent         = {std::min(source.backing.extent.width, image.extent.width),
	                       std::min(source.backing.extent.height, image.extent.height), 1};
	EXIT_IF(copy.srcSubresource.layerCount != copy.dstSubresource.layerCount);
	command.copyImage(source.backing.image, vk::ImageLayout::eTransferSrcOptimal, image.image,
	                  vk::ImageLayout::eTransferDstOptimal, copy);
}

void Presenter::Frame::Clear(CommandBuffer& command_buffer, const vk::ClearColorValue& color) {
	serial = g_picture_serial.fetch_add(1, std::memory_order_relaxed) + 1;
	command_buffer.EndRendering();
	auto command = command_buffer.Handle();
	Transit(command, vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite);
	const vk::ImageSubresourceRange range {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	command.clearColorImage(image.image, vk::ImageLayout::eTransferDstOptimal, &color, 1, &range);
}

// KYTY_ACQUIRE_FENCE=1: the present thread waits until the window gives its image back, not the card. The window copy is
// submitted to the queue of the game's own work: a wait there (the image is held by Windows or the driver) also holds
// everything submitted after it. Default 0 = the card waits. Not with frame generation (Streamline owns the swapchain).
static bool AcquireFence() {
	static const bool on = [] {
		const char* value = std::getenv("KYTY_ACQUIRE_FENCE");
		return value != nullptr && value[0] == '1';
	}();
	return on;
}

class Swapchain final {
public:
	// Busy: the window has no free image yet (KYTY_ACQUIRE_FENCE); this frame is not presented.
	enum class Status : uint8_t { Success, Recreate, SurfaceLost, Busy };

	explicit Swapchain(WindowContext& window): m_window(window) {}
	~Swapchain();
	KYTY_CLASS_NO_COPY(Swapchain);

	void                 Create();
	void                 Recreate(bool surface_lost = false);
	[[nodiscard]] bool   NeedsResize();
	[[nodiscard]] Status AcquireNextImage(CommandScheduler& scheduler);
	[[nodiscard]] bool   PrepareSystemOverlay();
	void     RecordPresentCommands(CommandBuffer& command, Presenter::Frame* source,
	                               const Presenter::Layer& overlay, bool draw_system_overlay);
	uint64_t Submit(CommandScheduler& scheduler);
	[[nodiscard]] Status Present();

	[[nodiscard]] uint32_t ImageCount() const noexcept {
		return static_cast<uint32_t>(m_images.size());
	}
	// KYTY_MINIMIZE_GUARD: the window is minimized and Windows reports a 0x0 surface, so this
	// frame is not presented (the guest flip still completes, like a dropped frame).
	[[nodiscard]] bool SkipWhileMinimized();
	[[nodiscard]] vk::Format Format() const noexcept { return m_format; }
	[[nodiscard]] bool IsHdrSupported() const noexcept { return m_hdr_supported.load(); }
	[[nodiscard]] vk::Extent2D Extent() const noexcept { return m_extent; }
	bool SetHdr(bool hdr) {
		const bool changed = m_hdr_active != (hdr && IsHdrSupported());
		m_hdr_requested = hdr;
		return changed;
	}

private:
	vk::SurfaceFormatKHR SelectFormat();
	void Destroy();
	[[nodiscard]] bool   WaitForAcquired();
	void DrawOverlay(vk::CommandBuffer command, const Presenter::Layer& layer);

	WindowContext&   m_window;
	vk::SwapchainKHR m_handle = nullptr;
	vk::Format       m_format = vk::Format::eUndefined;
	std::atomic_bool m_hdr_supported {false};
	bool             m_hdr_requested = false;
	bool             m_hdr_active    = false;
	vk::Extent2D     m_extent {};
	// Drawable pixel size observed when this swapchain was created.
	vk::Extent2D                   m_window_extent {};
	std::vector<vk::Image>         m_images;
	std::vector<vk::ImageView>     m_image_views;
	std::vector<vk::Semaphore>     m_image_acquired;
	std::vector<uint64_t>          m_image_acquired_ticks;
	std::vector<vk::Semaphore>     m_render_complete;
	// KYTY_ACQUIRE_FENCE: signalled with m_image_acquired, so the present thread and not the card waits.
	std::vector<vk::Fence>         m_acquire_fences;
	std::vector<vk::Fence>         m_acquire_retired; // given up after a second, destroyed with the swapchain
	bool                           m_acquire_pending  = false; // an acquired image is not free yet
	bool                           m_acquire_drops    = false; // present mode without a queue: drop instead of waiting long
	uint64_t                       m_acquire_start_ns = 0;
	std::unique_ptr<SystemOverlay> m_system_overlay;
	vk::DescriptorSetLayout        m_overlay_descriptors = nullptr;
	vk::PipelineLayout             m_overlay_layout      = nullptr;
	vk::Pipeline                   m_overlay_pipeline    = nullptr;
	vk::Sampler                    m_overlay_sampler     = nullptr;
	std::vector<std::unique_ptr<Fsr1>> m_fsr1;
	std::string m_fsr1_status;
	// Where the game image goes this frame (presentRect.h): the whole image, or a centred 16:9 box with bars.
	vk::Rect2D  m_content {};
	std::string m_content_status;
	uint32_t                       m_image_index         = static_cast<uint32_t>(-1);
	uint32_t                       m_frame_index         = 0;
};

struct Presenter::Impl {
	explicit Impl(WindowContext& owner)
	    : renderer(*owner.render_context), window(owner), swapchain(owner),
	      present_scheduler(renderer, owner.graphic_ctx), frames(owner, present_scheduler) {
		EXIT_IF(owner.render_context == nullptr);
		swapchain.Create();
		frames.Initialize(swapchain.ImageCount(), swapchain.Format());
	}

	void RecoverSwapchain(Swapchain::Status status) {
		// Frame generation off before any other recreate (DLSS-G guide: off before window changes).
		FrameGen::BeforeOutsideRecreate();
		LOGF("Recovering Vulkan swapchain%s\n",
		     status == Swapchain::Status::SurfaceLost ? " and surface" : "");
		Common::DebugCounters::Add(Common::DebugCounters::Counter::SwapchainRecreations);
		swapchain.Recreate(status == Swapchain::Status::SurfaceLost);
		frames.SetFormat(swapchain.Format());
	}

	Image& ResolveSurface(const ImageInfo& info) {
		TextureCache::ImageDesc desc {};
		desc.info                  = info;
		desc.view_info.format      = info.pixel_format;
		desc.view_info.type        = vk::ImageViewType::e2D;
		desc.view_info.aspect      = vk::ImageAspectFlagBits::eColor;
		desc.view_info.base_level  = 0;
		desc.view_info.level_count = 1;
		desc.view_info.base_layer  = 0;
		desc.view_info.layer_count = 1;
		desc.view_info.usage       = vk::ImageUsageFlagBits::eTransferSrc;
		desc.type                  = TextureCache::BindingType::VideoOut;

		auto&      cache      = renderer.GetTextureCache();
		const auto image_id   = cache.FindImage(desc);
		auto&      image      = cache.GetImage(image_id);
		image.usage.video_out = true;
		cache.UpdateImage(image_id);
		return image;
	}
	void Present();

	RenderContext&        renderer;
	WindowContext&        window;
	Swapchain             swapchain;
	CommandScheduler      present_scheduler;
	FramePool             frames;
	Common::Mutex         present_mutex;
	std::array<Layer, 2>  layers {};
	std::atomic<uint64_t> presented_overlay_revision {0};
};

vk::SurfaceFormatKHR Swapchain::SelectFormat() {
	const auto& formats    = m_window.surface_capabilities.formats;
	auto&       graphics   = m_window.graphic_ctx;
	const auto  hdr_format = std::ranges::find_if(formats, [&](const auto& candidate) {
		return candidate.colorSpace == vk::ColorSpaceKHR::eHdr10St2084EXT &&
		       IsHdrSwapchainFormat(candidate.format) &&
		       static_cast<bool>(
		           graphics.GetFormatProperties(candidate.format).optimalTilingFeatures &
		           vk::FormatFeatureFlagBits::eBlitDst);
	});
	m_hdr_supported        = Config::HdrEnabled() && hdr_format != formats.end();
	m_hdr_active           = m_hdr_requested && IsHdrSupported();
	if (m_hdr_active) {
		return *hdr_format;
	}
	if (Config::HdrEnabled() && !IsHdrSupported()) {
		LOGF("HDR10 surface unavailable; using SDR output\n");
	}
	if (formats.size() == 1 && formats.front().format == vk::Format::eUndefined) {
		return {vk::Format::eR8G8B8A8Unorm, vk::ColorSpaceKHR::eSrgbNonlinear};
	}
	for (const auto& candidate: formats) {
		if (candidate.colorSpace != vk::ColorSpaceKHR::eSrgbNonlinear) {
			continue;
		}
		switch (candidate.format) {
			case vk::Format::eB8G8R8A8Unorm:
			case vk::Format::eR8G8B8A8Unorm: return candidate;
			default: break;
		}
	}
	EXIT("no supported UNORM swapchain format\n");
}

void Swapchain::Create() {
	auto& graphics = m_window.graphic_ctx;
	EXIT_IF(graphics.device == nullptr);
	EXIT_IF(m_window.surface == nullptr);

	// Capture the size before querying surface capabilities. If the window changes
	// during creation, the next presentation will detect the newer size.
	{
		Common::LockGuard lock(m_window.mutex);
		m_window_extent = {graphics.screen_width, graphics.screen_height};
	}
	EXIT_IF(m_window_extent.width == 0);
	EXIT_IF(m_window_extent.height == 0);
	m_window.RefreshSurfaceCapabilities();
	const auto& surface = m_window.surface_capabilities;
	EXIT_NOT_IMPLEMENTED(surface.formats.empty());

	m_extent = surface.capabilities.currentExtent;
	if (m_extent.width == std::numeric_limits<uint32_t>::max()) {
		m_extent.width =
		    std::clamp(m_window_extent.width, surface.capabilities.minImageExtent.width,
		               surface.capabilities.maxImageExtent.width);
		m_extent.height =
		    std::clamp(m_window_extent.height, surface.capabilities.minImageExtent.height,
		               surface.capabilities.maxImageExtent.height);
	}
	// KYTY_SWAPCHAIN_EXTRA_IMAGES=<0-3>: more window images (default 0).
	static const uint32_t extra_images = [] {
		const char* value = std::getenv("KYTY_SWAPCHAIN_EXTRA_IMAGES");
		return value == nullptr ? 0u : static_cast<uint32_t>(std::clamp(std::atoi(value), 0, 3));
	}();
	uint32_t image_count = surface.capabilities.minImageCount + 1 + extra_images;
	if (surface.capabilities.maxImageCount != 0) {
		image_count = std::min(image_count, surface.capabilities.maxImageCount);
	}
	const auto transform =
	    surface.capabilities.supportedTransforms & vk::SurfaceTransformFlagBitsKHR::eIdentity
	        ? vk::SurfaceTransformFlagBitsKHR::eIdentity
	        : surface.capabilities.currentTransform;
	const auto composite =
	    surface.capabilities.supportedCompositeAlpha & vk::CompositeAlphaFlagBitsKHR::eOpaque
	        ? vk::CompositeAlphaFlagBitsKHR::eOpaque
	        : vk::CompositeAlphaFlagBitsKHR::eInherit;

	const auto format = SelectFormat();
	m_format                      = format.format;
	const auto swapchain_features = graphics.GetFormatProperties(m_format).optimalTilingFeatures;
	if (!static_cast<bool>(swapchain_features & vk::FormatFeatureFlagBits::eBlitDst)) {
		EXIT("swapchain format cannot be a blit destination: format=%d\n",
		     static_cast<int>(m_format));
	}
	// Minimized on Windows: currentExtent is 0x0 and no swapchain can be made. Stay without one
	// (ImageCount() == 0, so Present retries) until the window has a size again (upstream a2ea94e9).
	if (MinimizeGuard() && (m_extent.width == 0 || m_extent.height == 0)) {
		PrintNoSwapchain(m_extent.width, m_extent.height);
		return;
	}

	vk::SwapchainCreateInfoKHR create_info {};
	create_info.sType            = vk::StructureType::eSwapchainCreateInfoKHR;
	create_info.surface          = m_window.surface;
	create_info.minImageCount    = image_count;
	create_info.imageFormat      = format.format;
	create_info.imageColorSpace  = format.colorSpace;
	create_info.imageExtent      = m_extent;
	create_info.imageArrayLayers = 1;
	create_info.imageUsage =
	    vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferDst;
	create_info.imageSharingMode = vk::SharingMode::eExclusive;
	create_info.preTransform     = transform;
	create_info.compositeAlpha   = composite;
	switch (Config::GetPresentMode()) {
		case Config::PresentMode::Mailbox:
			create_info.presentMode = vk::PresentModeKHR::eMailbox;
			break;
		case Config::PresentMode::Immediate:
			create_info.presentMode = vk::PresentModeKHR::eImmediate;
			break;
		case Config::PresentMode::Fifo:
		default: create_info.presentMode = vk::PresentModeKHR::eFifo; break;
	}
	const auto available = [&](vk::PresentModeKHR mode) {
		return std::find(surface.present_modes.begin(), surface.present_modes.end(), mode) !=
		       surface.present_modes.end();
	};
	// Frame generation does not run with FIFO on Vulkan: mailbox, else immediate, while it is on.
	create_info.presentMode = static_cast<vk::PresentModeKHR>(FrameGen::AdjustPresentMode(
	    static_cast<VkPresentModeKHR>(create_info.presentMode), available(vk::PresentModeKHR::eMailbox),
	    available(vk::PresentModeKHR::eImmediate)));
	if (create_info.presentMode == vk::PresentModeKHR::eMailbox && !available(create_info.presentMode) &&
	    available(vk::PresentModeKHR::eImmediate)) {
		// No Mailbox on AMD under Windows: there FIFO (and FIFO latest ready) blocked every present
		// until the monitor's refresh, and the game's flips with it (NHL 27 played at exactly 60 fps
		// on a 60 Hz monitor; Immediate: 61-78). A window the desktop composes does not tear.
		create_info.presentMode = vk::PresentModeKHR::eImmediate;
	}
	if (!available(create_info.presentMode)) {
		LOGF("warning: requested present mode is unavailable; falling back to Fifo\n");
		create_info.presentMode = vk::PresentModeKHR::eFifo;
	}
	{
		std::string modes;
		for (const auto mode: surface.present_modes) {
			modes += " " + vk::to_string(mode);
		}
		std::printf("NHL27VIDEO: swapchain present mode %s (available:%s) %ux%u\n",
		            vk::to_string(create_info.presentMode).c_str(), modes.c_str(), m_extent.width, m_extent.height);
		std::fflush(stdout);
	}
	m_acquire_drops = create_info.presentMode != vk::PresentModeKHR::eFifo &&
	                  create_info.presentMode != vk::PresentModeKHR::eFifoRelaxed;
	create_info.clipped = VK_TRUE;
	RequireVulkanSuccess(graphics.device.createSwapchainKHR(&create_info, nullptr, &m_handle),
	                     "vkCreateSwapchainKHR");
	EXIT_IF(m_handle == nullptr);
	// Brackets the call above: a tester log (2026-11-10) ended right after the present-mode line with no error block.
	std::printf("NHL27VIDEO: swapchain created\n");
	std::fflush(stdout);
	LOGF("Vulkan presentation: %s\n", m_hdr_active ? "HDR10 (PQ)" : "SDR");

	m_images = EnumerateVulkan<vk::Image>(
	    "vkGetSwapchainImagesKHR", [&](uint32_t* count, vk::Image* images) {
		    return graphics.device.getSwapchainImagesKHR(m_handle, count, images);
	    });
	EXIT_NOT_IMPLEMENTED(m_images.empty());

	m_image_views.resize(m_images.size());
	for (size_t i = 0; i < m_images.size(); i++) {
		vk::ImageViewCreateInfo view {};
		view.sType                           = vk::StructureType::eImageViewCreateInfo;
		view.image                           = m_images[i];
		view.viewType                        = vk::ImageViewType::e2D;
		view.format                          = m_format;
		view.components                      = {};
		view.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
		view.subresourceRange.baseArrayLayer = 0;
		view.subresourceRange.baseMipLevel   = 0;
		view.subresourceRange.layerCount     = 1;
		view.subresourceRange.levelCount     = 1;
		RequireVulkanSuccess(graphics.device.createImageView(&view, nullptr, &m_image_views[i]),
		                     "vkCreateImageView");
		EXIT_IF(m_image_views[i] == nullptr);
	}

	vk::SemaphoreCreateInfo semaphore_info {};
	semaphore_info.sType = vk::StructureType::eSemaphoreCreateInfo;
	m_image_acquired.resize(m_images.size());
	m_image_acquired_ticks.assign(m_images.size(), 0);
	m_render_complete.resize(m_images.size());
	for (size_t i = 0; i < m_images.size(); i++) {
		RequireVulkanSuccess(
		    graphics.device.createSemaphore(&semaphore_info, nullptr, &m_image_acquired[i]),
		    "create swapchain image-acquired semaphore");
		RequireVulkanSuccess(
		    graphics.device.createSemaphore(&semaphore_info, nullptr, &m_render_complete[i]),
		    "create swapchain render-complete semaphore");
	}
	if (AcquireFence()) {
		vk::FenceCreateInfo fence_info {};
		m_acquire_fences.resize(m_images.size());
		for (auto& fence: m_acquire_fences) {
			RequireVulkanSuccess(graphics.device.createFence(&fence_info, nullptr, &fence),
			                     "create swapchain acquire fence");
		}
	}
	m_acquire_pending = false;
	m_image_index = static_cast<uint32_t>(-1);
	m_frame_index = 0;
}

Swapchain::~Swapchain() {
	Destroy();
}

void Swapchain::Destroy() {
	if (m_handle == nullptr && m_image_acquired.empty() && m_render_complete.empty() &&
	    m_image_views.empty()) {
		return;
	}
	auto& graphics = m_window.graphic_ctx;

	{
		Common::LockGuard queue_lock(graphics.queue_mutex);
		RequireVulkanSuccess(FrameGen::WaitBeforeSwapchainDestroy(graphics.device, graphics.queue),
		                     "wait for swapchain queue");
	}
	if (m_acquire_pending && m_frame_index < m_acquire_fences.size()) {
		// The window may still signal the semaphore and the fence: wait, at most one second.
		(void)graphics.device.waitForFences(1, &m_acquire_fences[m_frame_index], VK_TRUE, 1000000000ull);
		m_acquire_pending = false;
	}
	for (const auto fence: m_acquire_fences) {
		if (fence != nullptr) {
			graphics.device.destroyFence(fence, nullptr);
		}
	}
	for (const auto fence: m_acquire_retired) {
		(void)graphics.device.waitForFences(1, &fence, VK_TRUE, 1000000000ull);
		graphics.device.destroyFence(fence, nullptr);
	}
	m_acquire_fences.clear();
	m_acquire_retired.clear();
	m_fsr1.clear();
	m_fsr1_status.clear();
	if (m_system_overlay != nullptr) {
		m_system_overlay->ReleaseVulkan();
	}
	graphics.device.destroyPipeline(m_overlay_pipeline, nullptr);
	graphics.device.destroyPipelineLayout(m_overlay_layout, nullptr);
	graphics.device.destroyDescriptorSetLayout(m_overlay_descriptors, nullptr);
	graphics.device.destroySampler(m_overlay_sampler, nullptr);
	m_overlay_pipeline    = nullptr;
	m_overlay_layout      = nullptr;
	m_overlay_descriptors = nullptr;
	m_overlay_sampler     = nullptr;

	for (const auto semaphore: m_image_acquired) {
		if (semaphore != nullptr) {
			graphics.device.destroySemaphore(semaphore, nullptr);
		}
	}
	for (const auto semaphore: m_render_complete) {
		if (semaphore != nullptr) {
			graphics.device.destroySemaphore(semaphore, nullptr);
		}
	}
	for (const auto view: m_image_views) {
		if (view != nullptr) {
			graphics.device.destroyImageView(view, nullptr);
		}
	}
	if (m_handle != nullptr) {
		graphics.device.destroySwapchainKHR(m_handle, nullptr);
	}

	m_handle        = nullptr;
	m_format        = vk::Format::eUndefined;
	m_extent        = {};
	m_window_extent = {};
	m_image_index   = static_cast<uint32_t>(-1);
	m_frame_index   = 0;
	m_images.clear();
	m_image_views.clear();
	m_image_acquired.clear();
	m_image_acquired_ticks.clear();
	m_render_complete.clear();
}

bool Swapchain::SkipWhileMinimized() {
	static bool  skipping = false;
	bool         skip     = false;
	vk::Extent2D extent {};
	if (MinimizeGuard() && Common::FreezeDump::IsMinimized()) {
		// The flag alone could be stale (a missed restore event): skip only while the surface is 0x0.
		m_window.RefreshSurfaceCapabilities();
		extent = m_window.surface_capabilities.capabilities.currentExtent;
		skip   = extent.width == 0 || extent.height == 0;
	}
	if (skip != skipping) {
		skipping = skip;
		std::printf("NHL27MINIMIZE: presentation %s (surface %ux%u)\n", skip ? "paused" : "running",
		            extent.width, extent.height);
		std::fflush(stdout);
	}
	return skip;
}

void Swapchain::Recreate(bool surface_lost) {
	Destroy();
	if (surface_lost) {
#if defined(__APPLE__)
		// Surface recreation goes through SDL_Vulkan_CreateSurface, which touches the
		// window's view/layer and must run on the main thread on macOS.
		EXIT_IF(!SDL_RunOnMainThread(
		    [](void* window) { static_cast<WindowContext*>(window)->RecreateSurface(); }, &m_window,
		    true));
#else
		m_window.RecreateSurface();
#endif
	}
	Create();
}

bool Swapchain::NeedsResize() {
	Common::LockGuard lock(m_window.mutex);
	// The window reported its new size late: the swapchain was already made with it. At start this is the normal
	// case (made at the size of the maximized window, the size event comes later). A useless recreate there locked up
	// the NVIDIA driver (621.14) in vkDestroySwapchainKHR in about one start of ten: no picture, no end.
	if (m_handle != nullptr && m_window.graphic_ctx.screen_width == m_extent.width &&
	    m_window.graphic_ctx.screen_height == m_extent.height) {
		m_window_extent = m_extent;
	}
	return m_window_extent.width != m_window.graphic_ctx.screen_width ||
	       m_window_extent.height != m_window.graphic_ctx.screen_height;
}

// The image of the last vkAcquireNextImageKHR call is free (its fence is signalled; the fence is reset). Present modes
// without a queue wait KYTY_ACQUIRE_WAIT_MS (default 8) and then say no: this frame is dropped and the next one takes
// the image. Present modes with a queue wait up to a second and then leave the wait to the card, as without the fence.
bool Swapchain::WaitForAcquired() {
	static const uint64_t wait_ms = [] {
		const char* value = std::getenv("KYTY_ACQUIRE_WAIT_MS");
		return value == nullptr ? uint64_t {8} : static_cast<uint64_t>(std::clamp(std::atoi(value), 0, 1000));
	}();
	const auto fence  = m_acquire_fences[m_frame_index];
	const auto result = m_window.graphic_ctx.device.waitForFences(
	    1, &fence, VK_TRUE, m_acquire_drops ? wait_ms * 1000000ull : 1000000000ull);
	if (result != vk::Result::eSuccess && result != vk::Result::eTimeout) {
		ReportIfDeviceLost(m_window.graphic_ctx, result, "wait for window image");
		EXIT("wait for window image failed: %s\n", vk::to_string(result).c_str());
	}
	static uint32_t lines   = 0;
	static uint32_t dropped = 0;
	const auto      ms      = static_cast<double>(Common::HopTrace::NowNs() - m_acquire_start_ns) / 1e6;
	if (result == vk::Result::eTimeout && m_acquire_drops) {
		dropped++;
		return false;
	}
	if (ms >= 4.0 && (++lines <= 200 || lines % 20 == 0)) {
		std::printf("NHL27ACQUIRE: n=%u ms=%.1f timeout=%d frame=%u image=%u dropped=%u\n", lines, ms,
		            result == vk::Result::eTimeout ? 1 : 0, m_frame_index, m_image_index, dropped);
		std::fflush(stdout);
	}
	if (result == vk::Result::eSuccess) {
		RequireVulkanSuccess(m_window.graphic_ctx.device.resetFences(1, &fence), "reset window image fence");
	} else {
		// Still not signalled: a fence that is used cannot be used again, so this slot gets a new one.
		vk::FenceCreateInfo fence_info {};
		vk::Fence           replacement;
		RequireVulkanSuccess(m_window.graphic_ctx.device.createFence(&fence_info, nullptr, &replacement),
		                     "create swapchain acquire fence");
		m_acquire_retired.push_back(fence);
		m_acquire_fences[m_frame_index] = replacement;
	}
	m_acquire_pending = false;
	return true;
}

Swapchain::Status Swapchain::AcquireNextImage(CommandScheduler& scheduler) {
	EXIT_IF(m_handle == nullptr || m_frame_index >= m_image_acquired.size());
	if (m_acquire_pending) {
		const Common::HopTrace::AcquireScope acquire;
		return WaitForAcquired() ? Status::Success : Status::Busy;
	}
	const bool use_fence = !m_acquire_fences.empty() && !FrameGen::Active();
	// Repeated frames can wrap the semaphore ring without acquiring a new source frame.
	// Wait for the submission that consumed this slot before signaling it again.
	scheduler.Wait(m_image_acquired_ticks[m_frame_index]);
	m_image_index     = static_cast<uint32_t>(-1);
	m_acquire_start_ns = Common::HopTrace::NowNs();
	const auto result = [this, use_fence] {
		const Common::HopTrace::AcquireScope acquire;
		return m_window.graphic_ctx.device.acquireNextImageKHR(
		    m_handle, std::numeric_limits<uint64_t>::max(), m_image_acquired[m_frame_index],
		    use_fence ? m_acquire_fences[m_frame_index] : vk::Fence(nullptr), &m_image_index);
	}();
	m_acquire_pending = use_fence && (result == vk::Result::eSuccess || result == vk::Result::eSuboptimalKHR);
	switch (result) {
		case vk::Result::eSuccess: break;
		case vk::Result::eSuboptimalKHR:
			LOGF("vkAcquireNextImageKHR returned vk::Result::eSuboptimalKHR\n");
			return Status::Recreate;
		case vk::Result::eErrorOutOfDateKHR:
			LOGF("vkAcquireNextImageKHR returned vk::Result::eErrorOutOfDateKHR\n");
			return Status::Recreate;
		case vk::Result::eErrorUnknown:
			LOGF("vkAcquireNextImageKHR returned vk::Result::eErrorUnknown\n");
			return Status::Recreate;
		case vk::Result::eErrorSurfaceLostKHR:
			LOGF("vkAcquireNextImageKHR returned vk::Result::eErrorSurfaceLostKHR\n");
			return Status::SurfaceLost;
		default:
			ReportIfDeviceLost(m_window.graphic_ctx, result, "vkAcquireNextImageKHR");
			EXIT("vkAcquireNextImageKHR failed: %s\n", vk::to_string(result).c_str());
	}
	EXIT_IF(m_image_index >= m_images.size());
	if (m_acquire_pending) {
		const Common::HopTrace::AcquireScope acquire;
		return WaitForAcquired() ? Status::Success : Status::Busy;
	}
	return Status::Success;
}

bool Swapchain::PrepareSystemOverlay() {
	if (m_system_overlay == nullptr) {
		m_system_overlay = std::make_unique<SystemOverlay>(m_window.graphic_ctx);
	}
	return m_system_overlay->PrepareFrame(m_extent, m_format, ImageCount());
}

void Swapchain::DrawOverlay(vk::CommandBuffer command, const Presenter::Layer& layer) {
	auto device = m_window.graphic_ctx.device;
	if (m_overlay_pipeline == nullptr) {
		vk::SamplerCreateInfo sampler {};
		sampler.magFilter    = vk::Filter::eLinear;
		sampler.minFilter    = vk::Filter::eLinear;
		sampler.addressModeU = vk::SamplerAddressMode::eClampToEdge;
		sampler.addressModeV = vk::SamplerAddressMode::eClampToEdge;
		sampler.addressModeW = vk::SamplerAddressMode::eClampToEdge;
		RequireVulkanSuccess(device.createSampler(&sampler, nullptr, &m_overlay_sampler),
		                     "create video-out overlay sampler");
		const vk::DescriptorSetLayoutBinding binding {0, vk::DescriptorType::eCombinedImageSampler,
		                                              1, vk::ShaderStageFlagBits::eFragment};
		vk::DescriptorSetLayoutCreateInfo    descriptors {};
		descriptors.flags        = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
		descriptors.bindingCount = 1;
		descriptors.pBindings    = &binding;
		RequireVulkanSuccess(
		    device.createDescriptorSetLayout(&descriptors, nullptr, &m_overlay_descriptors),
		    "create video-out overlay descriptor layout");
		const vk::PushConstantRange alpha {vk::ShaderStageFlagBits::eFragment, 0, sizeof(uint32_t)};
		vk::PipelineLayoutCreateInfo layout {};
		layout.setLayoutCount         = 1;
		layout.pSetLayouts            = &m_overlay_descriptors;
		layout.pushConstantRangeCount = 1;
		layout.pPushConstantRanges    = &alpha;
		RequireVulkanSuccess(device.createPipelineLayout(&layout, nullptr, &m_overlay_layout),
		                     "create video-out overlay pipeline layout");
		const auto vertex   = CompileSPV(GPU_BLIT_FS_TRIANGLE_SPV, device);
		const auto fragment = CompileSPV(GPU_VIDEO_OUT_OVERLAY_SPV, device);
		std::array<vk::PipelineShaderStageCreateInfo, 2> stages {};
		stages[0].stage  = vk::ShaderStageFlagBits::eVertex;
		stages[0].module = vertex;
		stages[0].pName  = "main";
		stages[1].stage  = vk::ShaderStageFlagBits::eFragment;
		stages[1].module = fragment;
		stages[1].pName  = "main";
		vk::PipelineVertexInputStateCreateInfo   vertex_input {};
		vk::PipelineInputAssemblyStateCreateInfo assembly {};
		assembly.topology = vk::PrimitiveTopology::eTriangleList;
		vk::PipelineViewportStateCreateInfo viewport {};
		viewport.viewportCount = 1;
		viewport.scissorCount  = 1;
		vk::PipelineRasterizationStateCreateInfo rasterization {};
		rasterization.lineWidth = 1.0f;
		vk::PipelineMultisampleStateCreateInfo multisample {};
		multisample.rasterizationSamples = vk::SampleCountFlagBits::e1;
		vk::PipelineColorBlendAttachmentState attachment {};
		attachment.blendEnable         = VK_TRUE;
		attachment.srcColorBlendFactor = vk::BlendFactor::eOne;
		attachment.dstColorBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha;
		attachment.srcAlphaBlendFactor = vk::BlendFactor::eOne;
		attachment.dstAlphaBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha;
		attachment.colorWriteMask = vk::ColorComponentFlagBits::eR |
		                            vk::ColorComponentFlagBits::eG |
		                            vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
		vk::PipelineColorBlendStateCreateInfo blend {};
		blend.attachmentCount = 1;
		blend.pAttachments    = &attachment;
		const std::array dynamic_states {vk::DynamicState::eViewport, vk::DynamicState::eScissor};
		vk::PipelineDynamicStateCreateInfo dynamic {};
		dynamic.dynamicStateCount = static_cast<uint32_t>(dynamic_states.size());
		dynamic.pDynamicStates    = dynamic_states.data();
		vk::PipelineRenderingCreateInfo rendering {};
		rendering.colorAttachmentCount    = 1;
		rendering.pColorAttachmentFormats = &m_format;
		vk::GraphicsPipelineCreateInfo create {};
		create.pNext               = &rendering;
		create.stageCount          = static_cast<uint32_t>(stages.size());
		create.pStages             = stages.data();
		create.pVertexInputState   = &vertex_input;
		create.pInputAssemblyState = &assembly;
		create.pViewportState      = &viewport;
		create.pRasterizationState = &rasterization;
		create.pMultisampleState   = &multisample;
		create.pColorBlendState    = &blend;
		create.pDynamicState       = &dynamic;
		create.layout              = m_overlay_layout;
		RequireVulkanSuccess(
		    device.createGraphicsPipelines(nullptr, 1, &create, nullptr, &m_overlay_pipeline),
		    "create video-out overlay pipeline");
		device.destroyShaderModule(fragment, nullptr);
		device.destroyShaderModule(vertex, nullptr);
	}
	auto& frame = *layer.frame;
	if (frame.view == nullptr) {
		vk::ImageViewCreateInfo view {};
		view.image            = frame.image.image;
		view.viewType         = vk::ImageViewType::e2D;
		view.format           = frame.image.format;
		view.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
		RequireVulkanSuccess(device.createImageView(&view, nullptr, &frame.view),
		                     "create video-out overlay image view");
	}
	const vk::DescriptorImageInfo image {m_overlay_sampler, frame.view,
	                                     vk::ImageLayout::eShaderReadOnlyOptimal};
	vk::WriteDescriptorSet        write {};
	write.dstBinding      = 0;
	write.descriptorCount = 1;
	write.descriptorType  = vk::DescriptorType::eCombinedImageSampler;
	write.pImageInfo      = &image;
	command.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, m_overlay_layout, 0, 1, &write);
	const uint32_t flags = (layer.premultiplied_alpha ? 1u : 0u) |
	                       (m_hdr_active ? 2u : 0u) | (frame.hdr ? 4u : 0u) |
	                       (frame.image.format == vk::Format::eR16G16B16A16Sfloat ? 8u : 0u);
	command.pushConstants(m_overlay_layout, vk::ShaderStageFlagBits::eFragment, 0,
	                      sizeof(flags), &flags);
	command.bindPipeline(vk::PipelineBindPoint::eGraphics, m_overlay_pipeline);
	vk::RenderingAttachmentInfo attachment {};
	attachment.imageView   = m_image_views[m_image_index];
	attachment.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
	attachment.loadOp      = vk::AttachmentLoadOp::eLoad;
	attachment.storeOp     = vk::AttachmentStoreOp::eStore;
	vk::RenderingInfo rendering {};
	rendering.renderArea.extent    = m_extent;
	rendering.layerCount           = 1;
	rendering.colorAttachmentCount = 1;
	rendering.pColorAttachments    = &attachment;
	command.beginRendering(&rendering);
	// The game's overlay plane goes where the game image went (the 16:9 box when the window has bars).
	const vk::Rect2D   scissor = m_content.extent.width != 0 ? m_content : vk::Rect2D {{0, 0}, m_extent};
	const vk::Viewport viewport {static_cast<float>(scissor.offset.x), static_cast<float>(scissor.offset.y),
	                             static_cast<float>(scissor.extent.width), static_cast<float>(scissor.extent.height),
	                             0.0f, 1.0f};
	command.setViewport(0, 1, &viewport);
	command.setScissor(0, 1, &scissor);
	command.draw(3, 1, 0, 0);
	command.endRendering();
}

// DLSS 5 (KYTY_DLSS5=1, dlss5Pass.h): the player's own model on the presented picture. Nothing
// unless the switch is on; a null image means present the source as before.
[[gnu::noinline]] static Dlss5::PresentResult RecordDlss5(CommandBuffer& command, Presenter::Frame& source,
                                                          bool hdr_active, vk::Format target, vk::Extent2D box,
                                                          GraphicContext& graphics) {
	if (!Dlss5::Active()) {
		return {};
	}
	auto vk_command = command.Handle();
	source.Transit(vk_command, vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead);
	Dlss5::PresentSource input;
	input.image         = static_cast<VkImage>(source.image.image);
	input.format        = static_cast<VkFormat>(source.image.format);
	input.extent        = VkExtent2D {source.image.extent.width, source.image.extent.height};
	input.serial        = source.serial;
	input.hdr           = source.hdr || hdr_active;
	input.blank         = source.blank;
	input.target_format = static_cast<VkFormat>(target);
	input.box           = VkExtent2D {box.width, box.height};
	const auto result  = Dlss5::RecordPresent(graphics, static_cast<VkCommandBuffer>(vk_command.Direct()), input);
	if (result.image != VK_NULL_HANDLE) {
		// The model's commands leave pipeline and dynamic state undefined for the overlay draw.
		command.InvalidateDynamicState();
	}
	return result;
}

// DLSS 5 ran on this picture, so the sharpening pass did not: say so (Faceoff reads the last status).
[[gnu::noinline]] static void NoteFsr1SkippedForDlss5(std::string& status) {
	static const std::string skipped = "skipped (DLSS 5 ran instead)";
	if (status != skipped) {
		std::printf("NHL27FSR version=1 status=%s\n", skipped.c_str());
		std::fflush(stdout);
		status = skipped;
	}
}

void Swapchain::RecordPresentCommands(CommandBuffer& command, Presenter::Frame* source,
                                      const Presenter::Layer& overlay, bool draw_system_overlay) {
	EXIT_IF(m_image_index >= m_images.size());
	// The overlay pipeline replaces any dynamic state draws set in this command buffer.
	command.InvalidateDynamicState();
	auto       vk_command      = command.Handle();
	const bool draw_overlay    = overlay.frame != nullptr;
	const bool draw_attachment = draw_overlay || draw_system_overlay;
	vk::Image blit_source = source ? source->image.image : vk::Image {};
	vk::Extent2D blit_extent = source ? vk::Extent2D {source->image.extent.width, source->image.extent.height} : vk::Extent2D {};
	// Keep the game's aspect (16:9) in a window of another shape: a centred box, black bars (presentRect.h).
	const PresentRect content = ComputePresentRect(m_extent.width, m_extent.height, blit_extent.width,
	                                               blit_extent.height, PresentStretchWanted());
	const vk::Extent2D content_extent {content.width, content.height};
	const bool         bars = content.width != m_extent.width || content.height != m_extent.height;
	m_content               = vk::Rect2D {{static_cast<int32_t>(content.x), static_cast<int32_t>(content.y)}, content_extent};
	if (source != nullptr) {
		PublishPresentRect(content, m_extent.width, m_extent.height);
		auto status = fmt::format("window={}x{} source={}x{} image={}x{}+{}+{} mode={}", m_extent.width,
		                          m_extent.height, blit_extent.width, blit_extent.height, content.width,
		                          content.height, content.x, content.y,
		                          PresentStretchWanted() ? "stretch" : bars ? "keep-aspect-bars" : "keep-aspect-fills");
		if (status != m_content_status) {
			std::printf("NHL27PRESENT %s\n", status.c_str());
			std::fflush(stdout);
			m_content_status = std::move(status);
		}
	}
	// DLSS 5 works at the image's box size (or the picture's): its result is blitted from its own size.
	const auto dlss5 = source != nullptr
	                       ? RecordDlss5(command, *source, m_hdr_active, m_format, content_extent, m_window.graphic_ctx)
	                       : Dlss5::PresentResult {};
	if (dlss5.image != VK_NULL_HANDLE) {
		blit_source = dlss5.image;
		blit_extent = vk::Extent2D {dlss5.extent.width, dlss5.extent.height};
	}
	const bool fsr1_enabled = Common::RuntimeFlags::Current().fsr1;
	if (!fsr1_enabled && !m_fsr1_status.empty()) {
		std::printf("NHL27FSR version=1 status=disabled\n");
		std::fflush(stdout);
		m_fsr1_status.clear();
	}
	if (source && fsr1_enabled && dlss5.image == VK_NULL_HANDLE) {
		const bool sdr_format = source->image.format == vk::Format::eR8G8B8A8Unorm ||
		                        source->image.format == vk::Format::eB8G8R8A8Unorm ||
		                        source->image.format == vk::Format::eA2B10G10R10UnormPack32 ||
		                        source->image.format == vk::Format::eA2R10G10B10UnormPack32;
		// Up to the window size: EASU+RCAS (or RCAS alone at the same size). Larger than the window in
		// both directions (the game's 4K output in a smaller window): downscale first, then RCAS at
		// the window size, so the sharpening is not lost in the downscale.
		// The target is the image's box in the window (the whole window unless it has bars).
		const bool fits = blit_extent.width <= content_extent.width && blit_extent.height <= content_extent.height;
		const bool shrinks = blit_extent.width >= content_extent.width && blit_extent.height >= content_extent.height;
		std::string status = "fallback (HDR, format or aspect)";
		if (!source->hdr && !m_hdr_active && !source->blank && sdr_format && (fits || shrinks)) {
			if (m_fsr1.empty()) m_fsr1.resize(m_images.size());
			auto& fsr = m_fsr1[m_image_index];
			if (!fsr) fsr = std::make_unique<Fsr1>(m_window.graphic_ctx.physical_device, m_window.graphic_ctx.device);
			static const float sharpness = [] {
				const char* value = std::getenv("KYTY_FSR_SHARPNESS");
				char* end = nullptr;
				const float parsed = value ? std::strtof(value, &end) : 0.2f;
				return value && (end == value || *end || !std::isfinite(parsed)) ? 0.2f : std::clamp(parsed, 0.0f, 1.0f);
			}();
			vk::Image output;
			if (fits) {
				if (!source->view) {
					vk::ImageViewCreateInfo view {};
					view.image = source->image.image;
					view.viewType = vk::ImageViewType::e2D;
					view.format = source->image.format;
					view.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
					RequireVulkanSuccess(m_window.graphic_ctx.device.createImageView(&view, nullptr, &source->view), "create FSR source view");
				}
				source->Transit(vk_command, vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead);
				output = fsr->Record(vk_command.Direct(), source->view, blit_extent, content_extent, sharpness);
			} else {
				source->Transit(vk_command, vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead);
				output = fsr->RecordDownscaled(vk_command.Direct(), source->image.image, blit_extent, content_extent, sharpness);
			}
			if (output) {
				status = fmt::format("{} {}x{} -> {}x{} sharpness={:.2f}",
				                     !fits ? "downscale+RCAS" : blit_extent == content_extent ? "RCAS" : "EASU+RCAS",
				                     blit_extent.width, blit_extent.height, content_extent.width, content_extent.height, sharpness);
				blit_source = output;
				blit_extent = content_extent;
			} else {
				status = "fallback (FSR allocation or pipeline unavailable)";
			}
		}
		if (status != m_fsr1_status) {
			std::printf("NHL27FSR version=1 status=%s\n", status.c_str());
			std::fflush(stdout);
			m_fsr1_status = std::move(status);
		}
	} else if (source && fsr1_enabled) {
		NoteFsr1SkippedForDlss5(m_fsr1_status);
	}
	if (source != nullptr) {
		source->Transit(vk_command, vk::ImageLayout::eTransferSrcOptimal,
		                vk::AccessFlagBits2::eTransferRead);
	}
	if (draw_overlay) {
		overlay.frame->Transit(vk_command, vk::ImageLayout::eShaderReadOnlyOptimal,
		                       vk::AccessFlagBits2::eShaderRead);
	}

	vk::ImageMemoryBarrier to_transfer {};
	to_transfer.sType                           = vk::StructureType::eImageMemoryBarrier;
	to_transfer.dstAccessMask                   = vk::AccessFlagBits::eTransferWrite;
	to_transfer.oldLayout                       = vk::ImageLayout::eUndefined;
	to_transfer.newLayout                       = vk::ImageLayout::eTransferDstOptimal;
	to_transfer.srcQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	to_transfer.dstQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	to_transfer.image                           = m_images[m_image_index];
	to_transfer.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
	to_transfer.subresourceRange.baseMipLevel   = 0;
	to_transfer.subresourceRange.levelCount     = 1;
	to_transfer.subresourceRange.baseArrayLayer = 0;
	to_transfer.subresourceRange.layerCount     = 1;
	// Match the acquire wait stage so the layout transition cannot precede acquisition.
	vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                           vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlags {}, 0,
	                           nullptr, 0, nullptr, 1, &to_transfer);

	if (source != nullptr && bars) {
		// Black bars: the parts of the window outside the image box must not show an older frame.
		const vk::ClearColorValue black {};
		vk_command.clearColorImage(m_images[m_image_index], vk::ImageLayout::eTransferDstOptimal, &black, 1,
		                           &to_transfer.subresourceRange);
		vk::ImageMemoryBarrier cleared = to_transfer;
		cleared.srcAccessMask          = vk::AccessFlagBits::eTransferWrite;
		cleared.oldLayout              = vk::ImageLayout::eTransferDstOptimal;
		vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer,
		                           vk::DependencyFlags {}, 0, nullptr, 0, nullptr, 1, &cleared);
	}
	if (source != nullptr) {
		vk::ImageBlit region {};
		region.srcSubresource.aspectMask     = vk::ImageAspectFlagBits::eColor;
		region.srcSubresource.mipLevel       = 0;
		region.srcSubresource.baseArrayLayer = 0;
		region.srcSubresource.layerCount     = 1;
		region.srcOffsets[1].x               = static_cast<int>(blit_extent.width);
		region.srcOffsets[1].y               = static_cast<int>(blit_extent.height);
		region.srcOffsets[1].z               = 1;
		region.dstSubresource.aspectMask     = vk::ImageAspectFlagBits::eColor;
		region.dstSubresource.mipLevel       = 0;
		region.dstSubresource.baseArrayLayer = 0;
		region.dstSubresource.layerCount     = 1;
		region.dstOffsets[0].x               = static_cast<int>(content.x);
		region.dstOffsets[0].y               = static_cast<int>(content.y);
		region.dstOffsets[1].x               = static_cast<int>(content.x + content.width);
		region.dstOffsets[1].y               = static_cast<int>(content.y + content.height);
		region.dstOffsets[1].z               = 1;
		vk_command.blitImage(blit_source, vk::ImageLayout::eTransferSrcOptimal,
		                     m_images[m_image_index], vk::ImageLayout::eTransferDstOptimal, 1,
		                     &region, vk::Filter::eLinear);
	} else {
		const vk::ClearColorValue black {};
		vk_command.clearColorImage(m_images[m_image_index], vk::ImageLayout::eTransferDstOptimal,
		                           &black, 1, &to_transfer.subresourceRange);
	}

	vk::ImageMemoryBarrier to_present {};
	to_present.sType               = vk::StructureType::eImageMemoryBarrier;
	to_present.srcAccessMask       = vk::AccessFlagBits::eTransferWrite;
	to_present.dstAccessMask       = draw_attachment ? vk::AccessFlagBits::eColorAttachmentRead |
	                                                       vk::AccessFlagBits::eColorAttachmentWrite
	                                                 : vk::AccessFlagBits::eMemoryRead;
	to_present.oldLayout           = vk::ImageLayout::eTransferDstOptimal;
	to_present.newLayout           = draw_attachment ? vk::ImageLayout::eColorAttachmentOptimal
	                                                 : vk::ImageLayout::ePresentSrcKHR;
	to_present.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_present.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_present.image               = m_images[m_image_index];
	to_present.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
	to_present.subresourceRange.baseMipLevel   = 0;
	to_present.subresourceRange.levelCount     = 1;
	to_present.subresourceRange.baseArrayLayer = 0;
	to_present.subresourceRange.layerCount     = 1;
	vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                           draw_attachment ? vk::PipelineStageFlagBits::eColorAttachmentOutput
	                                           : vk::PipelineStageFlagBits::eAllCommands,
	                           vk::DependencyFlagBits::eByRegion, 0, nullptr, 0, nullptr, 1,
	                           &to_present);
	if (draw_attachment) {
		if (draw_overlay) {
			DrawOverlay(vk_command.Direct(), overlay);
			if (draw_system_overlay) {
				to_present.srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite;
				to_present.oldLayout     = vk::ImageLayout::eColorAttachmentOptimal;
				vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
				                           vk::PipelineStageFlagBits::eColorAttachmentOutput,
				                           vk::DependencyFlagBits::eByRegion, 0, nullptr, 0,
				                           nullptr, 1, &to_present);
			}
		}
		if (draw_system_overlay) {
			m_system_overlay->Record(vk_command.Direct(), m_image_views[m_image_index]);
		}
		to_present.srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite;
		to_present.dstAccessMask = vk::AccessFlagBits::eMemoryRead;
		to_present.oldLayout     = vk::ImageLayout::eColorAttachmentOptimal;
		to_present.newLayout     = vk::ImageLayout::ePresentSrcKHR;
		vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
		                           vk::PipelineStageFlagBits::eAllCommands,
		                           vk::DependencyFlagBits::eByRegion, 0, nullptr, 0, nullptr, 1,
		                           &to_present);
	}
}

uint64_t Swapchain::Submit(CommandScheduler& scheduler) {
	EXIT_IF(m_frame_index >= m_image_acquired.size() || m_image_index >= m_render_complete.size());
	SubmitInfo submit;
	submit.AddWait(m_image_acquired[m_frame_index], 1, vk::PipelineStageFlagBits::eTransfer);
	submit.AddSignal(m_render_complete[m_image_index]);
	const auto tick                       = scheduler.Submit(submit);
	m_image_acquired_ticks[m_frame_index] = tick;
	return tick;
}

Swapchain::Status Swapchain::Present() {
	EXIT_IF(m_image_index >= m_render_complete.size());
	const auto         ready = m_render_complete[m_image_index];
	vk::PresentInfoKHR present {};
	present.sType              = vk::StructureType::ePresentInfoKHR;
	present.swapchainCount     = 1;
	present.pSwapchains        = &m_handle;
	present.pImageIndices      = &m_image_index;
	present.pWaitSemaphores    = &ready;
	present.waitSemaphoreCount = 1;

	vk::Result result;
	{
		Common::LockGuard lock(m_window.graphic_ctx.queue_mutex);
		const Common::HopTrace::QueueOpScope queue_op(Common::HopTrace::QueueOp::Present);
		Common::EventTrace::Record(Common::EventTrace::PRESENT, m_image_index);
		result = m_window.graphic_ctx.queue.presentKHR(&present);
	}
	switch (result) {
		case vk::Result::eSuccess: break;
		case vk::Result::eSuboptimalKHR:
			LOGF("vkQueuePresentKHR returned vk::Result::eSuboptimalKHR\n");
			return Status::Recreate;
		case vk::Result::eErrorOutOfDateKHR:
			LOGF("vkQueuePresentKHR returned vk::Result::eErrorOutOfDateKHR\n");
			return Status::Recreate;
		case vk::Result::eErrorSurfaceLostKHR:
			LOGF("vkQueuePresentKHR returned vk::Result::eErrorSurfaceLostKHR\n");
			return Status::SurfaceLost;
		default:
			ReportIfDeviceLost(m_window.graphic_ctx, result, "vkQueuePresentKHR");
			EXIT("vkQueuePresentKHR failed: %s\n", vk::to_string(result).c_str());
	}
	m_frame_index = (m_frame_index + 1u) % static_cast<uint32_t>(m_images.size());
	return Status::Success;
}

Presenter::Presenter(WindowContext& window): m_impl(std::make_unique<Impl>(window)) {}

Presenter::~Presenter() = default;

Presenter::Frame& Presenter::PrepareFrame(CommandBuffer& buffer, const ImageInfo& info, bool hdr,
                                          bool headset) {
	KYTY_PROFILER_FUNCTION();
	EXIT_IF(buffer.IsInvalid());
	auto frame_format = info.pixel_format;
	switch (frame_format) {
		case vk::Format::eR8G8B8A8Srgb: frame_format = vk::Format::eR8G8B8A8Unorm; break;
		case vk::Format::eB8G8R8A8Srgb: frame_format = vk::Format::eB8G8R8A8Unorm; break;
		default: break;
	}
	auto* frame = m_impl->frames.Acquire({info.extent.width, info.extent.height}, frame_format);
	frame->hdr   = hdr;
	frame->blank = false;
	Common::LockGuard render_lock(m_impl->renderer.GetMutex());
	auto&             image = m_impl->ResolveSurface(info);
	if (image.backing.format == vk::Format::eUndefined) {
		EXIT("unsupported presentation source, image=%p\n", static_cast<const void*>(&image));
	}
	frame->Configure(m_impl->window.graphic_ctx,
	                 {image.backing.extent.width, image.backing.extent.height}, frame_format);
	frame->CopyFrom(buffer, image);
	if (headset) {
		// The frame holds the raw display-encoded pixels the headset needs.
		frame->Transit(buffer.Handle(), vk::ImageLayout::eTransferSrcOptimal,
		               vk::AccessFlagBits2::eTransferRead);
		Vr::OpenXrQueueEyeSource(buffer, frame->image);
	}
	return *frame;
}

Presenter::Frame& Presenter::PrepareBlankFrame(uint32_t width, uint32_t height, bool opaque,
                                               CommandBuffer* producer) {
	KYTY_PROFILER_FUNCTION();
	auto              format = m_impl->frames.GetFormat();
	auto*             frame  = m_impl->frames.Acquire({width, height}, format);
	frame->hdr   = false;
	frame->blank = true;
	frame->Configure(m_impl->window.graphic_ctx, {width, height}, format);
	vk::ClearColorValue clear {};
	clear.float32[3] = opaque ? 1.0f : 0.0f;
	if (producer != nullptr) {
		EXIT_IF(producer->IsInvalid());
		frame->Clear(*producer, clear);
	} else {
		Common::LockGuard lock(m_impl->present_mutex);
		auto& command = m_impl->present_scheduler.BeginCommand();
		frame->Clear(command, clear);
		frame->present_tick = m_impl->present_scheduler.Submit();
	}
	return *frame;
}

bool Presenter::PresentLastFrame() {
	Common::LockGuard lock(m_impl->present_mutex);
	if (m_impl->layers[0].frame == nullptr && m_impl->layers[1].frame == nullptr) {
		return false;
	}
	m_impl->Present();
	return true;
}

bool Presenter::IsGuestPaused() const noexcept {
	return m_impl->window.loop.paused.load(std::memory_order_acquire);
}

bool Presenter::IsHdrSupported() const noexcept {
	return m_impl->swapchain.IsHdrSupported();
}

bool Presenter::NeedsSystemOverlayRefresh() const noexcept {
	const auto visual = GetSystemOverlayVisualState();
	return visual.active ||
	       visual.revision != m_impl->presented_overlay_revision.load(std::memory_order_acquire);
}

RenderContext& Presenter::Renderer() const noexcept {
	return m_impl->renderer;
}

void Presenter::Present(Frame& frame) {
	const Layer layer {&frame, 0, false};
	Present(std::span(&layer, 1));
}

void Presenter::Present(std::span<const Layer> layers) {
	Common::LockGuard lock(m_impl->present_mutex);
	for (const auto& layer: layers) {
		EXIT_IF(layer.bus < 0 || layer.bus >= static_cast<int>(m_impl->layers.size()));
		m_impl->frames.ValidateForPresent(layer.frame);
		auto& previous = m_impl->layers[layer.bus];
		if (previous.frame != nullptr) {
			m_impl->frames.Release(previous.frame);
		}
		previous = layer;
	}
	m_impl->Present();
}

void Presenter::ClearLayer(int bus) {
	if (static_cast<size_t>(bus) >= m_impl->layers.size()) {
		return;
	}
	Common::LockGuard lock(m_impl->present_mutex);
	auto& layer = m_impl->layers[bus];
	if (layer.frame != nullptr) {
		m_impl->frames.Release(layer.frame);
		layer = {};
	}
}

// Tools: a file named present.trigger in the working directory writes the next presented guest
// frame (its flip image, before scaling to the window) to present_<n>.png there; looked for every
// 30 presents, and that present waits for the GPU once.
struct PresentCapture {
	VkBuffer      buffer = VK_NULL_HANDLE;
	VmaAllocation alloc  = nullptr;
	void*         mapped = nullptr;
	uint32_t      w = 0, h = 0;
	vk::Format    format = vk::Format::eUndefined;
};

// Frame pacing of the presented frames (stutter shows in the lows, not in the per-second fps):
// every 5 s NHL27FRAMETIME prints the average and the 1% / 0.1% low fps plus the longest frame,
// and each frame longer than 40 ms prints NHL27HITCH (t = seconds, as in NHL27FPS t=). miss_ms sums how far
// the frames over 40 ms ran past a 30 Hz frame (33.3 ms): the time lost to missed vblanks.
// NHL27GUESTMEM (with NHL27MEM, every 30 s): guest memory the game holds (direct, pool, extended,
// mapped, flexible), the largest direct total seen at these samples, and the Windows commit charge.
// For sizing a lazy guest-memory commit: how much of the up-front commit the game really uses.
static void PrintGuestMemoryLine() {
	static uint64_t peak_direct = 0;
	const auto      guest       = LibKernel::Memory::GetDebugStats();
	const auto      commit      = Common::GetCommitCharge();
	const uint64_t  direct      = guest.direct_allocated + guest.pooled_allocated + guest.automatic_allocated;
	peak_direct                 = std::max(peak_direct, direct);
	const auto mb               = [](uint64_t bytes) { return static_cast<unsigned long long>(bytes >> 20u); };
	std::printf("NHL27GUESTMEM direct_mb=%llu pooled_mb=%llu extended_mb=%llu mapped_mb=%llu of=%llu "
	            "flexible_mb=%llu of=%llu peak_direct_mb=%llu commit_mb=%llu limit_mb=%llu process_mb=%llu\n",
	            mb(guest.direct_allocated), mb(guest.pooled_allocated), mb(guest.automatic_allocated),
	            mb(guest.direct_mapped), mb(guest.direct_total), mb(guest.flexible_used), mb(guest.flexible_total),
	            mb(peak_direct), mb(commit.system_used), mb(commit.system_limit), mb(commit.process));
}

// KYTY_MEM_PERIOD_S=n (1..30, diagnostic): seconds between NHL27MEM lines (default 30). The line is checked
// once per frame-time window, so the shortest real period is about 5 s. Read at program start, so the
// function that prints the line keeps its control flow (PGO profile).
static int MemPeriodSeconds() {
	const char* value = std::getenv("KYTY_MEM_PERIOD_S");
	const long  n     = value != nullptr ? std::strtol(value, nullptr, 10) : 30;
	return n >= 1 && n <= 30 ? static_cast<int>(n) : 30;
}
static const int g_mem_period_s = MemPeriodSeconds();

static void TrackPresentInterval(const GraphicContext& graphics) {
	static std::vector<float> window_ms;
	static auto               last         = std::chrono::steady_clock::now();
	static auto               window_begin = last;
	const auto                now          = std::chrono::steady_clock::now();
	const float               dt = std::chrono::duration<float, std::milli>(now - last).count();
	last                         = now;
	window_ms.push_back(dt);
	const double ticks_s = static_cast<double>(SDL_GetTicks()) / 1000.0;
	if (dt > 40.0f) {
		std::printf("NHL27HITCH t=%.2f dt=%.1fms\n", ticks_s, static_cast<double>(dt));
	}
	// NHL27HITCHWHY: where the time of a slow frame went (common/hitchWhy.h).
	Common::HitchWhy::Frame(ticks_s, static_cast<double>(dt));
	if (dt > 40.0f) {
		std::fflush(stdout);
	}
	if (now - window_begin < std::chrono::seconds(5)) {
		return;
	}
	const double span_ms = std::chrono::duration<double, std::milli>(now - window_begin).count();
	window_begin         = now;
	auto sorted          = window_ms;
	std::sort(sorted.begin(), sorted.end(), std::greater<>());
	// The 1% / 0.1% low fps: the average fps over the slowest 1% / 0.1% of frames (at least one).
	auto low_fps = [&](double fraction) {
		const auto n   = std::max<size_t>(1, static_cast<size_t>(static_cast<double>(sorted.size()) * fraction));
		double     sum = 0.0;
		for (size_t i = 0; i < n; i++) sum += sorted[i];
		return 1000.0 * static_cast<double>(n) / sum;
	};
	const auto over = [&](float ms) { return std::count_if(sorted.begin(), sorted.end(), [ms](float v) { return v > ms; }); };
	double     miss_ms = 0.0;
	for (const float v : sorted) {
		if (v > 40.0f) miss_ms += static_cast<double>(v) - 33.3;
	}
	std::printf("NHL27FRAMETIME t=%llu frames=%zu avg_fps=%.1f low1=%.1f low01=%.1f max=%.1fms over20=%lld over34=%lld over50=%lld "
	            "over40=%lld miss_ms=%.0f\n",
	            static_cast<unsigned long long>(SDL_GetTicks() / 1000), sorted.size(),
	            1000.0 * static_cast<double>(sorted.size()) / span_ms, low_fps(0.01), low_fps(0.001),
	            static_cast<double>(sorted.front()), static_cast<long long>(over(20.0f)), static_cast<long long>(over(34.0f)),
	            static_cast<long long>(over(50.0f)), static_cast<long long>(over(40.0f)), miss_ms);
	BufferCachePrintReadWaits();
	// NHL27MEM every 30 s: video memory in use against the budget, and the buffer cache's game
	// buffers (count, bytes, largest created since the last line, out-of-memory retries), to tell
	// a leak (bytes keep rising) from one oversized buffer.
	static auto last_mem = now;
	if (now - last_mem >= std::chrono::seconds(g_mem_period_s)) {
		last_mem = now;
		const auto stats = BufferCacheMemoryStats();
		std::printf("NHL27MEM t=%llu vram_used_mb=%llu budget_mb=%llu buffers=%llu buffer_mb=%llu largest_mb=%llu "
		            "retries=%llu\n",
		            static_cast<unsigned long long>(SDL_GetTicks() / 1000),
		            static_cast<unsigned long long>(graphics.GetDeviceMemoryUsage() >> 20u),
		            static_cast<unsigned long long>(graphics.GetTotalMemoryBudget() >> 20u),
		            static_cast<unsigned long long>(stats.buffers), static_cast<unsigned long long>(stats.bytes >> 20u),
		            static_cast<unsigned long long>(stats.largest >> 20u),
		            static_cast<unsigned long long>(stats.retries));
		PrintGuestMemoryLine();
		static const bool memory_report = std::getenv("KYTY_MEM_REPORT") != nullptr;
		if (memory_report) {
			graphics.LogMemoryBudget();
		}
	}
	std::fflush(stdout);
	window_ms.clear();
}

static bool CapturablePresentFormat(vk::Format format) {
	switch (format) {
		case vk::Format::eR8G8B8A8Unorm:
		case vk::Format::eR8G8B8A8Srgb:
		case vk::Format::eB8G8R8A8Unorm:
		case vk::Format::eB8G8R8A8Srgb:
		case vk::Format::eA2B10G10R10UnormPack32:
		case vk::Format::eA2R10G10B10UnormPack32: return true;
		default: return false;
	}
}

static void RecordPresentCapture(GraphicContext& graphics, CommandBuffer& command, const VulkanImage& image,
                                 PresentCapture& capture) {
	if (!CapturablePresentFormat(image.format) || image.state.layout != vk::ImageLayout::eTransferSrcOptimal) {
		std::printf("NHL27PRESENTCAPTURE: skipped (format %s, layout %s)\n", vk::to_string(image.format).c_str(),
		            vk::to_string(image.state.layout).c_str());
		std::fflush(stdout);
		return;
	}
	capture.w      = image.extent.width;
	capture.h      = image.extent.height;
	capture.format = image.format;
	VkBufferCreateInfo info {};
	info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	info.size  = static_cast<VkDeviceSize>(capture.w) * capture.h * 4u;
	info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	VmaAllocationCreateInfo alloc_info {};
	alloc_info.usage = VMA_MEMORY_USAGE_AUTO;
	alloc_info.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
	VmaAllocationInfo allocated {};
	if (vmaCreateBuffer(graphics.allocator, &info, &alloc_info, &capture.buffer, &capture.alloc, &allocated) !=
	    VK_SUCCESS) {
		capture.buffer = VK_NULL_HANDLE;
		return;
	}
	capture.mapped = allocated.pMappedData;
	vk::BufferImageCopy region {};
	region.imageSubresource = vk::ImageSubresourceLayers {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
	region.imageExtent      = vk::Extent3D {capture.w, capture.h, 1};
	command.Handle().copyImageToBuffer(image.image, vk::ImageLayout::eTransferSrcOptimal, vk::Buffer(capture.buffer),
	                                   1, &region);
}

static void WritePresentCapture(GraphicContext& graphics, PresentCapture& capture) {
	static uint32_t count = 0;
	vmaInvalidateAllocation(graphics.allocator, capture.alloc, 0, VK_WHOLE_SIZE);
	const auto*          src = static_cast<const uint8_t*>(capture.mapped);
	const size_t         n   = static_cast<size_t>(capture.w) * capture.h;
	std::vector<uint8_t> rgb(n * 3);
	for (size_t i = 0; i < n; i++) {
		uint32_t v = 0;
		std::memcpy(&v, src + i * 4, 4);
		uint32_t r = 0, g = 0, b = 0;
		switch (capture.format) {
			case vk::Format::eB8G8R8A8Unorm:
			case vk::Format::eB8G8R8A8Srgb:
				b = v & 0xffu;
				g = (v >> 8u) & 0xffu;
				r = (v >> 16u) & 0xffu;
				break;
			case vk::Format::eA2B10G10R10UnormPack32:
				r = (v & 0x3ffu) >> 2u;
				g = ((v >> 10u) & 0x3ffu) >> 2u;
				b = ((v >> 20u) & 0x3ffu) >> 2u;
				break;
			case vk::Format::eA2R10G10B10UnormPack32:
				b = (v & 0x3ffu) >> 2u;
				g = ((v >> 10u) & 0x3ffu) >> 2u;
				r = ((v >> 20u) & 0x3ffu) >> 2u;
				break;
			default:
				r = v & 0xffu;
				g = (v >> 8u) & 0xffu;
				b = (v >> 16u) & 0xffu;
				break;
		}
		rgb[i * 3]     = static_cast<uint8_t>(r);
		rgb[i * 3 + 1] = static_cast<uint8_t>(g);
		rgb[i * 3 + 2] = static_cast<uint8_t>(b);
	}
	const auto path = "present_" + std::to_string(count++) + ".png";
	const bool ok   = FrameDump::WriteRgbPng(path, capture.w, capture.h, rgb);
	std::printf("NHL27PRESENTCAPTURE: %s %ux%u %s%s\n", path.c_str(), capture.w, capture.h,
	            vk::to_string(capture.format).c_str(), ok ? "" : " (write failed)");
	std::fflush(stdout);
	vmaDestroyBuffer(graphics.allocator, capture.buffer, capture.alloc);
	capture = {};
}

void Presenter::Impl::Present() {
	KYTY_PROFILER_FUNCTION();

	{
		// Every 5 s: the frames the window showed.
		static auto     next  = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		static uint64_t shown = 0;
		if (const auto now = std::chrono::steady_clock::now(); now >= next) {
			next                 = now + std::chrono::seconds(5);
			const auto shown_now = window.loop.presented_frames.load(std::memory_order_relaxed);
			std::printf("NHL27PRESENT: shown=%llu in 5 s\n", static_cast<unsigned long long>(shown_now - shown));
			std::fflush(stdout);
			shown = shown_now;
		}
	}

	const auto overlay_visual = GetSystemOverlayVisualState();
	// Keep black/blank flips in the current color space; only real main-bus frames switch it.
	const auto* main_frame = layers[0].frame;
	const bool hdr_changed = main_frame != nullptr && !main_frame->blank &&
	                         swapchain.SetHdr(main_frame->hdr);
	// Minimized (0x0 surface): no present and no swapchain recreate every frame.
	if (swapchain.SkipWhileMinimized()) {
		return;
	}
	// Some window systems keep presenting an old swapchain after a resize. No swapchain images:
	// Create skipped the swapchain while the surface was 0x0 (only with KYTY_MINIMIZE_GUARD), try again.
	if (hdr_changed || swapchain.NeedsResize() || swapchain.ImageCount() == 0) {
		RecoverSwapchain(Swapchain::Status::Recreate);
	}
	// Still no swapchain (the surface is 0x0): drop this frame.
	if (swapchain.ImageCount() == 0) {
		return;
	}
	// Frame generation turning on or off (frameGen.h) recreates the swapchain in the matching
	// present mode first; at most twice (the mode can turn back off while it waits).
	if (const auto extent = swapchain.Extent(); FrameGen::BeforePresent(extent.width, extent.height).recreate) {
		do {
			swapchain.Recreate(false);
			frames.SetFormat(swapchain.Format());
		} while (FrameGen::AfterFrameGenRecreate());
	}
	static uint32_t capture_check  = 0;
	bool            capture_wanted = false;
	if (++capture_check % 30 == 0 && main_frame != nullptr && !main_frame->blank) {
		std::error_code error;
		capture_wanted = std::filesystem::remove("present.trigger", error);
	}
	for (uint32_t attempt = 0; attempt < 2; attempt++) {
		// A recreate above or in the last attempt found a 0x0 surface (AcquireNextImage needs a swapchain).
		if (swapchain.ImageCount() == 0) {
			return;
		}
		auto status = swapchain.AcquireNextImage(present_scheduler);
		if (status == Swapchain::Status::Busy) {
			Common::DebugCounters::Add(Common::DebugCounters::Counter::DroppedPresents);
			return;
		}
		if (status != Swapchain::Status::Success) {
			RecoverSwapchain(status);
			continue;
		}
		PresentCapture capture;
		uint64_t       submitted = 0;
		// present_mutex owns the prepared frames and this scheduler. Only queue submission
		// is shared with rendering, and it has its own queue_mutex.
		auto&      command = present_scheduler.BeginCommand();
		const bool draw_system_overlay = (overlay_visual.active || PerformanceOverlayEnabled()) &&
		                                 swapchain.PrepareSystemOverlay();
		swapchain.RecordPresentCommands(command, layers[0].frame, layers[1],
		                                draw_system_overlay);
		if (capture_wanted && layers[0].frame != nullptr) {
			RecordPresentCapture(window.graphic_ctx, command, layers[0].frame->image, capture);
		}
		const auto tick = swapchain.Submit(present_scheduler);
		submitted       = tick;
		for (const auto& layer: layers) {
			if (layer.frame != nullptr) {
				layer.frame->present_tick = tick;
			}
		}
		if (capture.buffer != VK_NULL_HANDLE) {
			present_scheduler.Wait(submitted);
			WritePresentCapture(window.graphic_ctx, capture);
			capture_wanted = false;
		}
		FrameGen::PresentStart();
		status = swapchain.Present();
		FrameGen::PresentEnd();
		if (status != Swapchain::Status::Success) {
			RecoverSwapchain(status);
			continue;
		}

		presented_overlay_revision.store(overlay_visual.revision, std::memory_order_release);
		window.loop.presented_frames.fetch_add(1, std::memory_order_relaxed);
		TrackPresentInterval(window.graphic_ctx);
		return;
	}
	LOGF("Vulkan presentation retry exhausted; dropping frame\n");
	Common::DebugCounters::Add(Common::DebugCounters::Counter::DroppedPresents);
}

void Presenter::Discard(Frame& frame) {
	m_impl->frames.Release(&frame);
}

WindowContext::WindowContext() = default;

} // namespace Libs::Graphics
