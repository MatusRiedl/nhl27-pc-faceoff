// The production frameGen.cpp against Streamline on a real NVIDIA card, without a game: a render thread
// (tags, GPU load, submits on the shared queue) and the present sequence of swapchain.cpp, with frame
// generation switching on and off all the time. Not part of kyty_tests (needs the card, the Streamline
// DLLs next to the exe and a window). Validation: VK_INSTANCE_LAYERS / VK_LAYER_PATH.
//   frame_gen_device_tests <seconds> [natural <frames>] [fifo] [resize <presents>]
// Switches with KYTY_DLSSG_DBG_TOGGLE=n (forced through the gate) or "natural n": n game frames with tags,
// then n without, as a match and its menus.
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/presentation/fsr/frameGen.h"
#include "graphics/presentation/fsr/nhl27Fsr3Constants.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#endif
#define VMA_IMPLEMENTATION
#include <vk_mem_alloc.h>
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

VULKAN_HPP_DEFAULT_DISPATCH_LOADER_DYNAMIC_STORAGE
using namespace Libs::Graphics;

namespace Libs::LibKernel::Memory {
bool TryReadBacking(uint64_t /*vaddr*/, void* /*data*/, uint64_t /*size*/) {
	return false;
}
} // namespace Libs::LibKernel::Memory

