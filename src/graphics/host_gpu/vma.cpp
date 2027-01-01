#include "graphics/host_gpu/vulkanCommon.h"

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#pragma clang diagnostic ignored "-Wunused-private-field"
#pragma clang diagnostic ignored "-Wunused-variable"
#endif

#define VMA_IMPLEMENTATION
#include <vk_mem_alloc.h>

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#include "common/assert.h"
#include "common/hostStats.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/vramPolicy.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Libs::Graphics {

namespace {

// Deleted images are kept for reuse by an image created with the same parameters: the texture
// cache recreates images whose use alternates (for example a buffer rendered as a color target
// and sampled as a depth texture every frame), and each dedicated allocation can stall the driver
// for hundreds of milliseconds when video memory is under pressure.
struct RecycledImage {
	vk::ImageCreateInfo create;
	VkImage             image      = VK_NULL_HANDLE;
	VmaAllocation       allocation = nullptr;
	uint64_t            size       = 0;
	std::chrono::steady_clock::time_point time {};
};

// A list of 32 was always full of small streamed textures: the large targets dropped out before the next frame needed
// them, and the draw thread gave their memory back to the driver (0.45 ms a frame). KYTY_RECYCLE_IMAGES overrides.
// What nobody asked for in two seconds goes, at most four a call: the list holds the images that really come back.
size_t                              g_recycled_images_max = 256;
constexpr std::chrono::milliseconds RecycledImageAge {2000};
constexpr int                       RecycledImagesPerCall = 4;
// NHL 27 frees and recreates about seven aliased full-screen targets (some 125 MiB) every frame.
// Cards with little video memory keep less (SmallVideoMemory, CreateAllocator).
uint64_t g_recycled_bytes_max = 768ull * 1024 * 1024;

// KYTY_DBG_VRAM_RESERVE_HIDE=1 (tests only, with KYTY_DBG_VRAM_RESERVE_MB): the held test block is taken out of the
// card size, the budget and the usage that the emulator sees. The cleaners' limits, the block sizes and the free thread
// then act as on a card that has only the rest. Without it the cleaners count the block as game memory and clean harder
// than on a real small card. 0 when off: the subtractions below change nothing.
uint64_t g_hidden_vram = 0;
// The part of the hidden block that is really held: taken out of the usage. The same as g_hidden_vram, but 0
// with KYTY_DBG_VRAM_RESERVE_NOHOLD=1 (tests only): then no block is held, and only the budget and the card size
// are made smaller. The cleaners work as on the small card while the card has free memory. It separates the
// cost of the cleaners' own work from the cost of real memory pressure.
uint64_t g_hidden_usage = 0;

std::mutex                 g_recycled_mutex;
std::vector<RecycledImage> g_recycled;
uint64_t                   g_recycled_bytes = 0;
uint64_t                   g_recycled_hits    = 0; // images that got their memory from the list
uint64_t                   g_recycled_misses  = 0; // images with new memory
uint64_t                   g_recycled_evicted = 0; // images that left the list unused

// KYTY_MEM_REPORT=1 (diagnostic): which images hold the video memory. Off: one branch per image.
struct ReportedImage {
	vk::ImageCreateInfo create;
	uint64_t            size = 0;
};
std::mutex                                 g_report_mutex;
std::unordered_map<VkImage, ReportedImage> g_report_images;

bool MemoryReportEnabled() {
	static const bool enabled = std::getenv("KYTY_MEM_REPORT") != nullptr;
	return enabled;
}

void ReportImageCreated(VmaAllocator allocator, VkImage image, VmaAllocation allocation, const vk::ImageCreateInfo& create) {
	VmaAllocationInfo info {};
	vmaGetAllocationInfo(allocator, allocation, &info);
	std::lock_guard lock(g_report_mutex);
	g_report_images[image] = {create, info.size};
}

void ReportImageDeleted(VkImage image) {
	std::lock_guard lock(g_report_mutex);
	g_report_images.erase(image);
}

void PrintMemoryReport() {
	struct Group {
		uint64_t bytes = 0;
		uint32_t count = 0;
	};
	std::map<std::string, Group> groups;
	Group                        targets;
	Group                        sampled;
	{
		std::lock_guard lock(g_report_mutex);
		for (const auto& [image, entry]: g_report_images) {
			const auto& c      = entry.create;
			const bool  target = static_cast<bool>(c.usage & (vk::ImageUsageFlagBits::eColorAttachment |
			                                                 vk::ImageUsageFlagBits::eDepthStencilAttachment));
			char key[160];
			std::snprintf(key, sizeof(key), "%s %s %ux%ux%u layers=%u mips=%u%s", target ? "target" : "texture",
			              vk::to_string(c.format).c_str(), c.extent.width, c.extent.height, c.extent.depth, c.arrayLayers,
			              c.mipLevels, (c.usage & vk::ImageUsageFlagBits::eStorage) ? " storage" : "");
			auto& group = groups[key];
			group.bytes += entry.size;
			group.count++;
			auto& sum = target ? targets : sampled;
			sum.bytes += entry.size;
			sum.count++;
		}
	}
	std::vector<std::pair<std::string, Group>> sorted(groups.begin(), groups.end());
	std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second.bytes > b.second.bytes; });
	printf("NHL27MEMREP: images %u (targets %u = %" PRIu64 " MB, textures %u = %" PRIu64 " MB), %zu groups\n",
	       targets.count + sampled.count, targets.count, targets.bytes >> 20u, sampled.count, sampled.bytes >> 20u,
	       sorted.size());
	for (size_t i = 0; i < std::min<size_t>(sorted.size(), 60); i++) {
		printf("NHL27MEMREP: %8.1f MB n=%-4u %s\n", static_cast<double>(sorted[i].second.bytes) / 1048576.0,
		       sorted[i].second.count, sorted[i].first.c_str());
	}
}

bool Recyclable(const vk::ImageCreateInfo& create) {
	return create.pNext == nullptr && create.tiling == vk::ImageTiling::eOptimal &&
	       create.sharingMode == vk::SharingMode::eExclusive &&
	       create.initialLayout == vk::ImageLayout::eUndefined;
}

bool SameCreateInfo(const vk::ImageCreateInfo& a, const vk::ImageCreateInfo& b) {
	return a.flags == b.flags && a.imageType == b.imageType && a.format == b.format &&
	       a.extent == b.extent && a.mipLevels == b.mipLevels && a.arrayLayers == b.arrayLayers &&
	       a.samples == b.samples && a.usage == b.usage;
}

bool FreeThreadOn() {
	static const bool on = [] {
		const char* value = std::getenv("KYTY_FREE_THREAD");
		return value == nullptr || value[0] != '0';
	}();
	return on;
}

// The helper thread of DestroyBufferLater / DestroyImageLater. Lives until the process ends.
class FreeThread {
public:
	struct Item {
		VmaAllocator  allocator  = nullptr;
		VkBuffer      buffer     = VK_NULL_HANDLE;
		VkImage       image      = VK_NULL_HANDLE;
		VmaAllocation allocation = nullptr;
	};

	static FreeThread& Instance() {
		static auto* instance = new FreeThread;
		return *instance;
	}
	void Push(const Item& item) {
		{
			std::lock_guard lock(m_mutex);
			m_items.push_back(item);
		}
		m_wake.notify_one();
	}
	// Returns whether there was something to wait for.
	bool Drain() {
		std::unique_lock lock(m_mutex);
		const bool       waited = m_busy || !m_items.empty();
		m_idle.wait(lock, [this] { return !m_busy && m_items.empty(); });
		return waited;
	}

private:
	FreeThread() {
		std::thread([this] { Run(); }).detach();
	}
	void Run() {
		using Clock = std::chrono::steady_clock;
		std::vector<Item> items;
		auto              report = Clock::now() + std::chrono::seconds(10);
		uint32_t          count = 0;
		uint32_t          longest_group = 0;
		double            total_ms = 0.0;
		double            longest_ms = 0.0;
		while (true) {
			{
				std::unique_lock lock(m_mutex);
				m_busy = false;
				if (m_items.empty()) {
					m_idle.notify_all();
				}
				m_wake.wait(lock, [this] { return !m_items.empty(); });
				items.swap(m_items);
				m_busy = true;
			}
			const auto begin = Clock::now();
			for (const auto& item: items) {
				if (item.buffer != VK_NULL_HANDLE) {
					vmaDestroyBuffer(item.allocator, item.buffer, item.allocation);
				} else {
					vmaDestroyImage(item.allocator, item.image, item.allocation);
				}
			}
			const auto end = Clock::now();
			const auto ms  = std::chrono::duration<double, std::milli>(end - begin).count();
			count += static_cast<uint32_t>(items.size());
			total_ms += ms;
			if (ms > longest_ms) {
				longest_ms    = ms;
				longest_group = static_cast<uint32_t>(items.size());
			}
			items.clear();
			if (end >= report) {
				std::printf("NHL27FREE: n=%u ms=%.1f longest=%.1f (%u blocks)\n", count, total_ms, longest_ms, longest_group);
				std::fflush(stdout);
				report        = end + std::chrono::seconds(10);
				count         = 0;
				longest_group = 0;
				total_ms      = 0.0;
				longest_ms    = 0.0;
			}
		}
	}

	std::mutex              m_mutex;
	std::condition_variable m_wake;
	std::condition_variable m_idle;
	std::vector<Item>       m_items;
	bool                    m_busy = false;
};