namespace {

constexpr uint32_t RenderWidth = 1280, RenderHeight = 720, FramesInFlight = 2;

[[noreturn]] void Fail(const char* what, int code) {
	std::printf("FGDEVICE: FAILED %s result=%d\n", what, code);
	std::fflush(stdout);
	TerminateProcess(GetCurrentProcess(), 1); // as the emulator: no DLL detach with Streamline loaded
	std::abort();
}

void Ok(vk::Result result, const char* what) {
	if (result != vk::Result::eSuccess) {
		Fail(what, static_cast<int>(result));
	}
}

struct Image {
	VkImage       image      = VK_NULL_HANDLE;
	VmaAllocation allocation = nullptr;
	VkFormat      format     = VK_FORMAT_UNDEFINED;
	uint32_t      width = 0, height = 0;
};

GraphicContext g_gfx;
vk::SurfaceKHR g_surface;
SDL_Window*    g_window = nullptr;

Image MakeImage(VkFormat format, uint32_t width, uint32_t height) {
	Image             image {VK_NULL_HANDLE, nullptr, format, width, height};
	VkImageCreateInfo info {};
	info.sType       = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	info.imageType   = VK_IMAGE_TYPE_2D;
	info.format      = format;
	info.extent      = {width, height, 1};
	info.mipLevels   = 1;
	info.arrayLayers = 1;
	info.samples     = VK_SAMPLE_COUNT_1_BIT;
	info.usage       = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
	             VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	VmaAllocationCreateInfo allocation {};
	allocation.usage = VMA_MEMORY_USAGE_AUTO;
	Ok(static_cast<vk::Result>(vmaCreateImage(g_gfx.allocator, &info, &allocation, &image.image, &image.allocation, nullptr)),
	   "vmaCreateImage");
	return image;
}

void Barrier(vk::CommandBuffer command, vk::Image image, vk::ImageLayout from, vk::ImageLayout to) {
	vk::ImageMemoryBarrier2 barrier {};
	barrier.sType               = vk::StructureType::eImageMemoryBarrier2;
	barrier.srcStageMask        = vk::PipelineStageFlagBits2::eAllCommands;
	barrier.srcAccessMask       = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
	barrier.dstStageMask        = vk::PipelineStageFlagBits2::eAllCommands;
	barrier.dstAccessMask       = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
	barrier.oldLayout           = from;
	barrier.newLayout           = to;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image               = image;
	barrier.subresourceRange    = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	vk::DependencyInfo info {};
	info.sType                   = vk::StructureType::eDependencyInfo;
	info.imageMemoryBarrierCount = 1;
	info.pImageMemoryBarriers    = &barrier;
	command.pipelineBarrier2(&info);
}

void Clear(vk::CommandBuffer command, vk::Image image, std::array<float, 4> value) {
	vk::ClearColorValue color {};
	color.float32 = value;
	const vk::ImageSubresourceRange range {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	command.clearColorImage(image, vk::ImageLayout::eTransferDstOptimal, &color, 1, &range);
}

struct Timeline {
	vk::Semaphore         semaphore;
	std::atomic<uint64_t> next {0};

	void Create() {
		vk::SemaphoreTypeCreateInfo type {};
		type.sType         = vk::StructureType::eSemaphoreTypeCreateInfo;
		type.semaphoreType = vk::SemaphoreType::eTimeline;
		vk::SemaphoreCreateInfo info {};
		info.sType = vk::StructureType::eSemaphoreCreateInfo;
		info.pNext = &type;
		Ok(g_gfx.device.createSemaphore(&info, nullptr, &semaphore), "timeline");
	}
	void Wait(uint64_t value) const {
		vk::SemaphoreWaitInfo info {};
		info.sType          = vk::StructureType::eSemaphoreWaitInfo;
		info.semaphoreCount = 1;
		info.pSemaphores    = &semaphore;
		info.pValues        = &value;
		Ok(g_gfx.device.waitSemaphores(&info, 5'000'000'000ull), "waitSemaphores");
	}
};

// One submit on the shared queue, under the queue mutex, as CommandScheduler does.
uint64_t Submit(Timeline& timeline, vk::CommandBuffer command, vk::Semaphore wait, vk::Semaphore signal) {
	vk::CommandBufferSubmitInfo buffer {};
	buffer.sType         = vk::StructureType::eCommandBufferSubmitInfo;
	buffer.commandBuffer = command;
	vk::SemaphoreSubmitInfo waits {};
	waits.sType     = vk::StructureType::eSemaphoreSubmitInfo;
	waits.semaphore = wait;
	waits.stageMask = vk::PipelineStageFlagBits2::eAllCommands;
	std::array<vk::SemaphoreSubmitInfo, 2> signals {};
	for (auto& item: signals) {
		item.sType     = vk::StructureType::eSemaphoreSubmitInfo;
		item.stageMask = vk::PipelineStageFlagBits2::eAllCommands;
	}
	signals[0].semaphore = timeline.semaphore;
	signals[1].semaphore = signal;
	vk::SubmitInfo2 submit {};
	submit.sType                    = vk::StructureType::eSubmitInfo2;
	submit.waitSemaphoreInfoCount   = wait ? 1 : 0;
	submit.pWaitSemaphoreInfos      = &waits;
	submit.commandBufferInfoCount   = 1;
	submit.pCommandBufferInfos      = &buffer;
	submit.signalSemaphoreInfoCount = signal ? 2 : 1;
	submit.pSignalSemaphoreInfos    = signals.data();
	Common::LockGuard lock(g_gfx.queue_mutex);
	const uint64_t    tick = ++timeline.next;
	signals[0].value       = tick;
	Ok(g_gfx.queue.submit2(1, &submit, nullptr), "vkQueueSubmit2");
	return tick;
}

struct CommandRing {
	std::vector<vk::CommandBuffer> buffers;
	std::vector<uint64_t>          ticks;
	vk::CommandPool                pool;
	size_t                         next = 0;

	void Create(uint32_t count) {
		vk::CommandPoolCreateInfo info {};
		info.sType            = vk::StructureType::eCommandPoolCreateInfo;
		info.flags            = vk::CommandPoolCreateFlagBits::eResetCommandBuffer;
		info.queueFamilyIndex = g_gfx.queue_family;
		Ok(g_gfx.device.createCommandPool(&info, nullptr, &pool), "createCommandPool");
		buffers.resize(count);
		ticks.assign(count, 0);
		vk::CommandBufferAllocateInfo allocate {};
		allocate.sType              = vk::StructureType::eCommandBufferAllocateInfo;
		allocate.commandPool        = pool;
		allocate.level              = vk::CommandBufferLevel::ePrimary;
		allocate.commandBufferCount = count;
		Ok(g_gfx.device.allocateCommandBuffers(&allocate, buffers.data()), "allocateCommandBuffers");
	}
	size_t Begin(const Timeline& timeline) {
		const size_t slot = next;
		next              = (next + 1) % buffers.size();
		timeline.Wait(ticks[slot]);
		vk::CommandBufferBeginInfo info {};
		info.sType = vk::StructureType::eCommandBufferBeginInfo;
		info.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
		Ok(buffers[slot].begin(&info), "begin");
		return slot;
	}
};

struct SwapchainState {
	vk::SwapchainKHR           handle;
	vk::Extent2D               extent;
	std::vector<vk::Image>     images;
	std::vector<vk::ImageView> views;
	std::vector<vk::Semaphore> acquired, complete;
	std::vector<uint64_t>      acquired_ticks;
	uint32_t                   frame    = 0;
	bool                       fifo     = false;
	uint32_t                   creates  = 0;

	void Create() {
		vk::SurfaceCapabilitiesKHR caps {};
		Ok(g_gfx.physical_device.getSurfaceCapabilitiesKHR(g_surface, &caps), "surface capabilities");
		uint32_t count = 0;
		(void)g_gfx.physical_device.getSurfacePresentModesKHR(g_surface, &count, nullptr);
		std::vector<vk::PresentModeKHR> modes(count);
		(void)g_gfx.physical_device.getSurfacePresentModesKHR(g_surface, &count, modes.data());
		const auto has = [&](vk::PresentModeKHR mode) { return std::find(modes.begin(), modes.end(), mode) != modes.end(); };
		extent         = caps.currentExtent;
		vk::SwapchainCreateInfoKHR info {};
		info.sType            = vk::StructureType::eSwapchainCreateInfoKHR;
		info.surface          = g_surface;
		info.minImageCount    = caps.minImageCount + 1;
		info.imageFormat      = vk::Format::eB8G8R8A8Unorm;
		info.imageColorSpace  = vk::ColorSpaceKHR::eSrgbNonlinear;
		info.imageExtent      = extent;
		info.imageArrayLayers = 1;
		info.imageUsage       = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferDst;
		info.imageSharingMode = vk::SharingMode::eExclusive;
		info.preTransform     = caps.currentTransform;
		info.compositeAlpha   = vk::CompositeAlphaFlagBitsKHR::eOpaque;
		info.clipped          = VK_TRUE;
		info.presentMode      = static_cast<vk::PresentModeKHR>(FrameGen::AdjustPresentMode(
            fifo ? VK_PRESENT_MODE_FIFO_KHR : VK_PRESENT_MODE_MAILBOX_KHR, has(vk::PresentModeKHR::eMailbox),
            has(vk::PresentModeKHR::eImmediate)));
		if (!has(info.presentMode)) {
			info.presentMode = vk::PresentModeKHR::eFifo;
		}
		Ok(g_gfx.device.createSwapchainKHR(&info, nullptr, &handle), "createSwapchain");
		count = 0;
		Ok(g_gfx.device.getSwapchainImagesKHR(handle, &count, nullptr), "getSwapchainImages");
		images.resize(count);
		Ok(g_gfx.device.getSwapchainImagesKHR(handle, &count, images.data()), "getSwapchainImages");
		views.resize(count);
		acquired.resize(count);
		complete.resize(count);
		acquired_ticks.assign(count, 0);
		vk::SemaphoreCreateInfo semaphore {};
		semaphore.sType = vk::StructureType::eSemaphoreCreateInfo;
		for (uint32_t i = 0; i < count; i++) {
			vk::ImageViewCreateInfo view {};
			view.sType            = vk::StructureType::eImageViewCreateInfo;
			view.image            = images[i];
			view.viewType         = vk::ImageViewType::e2D;
			view.format           = info.imageFormat;
			view.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
			Ok(g_gfx.device.createImageView(&view, nullptr, &views[i]), "createImageView");
			Ok(g_gfx.device.createSemaphore(&semaphore, nullptr, &acquired[i]), "semaphore");
			Ok(g_gfx.device.createSemaphore(&semaphore, nullptr, &complete[i]), "semaphore");
		}
		frame = 0;
		creates++;
		std::printf("FGDEVICE: swapchain %u created mode=%s images=%u %ux%u\n", creates, vk::to_string(info.presentMode).c_str(),
		            count, extent.width, extent.height);
		std::fflush(stdout);
	}
	// The order of Swapchain::Destroy: the wait under the mutex, our objects, then the swapchain.
	void Destroy() {
		{
			Common::LockGuard lock(g_gfx.queue_mutex);
			Ok(FrameGen::WaitBeforeSwapchainDestroy(g_gfx.device, g_gfx.queue), "wait before swapchain destroy");
		}
		for (size_t i = 0; i < images.size(); i++) {
			g_gfx.device.destroySemaphore(acquired[i], nullptr);
			g_gfx.device.destroySemaphore(complete[i], nullptr);
			g_gfx.device.destroyImageView(views[i], nullptr);
		}
		g_gfx.device.destroySwapchainKHR(handle, nullptr);
		handle = nullptr;
	}
	void Recreate() {
		Destroy();
		Create();
	}
};

void CreateDevice() {
	vk::ApplicationInfo app {};
	app.sType      = vk::StructureType::eApplicationInfo;
	app.apiVersion = VK_API_VERSION_1_3;
	const char*            instance_extensions[] = {"VK_KHR_surface", "VK_KHR_win32_surface"};
	vk::InstanceCreateInfo info {};
	info.sType                   = vk::StructureType::eInstanceCreateInfo;
	info.pApplicationInfo        = &app;
	info.enabledExtensionCount   = 2;
	info.ppEnabledExtensionNames = instance_extensions;
	Ok(vk::createInstance(&info, nullptr, &g_gfx.instance), "createInstance");
	VULKAN_HPP_DEFAULT_DISPATCHER.init(g_gfx.instance);
	VkSurfaceKHR surface = FrameGen::CreateSurface(g_window, static_cast<VkInstance>(g_gfx.instance));
	if (surface == VK_NULL_HANDLE) {
		Fail("surface", 0);
	}
	g_surface      = surface;
	uint32_t count = 0;
	(void)g_gfx.instance.enumeratePhysicalDevices(&count, nullptr);
	std::vector<vk::PhysicalDevice> devices(count);
	(void)g_gfx.instance.enumeratePhysicalDevices(&count, devices.data());
	for (const auto device: devices) {
		if (device.getProperties().vendorID == 0x10de) {
			g_gfx.physical_device = device;
		}
	}
	if (!g_gfx.physical_device) {
		Fail("no NVIDIA card", 0);
	}
	std::printf("FGDEVICE: card %s\n", g_gfx.physical_device.getProperties().deviceName.data());
	g_gfx.queue_family = 0;
	const float               priority = 1.0f;
	vk::DeviceQueueCreateInfo queue {};
	queue.sType            = vk::StructureType::eDeviceQueueCreateInfo;
	queue.queueFamilyIndex = 0;
	queue.queueCount       = 1;
	queue.pQueuePriorities = &priority;
	vk::PhysicalDeviceVulkan12Features v12 {};
	v12.sType               = vk::StructureType::ePhysicalDeviceVulkan12Features;
	v12.timelineSemaphore   = VK_TRUE;
	v12.descriptorIndexing  = VK_TRUE;
	v12.bufferDeviceAddress = VK_TRUE;
	vk::PhysicalDeviceVulkan13Features v13 {};
	v13.sType            = vk::StructureType::ePhysicalDeviceVulkan13Features;
	v13.pNext            = &v12;
	v13.synchronization2 = VK_TRUE;
	v13.dynamicRendering = VK_TRUE;
	const char*            device_extensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
	vk::DeviceCreateInfo   create {};
	create.sType                   = vk::StructureType::eDeviceCreateInfo;
	create.pNext                   = &v13;
	create.queueCreateInfoCount    = 1;
	create.pQueueCreateInfos       = &queue;
	create.enabledExtensionCount   = 1;
	create.ppEnabledExtensionNames = device_extensions;
	Ok(g_gfx.physical_device.createDevice(&create, nullptr, &g_gfx.device), "createDevice");
	VULKAN_HPP_DEFAULT_DISPATCHER.init(g_gfx.device);
	FrameGen::AfterDevice(g_gfx);
	g_gfx.device.getQueue(0, 0, &g_gfx.queue);

	VmaVulkanFunctions functions {};
	functions.vkGetInstanceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr;
	functions.vkGetDeviceProcAddr   = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
	VmaAllocatorCreateInfo allocator {};
	allocator.physicalDevice   = static_cast<VkPhysicalDevice>(g_gfx.physical_device);
	allocator.device           = static_cast<VkDevice>(g_gfx.device);
	allocator.instance         = static_cast<VkInstance>(g_gfx.instance);
	allocator.vulkanApiVersion = VK_API_VERSION_1_3;
	allocator.pVulkanFunctions = &functions;
	Ok(static_cast<vk::Result>(vmaCreateAllocator(&allocator, &g_gfx.allocator)), "vmaCreateAllocator");
}

Nhl27Fsr3Constants MakeConstants(uint64_t frame) {
	Nhl27Fsr3Constants c;
	const auto         set = [&](size_t i, float value) { c.words[i] = std::bit_cast<uint32_t>(value); };
	set(0, -0.000004f);
	set(1, 0.01f);
	set(2, 0.25f);
	set(3, 0.1434f);
	c.words[4] = c.words[6] = RenderWidth;
	c.words[5] = c.words[7] = RenderHeight;
	c.words[8] = c.words[10] = RenderWidth;
	c.words[9] = c.words[11] = RenderHeight;
	set(28, frame % 2 == 0 ? 0.125f : -0.125f);
	set(29, frame % 2 == 0 ? -0.1667f : 0.1667f);
	set(32, -0.5f);
	set(33, 0.5f);
	set(36, 0.0166f);
	c.words[39] = static_cast<uint32_t>(frame);
	return c;
}

struct Flips {
	std::mutex              mutex;
	std::condition_variable changed;
	std::deque<uint64_t>    ready;
	bool                    stop = false;
};

} // namespace

int main(int argc, char** argv) {
	const double seconds = argc > 1 ? std::atof(argv[1]) : 30.0;
	uint64_t     natural = 0, resize = 0;
	bool         fifo = false;
	for (int i = 2; i < argc; i++) {
		if (std::strcmp(argv[i], "natural") == 0 && i + 1 < argc) {
			natural = static_cast<uint64_t>(std::atoi(argv[++i]));
		} else if (std::strcmp(argv[i], "resize") == 0 && i + 1 < argc) {
			resize = static_cast<uint64_t>(std::atoi(argv[++i]));
		} else if (std::strcmp(argv[i], "fifo") == 0) {
			fifo = true;
		}
	}
	_putenv_s("KYTY_DLSSG", "1");
	_putenv_s("KYTY_DLSS", "1");
	if (!SDL_Init(SDL_INIT_VIDEO)) {
		Fail("SDL_Init", 0);
	}
	g_window = SDL_CreateWindow("frame_gen_device_tests", 1280, 720, SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE);
	if (g_window == nullptr) {
		Fail("SDL_CreateWindow", 0);
	}
	auto loader = reinterpret_cast<PFN_vkGetInstanceProcAddr>(SDL_Vulkan_GetVkGetInstanceProcAddr());
	loader      = FrameGen::LoaderBeforeInstance(loader);
	if (!FrameGen::Active()) {
		Fail("Streamline is not the loader", 0);
	}
	VULKAN_HPP_DEFAULT_DISPATCHER.init(loader);
	CreateDevice();

	Timeline timeline;
	timeline.Create();
	const Image depth  = MakeImage(VK_FORMAT_R32_SFLOAT, RenderWidth, RenderHeight);
	const Image motion = MakeImage(VK_FORMAT_R16G16_SFLOAT, RenderWidth, RenderHeight);
	const Image load   = MakeImage(VK_FORMAT_R16G16B16A16_SFLOAT, 3840, 2160);
	const Image color  = MakeImage(VK_FORMAT_B8G8R8A8_UNORM, RenderWidth, RenderHeight);

	// Streamline generates no frames for a window without the focus ("DLSS-G disabled: window not focused").
	SDL_RaiseWindow(g_window);
	auto* const hwnd = static_cast<HWND>(
	    SDL_GetPointerProperty(SDL_GetWindowProperties(g_window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
	SetForegroundWindow(hwnd);
	std::printf("FGDEVICE: focus=%d visible=%d\n", GetForegroundWindow() == hwnd ? 1 : 0, IsWindowVisible(hwnd) ? 1 : 0);

	SwapchainState swapchain;
	swapchain.fifo = fifo;
	swapchain.Create();

	Flips             flips;
	std::atomic<bool> running {true};
	std::thread       render([&] {
		// The GPU / recording thread: never waits for the present thread except for the flip queue.
		CommandRing ring;
		ring.Create(FramesInFlight * 5);
		bool first = true;
		for (uint64_t frame = 1; running.load(); frame++) {
			const auto start   = std::chrono::steady_clock::now();
			const bool tagging = natural == 0 || (frame / natural) % 2 == 0;
			const auto c       = MakeConstants(frame);
			for (int part = 0; part < 4; part++) {
				const size_t slot    = ring.Begin(timeline);
				auto         command = ring.buffers[slot];
				Barrier(command, load.image,
				        first && part == 0 ? vk::ImageLayout::eUndefined : vk::ImageLayout::eTransferDstOptimal,
				        vk::ImageLayout::eTransferDstOptimal);
				for (int i = 0; i < 4; i++) {
					Clear(command, load.image, {0.1f * static_cast<float>(i), 0, 0, 1});
				}
				if (part == 2) {
					const auto shader = vk::ImageLayout::eShaderReadOnlyOptimal, dst = vk::ImageLayout::eTransferDstOptimal;
					Barrier(command, depth.image, first ? vk::ImageLayout::eUndefined : shader, dst);
					Barrier(command, motion.image, first ? vk::ImageLayout::eUndefined : shader, dst);
					Clear(command, depth.image, {0.02f, 0, 0, 0});
					Clear(command, motion.image, {0.01f, 0, 0, 0});
					Barrier(command, depth.image, dst, shader);
					Barrier(command, motion.image, dst, shader);
					Barrier(command, color.image, first ? vk::ImageLayout::eUndefined : vk::ImageLayout::eTransferSrcOptimal, dst);
					Clear(command, color.image, {static_cast<float>(frame % 60) / 60.0f, 0.2f, 0.4f, 1});
					Barrier(command, color.image, dst, vk::ImageLayout::eTransferSrcOptimal);
					if (tagging) {
						const auto reservation = FrameGen::ReserveTag(c);
						const FrameGen::TagImage depth_tag {depth.image, depth.allocation, depth.format, depth.width, depth.height,
						                                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
						                                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT};
						const FrameGen::TagImage motion_tag {motion.image, motion.allocation, motion.format, motion.width,
						                                     motion.height, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
						                                     VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT};
						(void)FrameGen::TagUpscale(g_gfx, static_cast<VkCommandBuffer>(command), depth_tag, motion_tag, c, first,
						                           reservation);
					}
				}
				Ok(command.end(), "end");
				ring.ticks[slot] = Submit(timeline, command, nullptr, nullptr);
			}
			first = false;
			FrameGen::FlipPrepared(frame);
			FrameGen::FlipSubmitted(true);
			{
				std::unique_lock lock(flips.mutex);
				flips.changed.wait(lock, [&] { return flips.ready.size() < 2 || flips.stop; });
				if (flips.stop) {
					break;
				}
				flips.ready.push_back(frame);
			}
			flips.changed.notify_all();
			std::this_thread::sleep_until(start + std::chrono::microseconds(8333));
		}
	});

	CommandRing present_ring;
	present_ring.Create(8);
	uint64_t   presents = 0, forced_resizes = 0;
	const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<int64_t>(seconds * 1000));
	while (std::chrono::steady_clock::now() < end) {
		SDL_Event event;
		while (SDL_PollEvent(&event)) {
		}
		uint64_t request = 0;
		{
			std::unique_lock lock(flips.mutex);
			flips.changed.wait_for(lock, std::chrono::milliseconds(50), [&] { return !flips.ready.empty(); });
			if (!flips.ready.empty()) {
				request = flips.ready.front();
				flips.ready.pop_front();
			}
		}
		flips.changed.notify_all();
		if (resize != 0 && presents != 0 && presents % resize == 0) {
			FrameGen::BeforeOutsideRecreate();
			swapchain.Recreate();
			forced_resizes++;
		}
		if (request != 0) {
			FrameGen::PresentingFlip(request);
		}
		if (FrameGen::BeforePresent(swapchain.extent.width, swapchain.extent.height).recreate) {
			do {
				swapchain.Recreate();
			} while (FrameGen::AfterFrameGenRecreate());
		}
		timeline.Wait(swapchain.acquired_ticks[swapchain.frame]);
		uint32_t   index  = 0;
		const auto result = g_gfx.device.acquireNextImageKHR(swapchain.handle, UINT64_MAX, swapchain.acquired[swapchain.frame],
		                                                     nullptr, &index);
		if (result == vk::Result::eErrorOutOfDateKHR || result == vk::Result::eSuboptimalKHR) {
			FrameGen::BeforeOutsideRecreate();
			swapchain.Recreate();
			continue;
		}
		Ok(result, "acquireNextImage");
		const size_t slot    = present_ring.Begin(timeline);
		auto         command = present_ring.buffers[slot];
		Barrier(command, swapchain.images[index], vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal);
		vk::ImageBlit blit {};
		blit.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
		blit.dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
		blit.srcOffsets[1]  = vk::Offset3D {static_cast<int32_t>(RenderWidth), static_cast<int32_t>(RenderHeight), 1};
		blit.dstOffsets[1]  = vk::Offset3D {static_cast<int32_t>(swapchain.extent.width),
                                           static_cast<int32_t>(swapchain.extent.height), 1};
		if (presents != 0 || request > 0) {
			command.blitImage(color.image, vk::ImageLayout::eTransferSrcOptimal, swapchain.images[index],
			                  vk::ImageLayout::eTransferDstOptimal, 1, &blit, vk::Filter::eLinear);
		}
		Barrier(command, swapchain.images[index], vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::ePresentSrcKHR);
		Ok(command.end(), "end");
		const uint64_t tick = Submit(timeline, command, swapchain.acquired[swapchain.frame], swapchain.complete[index]);
		present_ring.ticks[slot]                    = tick;
		swapchain.acquired_ticks[swapchain.frame]   = tick;
		FrameGen::PresentStart();
		vk::PresentInfoKHR present {};
		present.sType              = vk::StructureType::ePresentInfoKHR;
		present.waitSemaphoreCount = 1;
		present.pWaitSemaphores    = &swapchain.complete[index];
		present.swapchainCount     = 1;
		present.pSwapchains        = &swapchain.handle;
		present.pImageIndices      = &index;
		vk::Result presented;
		{
			Common::LockGuard lock(g_gfx.queue_mutex);
			presented = g_gfx.queue.presentKHR(&present);
		}
		FrameGen::PresentEnd();
		presents++;
		swapchain.frame = (swapchain.frame + 1) % static_cast<uint32_t>(swapchain.images.size());
		if (presented == vk::Result::eErrorOutOfDateKHR || presented == vk::Result::eSuboptimalKHR) {
			FrameGen::BeforeOutsideRecreate();
			swapchain.Recreate();
		} else {
			Ok(presented, "queuePresent");
		}
	}
	{
		std::lock_guard lock(flips.mutex);
		flips.stop = true;
	}
	running.store(false);
	flips.changed.notify_all();
	render.join();
	FrameGen::BeforeOutsideRecreate();
	{
		Common::LockGuard lock(g_gfx.queue_mutex);
		Ok(g_gfx.device.waitIdle(), "device.waitIdle");
	}
	swapchain.Destroy();
	std::printf("FGDEVICE: OK presents=%llu swapchains=%u resizes=%llu\n", static_cast<unsigned long long>(presents),
	            swapchain.creates, static_cast<unsigned long long>(forced_resizes));
	FrameGen::Shutdown(static_cast<VkDevice>(g_gfx.device));
	std::fflush(stdout);
	TerminateProcess(GetCurrentProcess(), 0);
	return 0;
}