// Whether the helper thread frees the block. Not when video memory is over 85 % of its budget: there the next allocation
// needs the memory at once, or it goes to system memory.
bool FreeLater(VmaAllocator allocator) {
	if (!FreeThreadOn()) {
		return false;
	}
	const VkPhysicalDeviceMemoryProperties* properties = nullptr;
	vmaGetMemoryProperties(allocator, &properties);
	VmaBudget budgets[VK_MAX_MEMORY_HEAPS] {};
	vmaGetHeapBudgets(allocator, budgets);
	VkDeviceSize largest = 0;
	VkDeviceSize usage   = 0;
	VkDeviceSize budget  = 0;
	for (uint32_t i = 0; i < properties->memoryHeapCount; i++) {
		const auto& heap = properties->memoryHeaps[i];
		if ((heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0 && heap.size > largest) {
			largest = heap.size;
			usage   = budgets[i].usage;
			budget  = budgets[i].budget;
		}
	}
	usage -= std::min(usage, g_hidden_usage);
	budget -= std::min(budget, g_hidden_vram);
	return usage < budget / 100 * 85;
}

bool DrainFreeThread() {
	return FreeThreadOn() && FreeThread::Instance().Drain();
}

void DestroyRecycledImages(VmaAllocator allocator) {
	(void)DrainFreeThread();
	std::lock_guard lock(g_recycled_mutex);
	for (const auto& entry: g_recycled) {
		vmaDestroyImage(allocator, entry.image, entry.allocation);
	}
	g_recycled.clear();
	g_recycled_bytes = 0;
}

std::atomic<bool>     g_memory_priority {false};
std::atomic<uint64_t> g_image_spills {0};

// Bytes the image needs, without creating it (Vulkan 1.3 vkGetDeviceImageMemoryRequirements); 0 when unknown.
uint64_t ImageMemoryBytes(VmaAllocator allocator, const VkImageCreateInfo* create) noexcept {
	const auto query = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceImageMemoryRequirements;
	if (query == nullptr) {
		return 0;
	}
	VmaAllocatorInfo allocator_info {};
	vmaGetAllocatorInfo(allocator, &allocator_info);
	VkDeviceImageMemoryRequirements info {VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS};
	info.pCreateInfo = create;
	VkMemoryRequirements2 requirements {VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
	query(allocator_info.device, &info, &requirements);
	return requirements.memoryRequirements.size;
}

// The last try of an image allocation (CreateImage, after the kept images were freed): video memory as before; if the
// driver refuses, a memory type outside video memory. Sampling from system memory goes over PCIe and is slower, but
// the game keeps running instead of exiting (a 6 GB card fills up in a match, docs/notes/low-vram-crash-4050.md).
// Game buffers already end up there through VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE (streamBuffer.cpp). The image stays
// where it lands. Noinline and noexcept: CreateImage swaps one call for this one and keeps its PGO profile.
[[gnu::noinline]] VkResult CreateImageOrSpill(VmaAllocator allocator, const VkImageCreateInfo* create,
                                              const VmaAllocationCreateInfo* alloc_info, VkImage* image,
                                              VmaAllocation* allocation) noexcept {
	const VkResult device_result = vmaCreateImage(allocator, create, alloc_info, image, allocation, nullptr);
	if (device_result == VK_SUCCESS) {
		return VK_SUCCESS;
	}
	const VkPhysicalDeviceMemoryProperties* properties = nullptr;
	vmaGetMemoryProperties(allocator, &properties);
	uint32_t system_types = 0;
	for (uint32_t type = 0; type < properties->memoryTypeCount; type++) {
		if ((properties->memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) == 0) {
			system_types |= 1u << type;
		}
	}
	VkResult system_result = VK_ERROR_FEATURE_NOT_PRESENT;
	if (system_types != 0) {
		VmaAllocationCreateInfo system_info {};
		system_info.memoryTypeBits = system_types;
		*image                     = VK_NULL_HANDLE;
		*allocation                = nullptr;
		system_result              = vmaCreateImage(allocator, create, &system_info, image, allocation, nullptr);
	}
	const uint64_t bytes = ImageMemoryBytes(allocator, create);
	const double   mb    = static_cast<double>(bytes) / (1024.0 * 1024.0);
	if (system_result == VK_SUCCESS) {
		const uint64_t count = g_image_spills.fetch_add(1, std::memory_order_relaxed) + 1;
		if ((count & (count - 1)) == 0) { // the 1st, 2nd, 4th, 8th... spill
			std::printf("NHL27VRAM: image %ux%ux%u format=%d layers=%u levels=%u (%.1f MB) placed in system memory, "
			            "video memory full (%s) n=%llu\n",
			            create->extent.width, create->extent.height, create->extent.depth,
			            static_cast<int>(create->format), create->arrayLayers, create->mipLevels, mb,
			            vk::to_string(static_cast<vk::Result>(device_result)).c_str(),
			            static_cast<unsigned long long>(count));
			std::fflush(stdout);
		}
		return VK_SUCCESS;
	}
	std::printf("NHL27VRAM: image %ux%ux%u format=%d layers=%u levels=%u (%.1f MB) refused: video memory %s, system "
	            "memory %s\n",
	            create->extent.width, create->extent.height, create->extent.depth, static_cast<int>(create->format),
	            create->arrayLayers, create->mipLevels, mb,
	            vk::to_string(static_cast<vk::Result>(device_result)).c_str(),
	            vk::to_string(static_cast<vk::Result>(system_result)).c_str());
	Common::PrintOutOfCommit("Vulkan image", bytes);
	std::fflush(stdout);
	return device_result;
}

// KYTY_DBG_VRAM_RESERVE_MB=N (tests only, vramPolicy.h): hold N MB of video memory for the whole run, in 512 MiB
// blocks at the highest priority (when memory priority is on), so a 16 GB card behaves like a smaller one. The blocks
// are never freed; process exit returns them.
// Returns the bytes held.
[[gnu::noinline]] uint64_t ReserveDebugVram(VkDevice device, const vk::PhysicalDeviceMemoryProperties& properties) noexcept {
	const char* env = std::getenv("KYTY_DBG_VRAM_RESERVE_MB");
	const long long reserve_mb = env != nullptr ? std::atoll(env) : 0;
	if (reserve_mb <= 0) {
		return 0;
	}
	uint32_t type_index = UINT32_MAX;
	for (uint32_t type = 0; type < properties.memoryTypeCount; type++) {
		const auto flags = static_cast<VkMemoryPropertyFlags>(properties.memoryTypes[type].propertyFlags);
		if ((flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0 && (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == 0) {
			type_index = type;
			break;
		}
	}
	if (type_index == UINT32_MAX) {
		std::printf("NHL27VRAM: debug reserve skipped, no video-memory type\n");
		return 0;
	}
	constexpr uint64_t Block    = 512ull * 1024 * 1024;
	const uint64_t     wanted   = static_cast<uint64_t>(reserve_mb) * 1024 * 1024;
	const bool         priority = Vram::PriorityEnabled();
	uint64_t           held     = 0;
	uint32_t           blocks   = 0;
	VkResult           result   = VK_SUCCESS;
	while (held < wanted) {
		VkMemoryPriorityAllocateInfoEXT priority_info {VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT};
		priority_info.priority = 1.0f;
		VkMemoryAllocateInfo info {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
		info.pNext           = priority ? &priority_info : nullptr;
		info.allocationSize  = std::min(Block, wanted - held);
		info.memoryTypeIndex = type_index;
		VkDeviceMemory memory = VK_NULL_HANDLE;
		result = VULKAN_HPP_DEFAULT_DISPATCHER.vkAllocateMemory(device, &info, nullptr, &memory);
		if (result != VK_SUCCESS) {
			break;
		}
		held += info.allocationSize;
		blocks++;
	}
	std::printf("NHL27VRAM: debug reserve %llu of %lld MB held in %u blocks (priority=%s, type %u)%s%s\n",
	            static_cast<unsigned long long>(held >> 20u), reserve_mb, blocks, priority ? "1.0" : "default",
	            type_index, result == VK_SUCCESS ? "" : ", stopped: ",
	            result == VK_SUCCESS ? "" : vk::to_string(static_cast<vk::Result>(result)).c_str());
	std::fflush(stdout);
	return held;
}

// Megabytes from an environment variable, or the default.
uint64_t MegabytesFromEnv(const char* name, uint64_t fallback) {
	const char*     env = std::getenv(name);
	const long long mb  = env != nullptr ? std::atoll(env) : 0;
	return mb > 0 ? static_cast<uint64_t>(mb) * 1024 * 1024 : fallback;
}

// The largest video memory heap.
uint64_t VideoMemorySize(const vk::PhysicalDeviceMemoryProperties& properties) {
	uint64_t size = 0;
	for (uint32_t heap = 0; heap < properties.memoryHeapCount; heap++) {
		if (properties.memoryHeaps[heap].flags & vk::MemoryHeapFlagBits::eDeviceLocal) {
			size = std::max<uint64_t>(size, properties.memoryHeaps[heap].size);
		}
	}
	return size;
}

} // namespace

namespace Vram {

bool PageableWanted() noexcept {
	static const bool wanted = [] {
		const char* value = std::getenv("KYTY_VRAM_PAGEABLE");
		return value == nullptr || value[0] != '0';
	}();
	return wanted;
}

void SetPriorityEnabled(bool enabled) noexcept {
	g_memory_priority.store(enabled, std::memory_order_relaxed);
}

bool PriorityEnabled() noexcept {
	return g_memory_priority.load(std::memory_order_relaxed);
}

static thread_local bool t_high_priority = false;

bool KeepWork() noexcept {
	static const bool wanted = [] {
		const char* value = std::getenv("KYTY_VRAM_KEEP_WORK");
		return value == nullptr || value[0] != '0';
	}();
	return wanted && PriorityEnabled();
}

bool BufferMayExceedBudget(VmaAllocator allocator, uint64_t size) noexcept {
	static const uint64_t over = [] {
		const char* value = std::getenv("KYTY_VRAM_KEEP_OVER_MB");
		return (value != nullptr ? std::strtoull(value, nullptr, 10) : uint64_t {512}) << 20u;
	}();
	if (!KeepWork()) {
		return false;
	}
	if (size >= (uint64_t {8} << 20u)) {
		return true;
	}
	const VkPhysicalDeviceMemoryProperties* properties = nullptr;
	vmaGetMemoryProperties(allocator, &properties);
	VmaBudget budgets[VK_MAX_MEMORY_HEAPS] {};
	vmaGetHeapBudgets(allocator, budgets);
	uint32_t card = 0; // The largest video memory heap.
	uint64_t most = 0;
	for (uint32_t heap = 0; heap < properties->memoryHeapCount; heap++) {
		if ((properties->memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0 &&
		    properties->memoryHeaps[heap].size > most) {
			most = properties->memoryHeaps[heap].size;
			card = heap;
		}
	}
	return budgets[card].usage + size <= budgets[card].budget + over;
}

PriorityScope::PriorityScope(bool high) noexcept: m_previous(t_high_priority) {
	t_high_priority = high && KeepWork();
}

PriorityScope::~PriorityScope() {
	t_high_priority = m_previous;
}

} // namespace Vram

// Diagnostic, always on: an allocation or a free of video memory that takes 20 ms or more gets a line (at most 400).
// On a card that is nearly full, Windows may have to move other memory before it can give a new block.
static void SlowMemoryCallLog(const char* what, std::chrono::steady_clock::time_point start, uint64_t bytes,
                              uint32_t type) noexcept {
	const std::chrono::duration<double, std::milli> wall = std::chrono::steady_clock::now() - start;
	static std::atomic<uint32_t> lines {0};
	if (wall.count() >= 20.0 && lines.fetch_add(1, std::memory_order_relaxed) < 400) {
		std::printf("NHL27SLOWMEM: %s ms=%.1f mb=%.1f type=%u\n", what, wall.count(),
		            static_cast<double>(bytes) / (1024.0 * 1024.0), type);
		std::fflush(stdout);
	}
}

static VKAPI_ATTR VkResult VKAPI_CALL TimedAllocateMemory(VkDevice device, const VkMemoryAllocateInfo* info,
                                                          const VkAllocationCallbacks* callbacks,
                                                          VkDeviceMemory* memory) {
	const auto start = std::chrono::steady_clock::now();
	// The allocator adds no priority of its own (VMA_ALLOCATOR_CREATE_EXT_MEMORY_PRIORITY_BIT is not set).
	VkMemoryPriorityAllocateInfoEXT priority {VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT};
	VkMemoryAllocateInfo            prioritized = *info;
	if (Vram::t_high_priority) {
		priority.pNext    = info->pNext;
		priority.priority = 1.0f;
		prioritized.pNext = &priority;
	}
	const auto result = VULKAN_HPP_DEFAULT_DISPATCHER.vkAllocateMemory(device, &prioritized, callbacks, memory);
	SlowMemoryCallLog("allocate", start, info->allocationSize, info->memoryTypeIndex);
	return result;
}

static VKAPI_ATTR void VKAPI_CALL TimedFreeMemory(VkDevice device, VkDeviceMemory memory,
                                                  const VkAllocationCallbacks* callbacks) {
	const auto start = std::chrono::steady_clock::now();
	VULKAN_HPP_DEFAULT_DISPATCHER.vkFreeMemory(device, memory, callbacks);
	SlowMemoryCallLog("free", start, 0, 0);
}

bool GraphicContext::CreateAllocator() {
	KYTY_PROFILER_FUNCTION();
	EXIT_IF(instance == nullptr || physical_device == nullptr || device == nullptr ||
	        allocator != nullptr);

	VmaVulkanFunctions functions {};
	functions.vkGetInstanceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr;
	functions.vkGetDeviceProcAddr   = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
	// The allocator takes the functions that are set here and looks up the rest itself.
	functions.vkAllocateMemory = TimedAllocateMemory;
	functions.vkFreeMemory     = TimedFreeMemory;

	VmaAllocatorCreateInfo info {};
	info.instance         = instance;
	info.physicalDevice   = physical_device;
	info.device           = device;
	info.pVulkanFunctions = &functions;
	info.vulkanApiVersion = VULKAN_TARGET_API_VERSION;
	info.flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
	if (memory_budget_ext_enabled) {
		info.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
	}

	// Cards with up to 9 GiB: smaller blocks (less unused space in half-filled ones) and fewer kept images.
	// Up to 7 GiB: still less of both (6 GB card: a quarter of the pauses over 100 ms, 1 % low 10 -> 31 fps).
	// KYTY_VMA_BLOCK_MB and KYTY_RECYCLE_MB override.
	constexpr uint64_t MiB   = 1024 * 1024;
	const char*        hide  = std::getenv("KYTY_DBG_VRAM_RESERVE_HIDE");
	const uint64_t     hidden =
	    hide != nullptr && std::atoi(hide) == 1 ? MegabytesFromEnv("KYTY_DBG_VRAM_RESERVE_MB", 0) : 0;
	const uint64_t     card  = VideoMemorySize(physical_device_memory_properties);
	const uint64_t     video = card - std::min(card, hidden);
	const bool         small = video != 0 && video <= 9ull * 1024 * MiB;
	const bool         least = small && video <= 7ull * 1024 * MiB;
	info.preferredLargeHeapBlockSize = MegabytesFromEnv("KYTY_VMA_BLOCK_MB", least ? 16 * MiB : small ? 64 * MiB : 0);
	g_recycled_bytes_max             = MegabytesFromEnv("KYTY_RECYCLE_MB", least ? 64 * MiB : small ? 256 * MiB : g_recycled_bytes_max);
	if (const char* images = std::getenv("KYTY_RECYCLE_IMAGES"); images != nullptr && std::atoi(images) > 0) {
		g_recycled_images_max = static_cast<size_t>(std::atoi(images));
	}
	std::printf("NHL27VRAM: video memory %llu MB, blocks %llu MB%s, kept images %llu MB\n",
	            static_cast<unsigned long long>(video / MiB),
	            static_cast<unsigned long long>(info.preferredLargeHeapBlockSize != 0 ? info.preferredLargeHeapBlockSize / MiB : 256),
	            small ? " (small card)" : "", static_cast<unsigned long long>(g_recycled_bytes_max / MiB));
	std::fflush(stdout);

	const auto result = static_cast<vk::Result>(vmaCreateAllocator(&info, &allocator));
	if (result != vk::Result::eSuccess) {
		LOGF("vmaCreateAllocator failed: %s\n", vk::to_string(result).c_str());
		return false;
	}
	const char*    no_hold_env = std::getenv("KYTY_DBG_VRAM_RESERVE_NOHOLD");
	const bool     no_hold     = hidden != 0 && no_hold_env != nullptr && std::atoi(no_hold_env) == 1;
	const uint64_t held =
	    no_hold ? 0 : ReserveDebugVram(static_cast<VkDevice>(device), physical_device_memory_properties);
	if (no_hold) {
		std::printf("NHL27VRAM: debug reserve not held (NOHOLD): budget and card size without %llu MB, usage as it is\n",
		            static_cast<unsigned long long>(hidden >> 20u));
	}
	if (hidden != 0) {
		g_hidden_vram  = no_hold ? hidden : held;
		g_hidden_usage = held;
		std::printf("NHL27VRAM: debug reserve hidden: the emulator sees a %llu MB card, budget and usage without the "
		            "%llu MB block\n",
		            static_cast<unsigned long long>(video / MiB), static_cast<unsigned long long>(held / MiB));
		std::fflush(stdout);
	}
	return true;
}

void GraphicContext::DestroyAllocator() {
	if (allocator == nullptr) {
		return;
	}
	DestroyRecycledImages(allocator);
	vmaDestroyAllocator(allocator);
	allocator = nullptr;
}

// NHL27VMASPLIT (KYTY_MEM_REPORT=1): where the allocator's memory is, per memory type. "VMA heap" gives only block
// bytes against bytes in use, and a dedicated allocation counts there as a block with no unused space. Here: the
// shared blocks alone (count, bytes, unused bytes, how many are empty or half empty, the largest free range, images
// and buffers in them), and the dedicated allocations (count, bytes, images and buffers). Read from the allocator's
// own statistics text, so it follows what the allocator has, not what this file counted.
[[gnu::noinline]] static void PrintAllocatorSplit(VmaAllocator allocator, const vk::PhysicalDeviceMemoryProperties& properties) {
	char* text = nullptr;
	vmaBuildStatsString(allocator, &text, VK_TRUE);
	if (text == nullptr) {
		return;
	}
	struct Split {
		uint32_t blocks = 0, empty = 0, half_empty = 0, dedicated = 0;
		uint64_t block_bytes = 0, unused = 0, largest_free = 0, pooled_image = 0, pooled_buffer = 0;
		uint64_t dedicated_bytes = 0, dedicated_image = 0, dedicated_buffer = 0;
	};
	Split    types[VK_MAX_MEMORY_TYPES] {};
	enum class Mode { None, Blocks, Dedicated };
	Mode     mode        = Mode::None;
	uint32_t type        = VK_MAX_MEMORY_TYPES;
	uint64_t block_total = 0, block_unused = 0;
	char     kind[24] {};
	const auto is_key = [](const char* key, size_t length, const char* name) {
		return std::strlen(name) == length && std::memcmp(key, name, length) == 0;
	};
	for (const char* p = text; *p != '\0';) {
		if (*p != '"') {
			p++;
			continue;
		}
		const char* key = ++p;
		while (*p != '\0' && *p != '"') {
			p += (*p == '\\' && p[1] != '\0') ? 2 : 1;
		}
		const auto length = static_cast<size_t>(p - key);
		if (*p == '"') p++;
		while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++;
		if (*p != ':') {
			continue; // a string that is not a key
		}
		p++;
		while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++;
		if (length > 5 && std::memcmp(key, "Type ", 5) == 0 && *p == '{') {
			type = static_cast<uint32_t>(std::strtoul(key + 5, nullptr, 10));
			mode = Mode::None;
			continue;
		}
		if (is_key(key, length, "Blocks")) {
			mode = Mode::Blocks;
			continue;
		}
		if (is_key(key, length, "DedicatedAllocations")) {
			mode = Mode::Dedicated;
			continue;
		}
		if (is_key(key, length, "CustomPools") || is_key(key, length, "DefaultPools")) {
			mode = Mode::None;
			type = VK_MAX_MEMORY_TYPES;
			continue;
		}
		if (type >= VK_MAX_MEMORY_TYPES || mode == Mode::None) {
			continue;
		}
		auto& split = types[type];
		if (*p == '"') {
			if (is_key(key, length, "Type")) {
				size_t n = 0;
				for (const char* v = p + 1; *v != '\0' && *v != '"' && n + 1 < sizeof(kind); v++) kind[n++] = *v;
				kind[n] = '\0';
			}
			continue;
		}
		if (*p < '0' || *p > '9') {
			continue;
		}
		const uint64_t value = std::strtoull(p, nullptr, 10);
		if (mode == Mode::Blocks) {
			if (is_key(key, length, "TotalBytes")) {
				block_total = value;
			} else if (is_key(key, length, "UnusedBytes")) {
				block_unused = value;
			} else if (is_key(key, length, "Allocations")) {
				split.blocks++;
				split.block_bytes += block_total;
				split.unused += block_unused;
				split.empty += value == 0 ? 1u : 0u;
				split.half_empty += value != 0 && block_unused * 2 >= block_total ? 1u : 0u;
			} else if (is_key(key, length, "Size")) {
				if (std::strcmp(kind, "FREE") == 0) {
					split.largest_free = std::max(split.largest_free, value);
				} else if (std::strncmp(kind, "IMAGE", 5) == 0) {
					split.pooled_image += value;
				} else {
					split.pooled_buffer += value;
				}
			}
		} else if (is_key(key, length, "Size")) {
			split.dedicated++;
			split.dedicated_bytes += value;
			(std::strncmp(kind, "IMAGE", 5) == 0 ? split.dedicated_image : split.dedicated_buffer) += value;
		}
	}
	vmaFreeStatsString(allocator, text);
	const auto mb = [](uint64_t bytes) { return static_cast<unsigned long long>(bytes >> 20u); };
	for (uint32_t i = 0; i < properties.memoryTypeCount && i < VK_MAX_MEMORY_TYPES; i++) {
		const auto& t = types[i];
		if (t.blocks == 0 && t.dedicated == 0) {
			continue;
		}
		std::printf("NHL27VMASPLIT type=%u heap=%u blocks=%u block_mb=%llu unused_mb=%llu empty=%u half_empty=%u "
		            "largest_free_mb=%llu pooled_image_mb=%llu pooled_buffer_mb=%llu dedicated=%u dedicated_mb=%llu "
		            "dedicated_image_mb=%llu dedicated_buffer_mb=%llu\n",
		            i, properties.memoryTypes[i].heapIndex, t.blocks, mb(t.block_bytes), mb(t.unused), t.empty, t.half_empty,
		            mb(t.largest_free), mb(t.pooled_image), mb(t.pooled_buffer), t.dedicated, mb(t.dedicated_bytes),
		            mb(t.dedicated_image), mb(t.dedicated_buffer));
	}
}

void GraphicContext::LogMemoryBudget() const {
	if (allocator == nullptr || physical_device == nullptr) {
		return;
	}

	const auto& properties = GetPhysicalDeviceMemoryProperties();
	VmaBudget   budgets[VK_MAX_MEMORY_HEAPS] {};
	vmaGetHeapBudgets(allocator, budgets);
	uint64_t memory_objects = 0;
	for (uint32_t i = 0; i < properties.memoryHeapCount; i++) {
		// printf, not LOGF: LOGF is silent by default and these lines explain allocation failures.
		printf("VMA heap %u: usage=%" PRIu64 ", budget=%" PRIu64 ", allocation=%" PRIu64
		       ", blocks=%" PRIu64 ", block_count=%u, allocation_count=%u\n",
		       i, static_cast<uint64_t>(budgets[i].usage), static_cast<uint64_t>(budgets[i].budget),
		       static_cast<uint64_t>(budgets[i].statistics.allocationBytes),
		       static_cast<uint64_t>(budgets[i].statistics.blockBytes),
		       budgets[i].statistics.blockCount, budgets[i].statistics.allocationCount);
		memory_objects += budgets[i].statistics.blockCount;
	}
	// Every VMA block and every dedicated allocation is one VkDeviceMemory object; the driver
	// refuses new ones past maxMemoryAllocationCount even with memory free.
	printf("VMA memory objects: %" PRIu64 " of maxMemoryAllocationCount=%u\n", memory_objects,
	       physical_device.getProperties().limits.maxMemoryAllocationCount);
	// Deleted images kept for reuse still hold video memory (counted in heap 0's usage above).
	size_t   recycled_count = 0;
	uint64_t recycled_bytes = 0;
	uint64_t recycled_stats[3] {};
	{
		std::lock_guard lock(g_recycled_mutex);
		recycled_count = g_recycled.size();
		recycled_bytes = g_recycled_bytes;
		recycled_stats[0] = g_recycled_hits;
		recycled_stats[1] = g_recycled_misses;
		recycled_stats[2] = g_recycled_evicted;
	}
	printf("VMA recycled images: %zu kept, %" PRIu64 " MB; images placed in system memory so far: %" PRIu64 "; reused %" PRIu64 ", new %" PRIu64 ", dropped %" PRIu64 "\n",
	       recycled_count, recycled_bytes >> 20u, g_image_spills.load(std::memory_order_relaxed), recycled_stats[0],
	       recycled_stats[1], recycled_stats[2]);
	if (MemoryReportEnabled()) {
		PrintAllocatorSplit(allocator, properties);
		PrintMemoryReport();
	}
}

[[gnu::noinline]] void DestroyBufferLater(VmaAllocator allocator, VkBuffer buffer, VmaAllocation allocation) {
	if (!FreeLater(allocator)) {
		vmaDestroyBuffer(allocator, buffer, allocation);
		return;
	}
	FreeThread::Instance().Push({.allocator = allocator, .buffer = buffer, .allocation = allocation});
}

[[gnu::noinline]] void DestroyImageLater(VmaAllocator allocator, VkImage image, VmaAllocation allocation) {
	if (!FreeLater(allocator)) {
		vmaDestroyImage(allocator, image, allocation);
		return;
	}
	FreeThread::Instance().Push({.allocator = allocator, .image = image, .allocation = allocation});
}

[[gnu::noinline]] VkResult CreateBufferOrDrain(VmaAllocator allocator, const VkBufferCreateInfo* buffer_info,
                                               const VmaAllocationCreateInfo* allocation_info, VkBuffer* buffer,
                                               VmaAllocation* allocation, VmaAllocationInfo* result) {
	const auto created = vmaCreateBuffer(allocator, buffer_info, allocation_info, buffer, allocation, result);
	if (created == VK_SUCCESS || !DrainFreeThread()) {
		return created;
	}
	return vmaCreateBuffer(allocator, buffer_info, allocation_info, buffer, allocation, result);
}

void GraphicContext::ReleaseRecycledImages() {
	if (allocator != nullptr) {
		DestroyRecycledImages(allocator);
	}
}

uint64_t GraphicContext::GetDeviceMemoryUsage() const {
	if (!CanReportMemoryUsage() || allocator == nullptr) {
		return 0;
	}
	VmaBudget budgets[VK_MAX_MEMORY_HEAPS] {};
	vmaGetHeapBudgets(allocator, budgets);
	const bool discrete =
	    physical_device_properties.deviceType == vk::PhysicalDeviceType::eDiscreteGpu;
	uint64_t usage = 0;
	for (uint32_t heap = 0; heap < physical_device_memory_properties.memoryHeapCount; heap++) {
		const bool device_local =
		    static_cast<bool>(physical_device_memory_properties.memoryHeaps[heap].flags &
		                      vk::MemoryHeapFlagBits::eDeviceLocal);
		if (!discrete || device_local) {
			usage += budgets[heap].usage;
		}
	}
	return usage - std::min(usage, g_hidden_usage);
}

// KYTY_GC_SMALL_CARD=1 (test, off by default): the cleaners' limits follow the budget of the operating system in each
// run. The start-up limits leave 2.2 GB of an 8 GB card unused, but the higher limits were worse in the imitation of
// an 8 GB card (2026-11-30: 28 fps against 59.8): the game's pictures grew from 2.0 to 2.7-3 GB and the process went
// over its budget, so Windows moved memory out.
//
// Without it: when another program takes the card's memory in play, Windows lowers our budget, and limits from start-up
// leave us over it (a player's report: about 10 fps until the end). So the limits go down with the budget once it is
// under 3/4 of the start's, and back up over 7/8. Never above the start-up limits. KYTY_GC_FOLLOW_BUDGET=0 turns it off.
bool GraphicContext::FollowBudget(uint64_t start_pressure, uint64_t start_critical, uint64_t& pressure,
                                  uint64_t& critical) const {
	static const int mode = [] {
		const char* value = std::getenv("KYTY_GC_SMALL_CARD");
		return value != nullptr ? std::atoi(value) : 0;
	}();
	static const bool follow = [] {
		const char* value = std::getenv("KYTY_GC_FOLLOW_BUDGET");
		return value == nullptr || value[0] != '0';
	}();
	if ((mode != 1 && !follow) || allocator == nullptr || !CanReportMemoryUsage() ||
	    physical_device_properties.deviceType != vk::PhysicalDeviceType::eDiscreteGpu) {
		return false;
	}
	static std::atomic<uint32_t> calls {0}; // two callers: each looks at the budget in one of 64 runs
	if (mode != 1 && (calls.fetch_add(1, std::memory_order_relaxed) & 127u) > 1) {
		return false;
	}
	VmaBudget budgets[VK_MAX_MEMORY_HEAPS] {};
	vmaGetHeapBudgets(allocator, budgets);
	uint64_t budget = 0;
	for (uint32_t heap = 0; heap < physical_device_memory_properties.memoryHeapCount; heap++) {
		if (physical_device_memory_properties.memoryHeaps[heap].flags & vk::MemoryHeapFlagBits::eDeviceLocal) {
			budget += budgets[heap].budget;
		}
	}
	budget -= std::min(budget, g_hidden_vram);
	constexpr uint64_t MiB = 1024ull * 1024;
	if (mode == 1) {
		critical = std::max(budget, 2688 * MiB) - 640 * MiB;
		pressure = std::max(budget, 2688 * MiB) - 1280 * MiB;
		return true;
	}
	static const uint64_t    start = budget;
	static std::atomic<bool> low {false};
	static std::atomic<bool> lowered {false}; // before the first time, the limits are left alone
	const bool               was = low.load(std::memory_order_relaxed);
	const bool               now = was ? budget < start / 8 * 7 : budget < start / 4 * 3;
	if (now != was && low.exchange(now) == was) {
		std::printf("NHL27GCLIMIT: the card's budget is %llu MB, %llu MB at the start: limits %s\n",
		            static_cast<unsigned long long>(budget / MiB), static_cast<unsigned long long>(start / MiB),
		            now ? "lowered" : "back to the start's");
		std::fflush(stdout);
	}
	if (now) {
		lowered.store(true, std::memory_order_relaxed);
		const auto lower = [&](uint64_t limit, uint64_t floor) {
			return std::min(limit, std::max(limit / MiB * (budget / MiB) / std::max<uint64_t>(start / MiB, 1) * MiB, floor));
		};
		pressure = lower(start_pressure, 1536 * MiB);
		critical = lower(start_critical, 2048 * MiB);
	} else if (lowered.load(std::memory_order_relaxed)) {
		pressure = start_pressure;
		critical = start_critical;
	}
	return now;
}

uint32_t GraphicContext::GetHeapUsage(std::span<HeapUsage, VK_MAX_MEMORY_HEAPS> heaps) const {
	if (allocator == nullptr) {
		return 0;
	}
	VmaBudget budgets[VK_MAX_MEMORY_HEAPS] {};
	vmaGetHeapBudgets(allocator, budgets);
	const auto count = physical_device_memory_properties.memoryHeapCount;
	for (uint32_t heap = 0; heap < count; heap++) {
		const auto& properties = physical_device_memory_properties.memoryHeaps[heap];
		heaps[heap] = {.usage        = budgets[heap].usage,
		               .budget       = budgets[heap].budget,
		               .allocations  = budgets[heap].statistics.allocationCount,
		               .device_local = static_cast<bool>(properties.flags &
		                                                 vk::MemoryHeapFlagBits::eDeviceLocal)};
	}
	return count;
}

uint64_t GraphicContext::GetTotalMemoryBudget() const {
	if (allocator == nullptr) {
		return 0;
	}
	VmaBudget budgets[VK_MAX_MEMORY_HEAPS] {};
	vmaGetHeapBudgets(allocator, budgets);
	const bool discrete =
	    physical_device_properties.deviceType == vk::PhysicalDeviceType::eDiscreteGpu;
	uint64_t budget = 0;
	uint64_t local  = 0;
	uint64_t usage  = 0;
	for (uint32_t heap = 0; heap < physical_device_memory_properties.memoryHeapCount; heap++) {
		const auto& properties = physical_device_memory_properties.memoryHeaps[heap];
		const bool  device_local =
		    static_cast<bool>(properties.flags & vk::MemoryHeapFlagBits::eDeviceLocal);
		if (device_local) {
			local += properties.size;
		}
		if (!discrete || device_local) {
			budget += CanReportMemoryUsage() ? budgets[heap].budget : properties.size;
			usage += CanReportMemoryUsage() ? budgets[heap].usage : 0;
		}
	}
	budget -= std::min(budget, g_hidden_vram);
	local -= std::min(local, g_hidden_vram);
	usage -= std::min(usage, g_hidden_usage);
	if (discrete) {
		return budget - std::min<uint64_t>(budget / 8, 1024ull * 1024 * 1024);
	}
	constexpr uint64_t system_reserve = 8ull * 1024 * 1024 * 1024;
	const auto         available      = budget > usage ? budget - usage : uint64_t {0};
	return std::max(local, available > system_reserve ? available - system_reserve : uint64_t {0});
}

bool GraphicContext::CreateImage(const vk::ImageCreateInfo& image_info, VulkanImage& image) {
	KYTY_PROFILER_FUNCTION();
	EXIT_IF(allocator == nullptr || image.image != nullptr || image.allocation != nullptr);

	VmaAllocationCreateInfo alloc_info {};
	alloc_info.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

	vk::Image::CType native_image = VK_NULL_HANDLE;
	if (Recyclable(image_info)) {
		std::lock_guard lock(g_recycled_mutex);
		const auto      found =
		    std::find_if(g_recycled.begin(), g_recycled.end(), [&](const auto& entry) {
			    return SameCreateInfo(entry.create, image_info);
		    });
		if (found != g_recycled.end()) {
			native_image     = found->image;
			image.allocation = found->allocation;
			g_recycled_bytes -= found->size;
			g_recycled.erase(found);
			g_recycled_hits++;
		} else {
			g_recycled_misses++;
		}
	}
	if (native_image == VK_NULL_HANDLE) {
		// A render target of 512x512 or more has memory of its own, so its priority is not shared with textures.
		const bool target = Vram::KeepWork() &&
		                    static_cast<bool>(image_info.usage & (vk::ImageUsageFlagBits::eColorAttachment |
		                                                          vk::ImageUsageFlagBits::eDepthStencilAttachment)) &&
		                    static_cast<uint64_t>(image_info.extent.width) * image_info.extent.height *
		                            image_info.extent.depth * image_info.arrayLayers >= 512u * 512u;
		if (target) {
			alloc_info.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
		}
		const Vram::PriorityScope priority(target);
		auto result = static_cast<vk::Result>(vmaCreateImage(
		    allocator, static_cast<const vk::ImageCreateInfo::NativeType*>(image_info), &alloc_info,
		    &native_image, &image.allocation, nullptr));
		if (result != vk::Result::eSuccess) {
			// Memory kept for reuse may be what the new image needs; if video memory still refuses,
			// the image goes to system memory (CreateImageOrSpill).
			DestroyRecycledImages(allocator);
			result = static_cast<vk::Result>(CreateImageOrSpill(
			    allocator, static_cast<const vk::ImageCreateInfo::NativeType*>(image_info),
			    &alloc_info, &native_image, &image.allocation));
		}
		if (result != vk::Result::eSuccess) {
			image.image = native_image;
			LogMemoryBudget();
			return false;
		}
	}
	image.image = native_image;
	if (MemoryReportEnabled()) {
		ReportImageCreated(allocator, native_image, image.allocation, image_info);
	}

	image.format     = image_info.format;
	image.image_type = image_info.imageType;
	image.extent     = image_info.extent;
	image.layers     = image_info.arrayLayers;
	image.mip_levels = image_info.mipLevels;
	image.samples    = static_cast<uint32_t>(image_info.samples);
	image.usage      = image_info.usage;
	image.recyclable = Recyclable(image_info);
	image.flags      = image_info.flags;
	image.state      = {.layout = image_info.initialLayout};
	image.subresource_states.clear();

	return true;
}

void GraphicContext::DeleteImage(VulkanImage& image) {
	KYTY_PROFILER_FUNCTION();
	EXIT_IF(allocator == nullptr || image.image == nullptr || image.allocation == nullptr);

	// Deleted images are idle (their owners defer deletion until the GPU is done with them).
	vk::ImageCreateInfo create {};
	create.flags         = image.flags;
	create.imageType     = image.image_type;
	create.format        = image.format;
	create.extent        = image.extent;
	create.mipLevels     = image.mip_levels;
	create.arrayLayers   = image.layers;
	create.samples       = static_cast<vk::SampleCountFlagBits>(image.samples);
	create.tiling        = vk::ImageTiling::eOptimal;
	create.usage         = image.usage;
	create.sharingMode   = vk::SharingMode::eExclusive;
	create.initialLayout = vk::ImageLayout::eUndefined;
	if (image.recyclable) {
		VmaAllocationInfo allocation_info {};
		vmaGetAllocationInfo(allocator, image.allocation, &allocation_info);
		std::lock_guard lock(g_recycled_mutex);
		const auto now = std::chrono::steady_clock::now();
		g_recycled.push_back({create, image.image, image.allocation, allocation_info.size, now});
		g_recycled_bytes += allocation_info.size;
		int aged = 0;
		while (!g_recycled.empty() &&
		       (g_recycled.size() > g_recycled_images_max || g_recycled_bytes > g_recycled_bytes_max ||
		        (now - g_recycled.front().time > RecycledImageAge && aged++ < RecycledImagesPerCall))) {
			const auto& oldest = g_recycled.front();
			if (MemoryReportEnabled()) {
				ReportImageDeleted(oldest.image);
			}
			DestroyImageLater(allocator, oldest.image, oldest.allocation);
			g_recycled_bytes -= oldest.size;
			g_recycled_evicted++;
			g_recycled.erase(g_recycled.begin());
		}
	} else {
		if (MemoryReportEnabled()) {
			ReportImageDeleted(image.image);
		}
		DestroyImageLater(allocator, image.image, image.allocation);
	}
	image.image      = nullptr;
	image.allocation = nullptr;
}

} // namespace Libs::Graphics
