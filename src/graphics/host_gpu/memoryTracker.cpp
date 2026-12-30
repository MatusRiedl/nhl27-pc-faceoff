#include "graphics/host_gpu/memoryTracker.h"
#include "graphics/host_gpu/pageWriteSeq.h"

#include "common/alignment.h"
#include "common/assert.h"

#include <chrono>
#include <cstdio>
#include <cstring>

namespace Libs::Graphics {

static_assert(std::atomic<void*>::is_always_lock_free);

MemoryTracker::MemoryTracker(PageManager& page_manager): m_page_manager(page_manager) {
	m_regions = std::make_unique<std::atomic<RegionManager*>[]>(REGION_COUNT);
}

MemoryTracker::~MemoryTracker() = default;

#if KYTY_BUILD == KYTY_BUILD_DEBUG
void MemoryTracker::ValidateGpuDirtyPages(const RangeSet& dirty, uint64_t vaddr, uint64_t size,
                                          const char* operation) const noexcept {
	if (!GuestRange {vaddr, size}.Valid() || (vaddr & (TRACKER_PAGE_SIZE - 1)) != 0 ||
	    (size & (TRACKER_PAGE_SIZE - 1)) != 0) {
		EXIT("MemoryTracker: invalid dirty-page validation range\n");
	}
	for (auto page = vaddr; page < vaddr + size; page += TRACKER_PAGE_SIZE) {
		if (!dirty.Intersects(page, TRACKER_PAGE_SIZE)) {
			EXIT("MemoryTracker: GPU-dirty tracker page has no dirty bytes, operation=%s "
			     "addr=0x%016" PRIx64 "\n",
			     operation, page);
		}
	}
}

void MemoryTracker::ValidateGpuDirtyOwnership(const RangeSet& dirty, uint64_t vaddr, uint64_t size,
                                              const char* operation) {
	ValidateRange(vaddr, size);
	const auto begin = Common::AlignDown(vaddr, TRACKER_PAGE_SIZE);
	const auto end   = Common::AlignUp(vaddr + size, TRACKER_PAGE_SIZE);
	for (auto page = begin; page < end; page += TRACKER_PAGE_SIZE) {
		const bool has_dirty_bytes = dirty.Intersects(page, TRACKER_PAGE_SIZE);
		if (IsRegionGpuModified(page, TRACKER_PAGE_SIZE) != has_dirty_bytes) {
			EXIT("MemoryTracker: tracker and byte ownership disagree, operation=%s "
			     "addr=0x%016" PRIx64 "\n",
			     operation, page);
		}
	}
}
#endif

void MemoryTracker::ValidateRange(uint64_t vaddr, uint64_t size) {
	if (!GuestRange {vaddr, size}.Valid()) {
		EXIT("invalid memory tracker range\n");
	}
}

RegionManager* MemoryTracker::GetOrCreateRegion(uint64_t index) {
	if (auto* manager = m_regions[index].load(std::memory_order_acquire); manager != nullptr) {
		return manager;
	}
	std::lock_guard lock(m_region_mutex);
	if (auto* manager = m_regions[index].load(std::memory_order_acquire); manager != nullptr) {
		return manager;
	}
	auto  manager = std::make_unique<RegionManager>(m_page_manager, index * TRACKER_REGION_SIZE);
	auto* ptr     = manager.get();
	m_region_storage.push_back(std::move(manager));
	m_regions[index].store(ptr, std::memory_order_release);
	QueueCpuDirty(ptr);
	m_cpu_generation.fetch_add(1, std::memory_order_release);
	return ptr;
}

bool MemoryTracker::IsRegionCpuModified(uint64_t vaddr, uint64_t size) {
	CheckNotInUploadCallback();
	return Iterate<true>(vaddr, size, [](RegionManager* manager, uint64_t offset, uint64_t bytes) {
		// Without the region lock: a CPU write the query does not see yet is one that lands after
		// it, and the guest threads' write faults hold the lock across page-protection changes
		// (in-boot A/B: execution time per draw -1.6%).
		if (!manager->HasCpuDirty()) {
			return false;
		}
		return manager->IsModifiedUnlocked<DirtySource::Cpu>(offset, bytes);
	});
}

bool MemoryTracker::IsRegionGpuModified(uint64_t vaddr, uint64_t size) {
	CheckNotInUploadCallback();
	// Most queries touch regions without GPU-dirty pages: answer those without the locks. The
	// flag changes under the region lock, so this is the answer the lock would give at some
	// point during the call.
	if (!MayBeGpuModified(vaddr, size)) {
		ValidateRange(vaddr, size);
		return false;
	}
	return Iterate<false>(vaddr, size, [](RegionManager* manager, uint64_t offset, uint64_t bytes) {
		std::scoped_lock lock(manager->lock);
		return manager->IsModified<DirtySource::Gpu>(offset, bytes);
	});
}

void MemoryTracker::MarkRegionAsCpuModified(uint64_t vaddr, uint64_t size) {
	CheckNotInUploadCallback();
	Iterate<true>(vaddr, size, [this](RegionManager* manager, uint64_t offset, uint64_t bytes) {
		std::scoped_lock lock(manager->lock);
		QueueCpuDirty(manager);
		manager->ChangeState<DirtySource::Cpu, true>(manager->GetCpuAddr() + offset, bytes);
		m_cpu_generation.fetch_add(1, std::memory_order_release);
	});
}

bool MemoryTracker::TryTakeOrderedWrite(uint64_t vaddr, uint64_t size) {
	CheckNotInUploadCallback();
	return !Iterate<true>(vaddr, size, [this](RegionManager* manager, uint64_t offset, uint64_t bytes) {
		std::scoped_lock lock(manager->lock);
		if (manager->IsModified<DirtySource::Gpu>(offset, bytes)) {
			return true;
		}
		QueueCpuDirty(manager);
		manager->TakeOrderedWrite(manager->GetCpuAddr() + offset, bytes);
		m_cpu_generation.fetch_add(1, std::memory_order_release);
		return false;
	});
}

void MemoryTracker::MarkRegionAsGpuModified(uint64_t vaddr, uint64_t size) {
	CheckNotInUploadCallback();
	PageWriteSeq::RaiseCurrent(vaddr, size);
	RetireHotPages(vaddr, size, true, false);
	Iterate<true>(vaddr, size, [](RegionManager* manager, uint64_t offset, uint64_t bytes) {
		std::scoped_lock lock(manager->lock);
		manager->ChangeState<DirtySource::Gpu, true>(manager->GetCpuAddr() + offset, bytes);
	});
}

void MemoryTracker::UnmarkRegionAsGpuModified(uint64_t vaddr, uint64_t size) {
	CheckNotInUploadCallback();
	Iterate<false>(vaddr, size, [](RegionManager* manager, uint64_t offset, uint64_t bytes) {
		std::scoped_lock lock(manager->lock);
		manager->ChangeState<DirtySource::Gpu, false>(manager->GetCpuAddr() + offset, bytes);
	});
}

void MemoryTracker::TakeGpuPagesForCpu(uint64_t vaddr, uint64_t size) {
	CheckNotInUploadCallback();
	// Iterate<true>: the CPU claim creates a region that does not exist yet, as
	// MarkRegionAsCpuModified does (upstream PR 1412).
	Iterate<true>(vaddr, size, [this](RegionManager* manager, uint64_t offset, uint64_t bytes) {
		std::scoped_lock lock(manager->lock);
		const auto       address = manager->GetCpuAddr() + offset;
		manager->ChangeState<DirtySource::Gpu, false>(address, bytes);
		QueueCpuDirty(manager);
		manager->ChangeState<DirtySource::Cpu, true>(address, bytes);
		m_cpu_generation.fetch_add(1, std::memory_order_release);
	});
}

static uint32_t HotSecond() {
	return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(
	                                 std::chrono::steady_clock::now().time_since_epoch())
	                                 .count());
}

void MemoryTracker::NoteHotFault(RegionManager* manager, uint64_t page) noexcept {
	if (!manager->NoteFault(page, HotSecond(), HotPageLimit())) {
		return;
	}
	// A full list only loses a wish: the page asks again in the next second.
	const auto slot = m_hot_wanted_count.fetch_add(1, std::memory_order_relaxed) % m_hot_wanted.size();
	m_hot_wanted[slot].store(manager->GetCpuAddr() + page * TRACKER_PAGE_SIZE, std::memory_order_release);
}

bool MemoryTracker::HotPageChanged(size_t index, bool keep) {
	auto&       hot  = m_hot_pages[index];
	auto*       copy = m_hot_copies.get() + index * TRACKER_PAGE_SIZE;
	const auto* page = reinterpret_cast<const void*>(hot.manager->GetCpuAddr() + hot.page * TRACKER_PAGE_SIZE);
	if (hot.known && std::memcmp(copy, page, TRACKER_PAGE_SIZE) == 0) {
		return false;
	}
	if (keep) {
		std::memcpy(copy, page, TRACKER_PAGE_SIZE);
		hot.known = true;
	}
	return true;
}

void MemoryTracker::ScanHotPages() {
	std::scoped_lock hot_lock(m_hot_mutex);
	const auto       second = HotSecond();
	if (m_hot_wanted_count.load(std::memory_order_relaxed) != 0) {
		m_hot_wanted_count.store(0, std::memory_order_relaxed);
		if (m_hot_copies == nullptr) {
			m_hot_copies = std::make_unique<uint8_t[]>(MaxHotPages * TRACKER_PAGE_SIZE);
			m_hot_pages.reserve(MaxHotPages);
		}
		for (auto& wanted: m_hot_wanted) {
			const auto address = wanted.exchange(0, std::memory_order_acq_rel);
			if (address == 0 || m_hot_pages.size() == MaxHotPages ||
			    std::ranges::find(m_hot_never, address) != m_hot_never.end()) {
				continue;
			}
			auto*      manager = m_regions[address / TRACKER_REGION_SIZE].load(std::memory_order_acquire);
			const auto page    = static_cast<uint32_t>(address % TRACKER_REGION_SIZE / TRACKER_PAGE_SIZE);
			std::scoped_lock lock(manager->lock);
			if (manager->IsHot(page) || manager->IsPageDirty(DirtySource::Gpu, page)) {
				continue;
			}
			manager->SetHot(page);
			m_hot_pages.push_back({manager, page, second, false});
		}
	}
	uint32_t   written = 0;
	const auto start   = std::chrono::steady_clock::now();
	for (size_t i = 0; i < m_hot_pages.size();) {
		auto& hot       = m_hot_pages[i];
		bool  gpu_dirty = false;
		{
			std::scoped_lock lock(hot.manager->lock);
			gpu_dirty = hot.manager->IsPageDirty(DirtySource::Gpu, hot.page);
		}
		if (gpu_dirty) {
			// The card took the page while it became hot: reading it here would fault.
			m_hot_never.push_back(hot.manager->GetCpuAddr() + hot.page * TRACKER_PAGE_SIZE);
			RetireHotPage(i, false);
			continue;
		}
		if (HotPageChanged(i, true)) {
			hot.second = second;
			written++;
			std::scoped_lock lock(hot.manager->lock);
			if (!hot.manager->IsPageDirty(DirtySource::Gpu, hot.page)) {
				QueueCpuDirty(hot.manager);
				hot.manager->MarkHotWritten(hot.page);
				m_cpu_generation.fetch_add(1, std::memory_order_release);
			}
		} else if (second - hot.second > 3) {
			// Not written for a while: a normal page again.
			RetireHotPage(i, true);
			continue;
		}
		i++;
	}
	// NHL27HOTPAGES every 5 s: pages, scans, written pages found and compare time a second.
	static uint64_t scans = 0, found = 0, ns = 0;
	ns += static_cast<uint64_t>((std::chrono::steady_clock::now() - start) / std::chrono::nanoseconds(1));
	static uint32_t last = second;
	scans++;
	found += written;
	if (second - last >= 5) {
		std::printf("NHL27HOTPAGES: pages=%zu never=%zu scans/s=%.0f written/s=%.0f scan_ms/s=%.2f\n", m_hot_pages.size(),
		            m_hot_never.size(), static_cast<double>(scans) / (second - last),
		            static_cast<double>(found) / (second - last), static_cast<double>(ns) / 1e6 / (second - last));
		last  = second;
		scans = found = ns = 0;
	}
}

// Under m_hot_mutex: protects the page again, then looks once more for a write made before that.
void MemoryTracker::RetireHotPage(size_t index, bool check) {
	const auto hot = m_hot_pages[index];
	{
		std::scoped_lock lock(hot.manager->lock);
		hot.manager->ClearHot(hot.page);
	}
	if (check && HotPageChanged(index, false)) {
		std::scoped_lock lock(hot.manager->lock);
		if (!hot.manager->IsPageDirty(DirtySource::Gpu, hot.page)) {
			QueueCpuDirty(hot.manager);
			hot.manager->MarkHotWritten(hot.page);
			m_cpu_generation.fetch_add(1, std::memory_order_release);
		}
	}
	const auto last = m_hot_pages.size() - 1;
	if (index != last) {
		m_hot_pages[index] = m_hot_pages[last];
		std::memcpy(m_hot_copies.get() + index * TRACKER_PAGE_SIZE, m_hot_copies.get() + last * TRACKER_PAGE_SIZE,
		            TRACKER_PAGE_SIZE);
	}
	m_hot_pages.pop_back();
}

void MemoryTracker::RetireHotPages(uint64_t vaddr, uint64_t size, bool never, bool check) {
	if (HotPageLimit() == 0) {
		return;
	}
	const auto inside = [&](uint64_t address) {
		return address < vaddr + size && vaddr < address + TRACKER_PAGE_SIZE;
	};
	if (m_hot_wanted_count.load(std::memory_order_acquire) != 0) {
		for (auto& wanted: m_hot_wanted) {
			if (auto address = wanted.load(std::memory_order_acquire); address != 0 && inside(address)) {
				wanted.compare_exchange_strong(address, 0, std::memory_order_acq_rel);
			}
		}
	}
	// Without the mutex: a scan may hold it, and most ranges have no hot page.
	if (!Iterate<false>(vaddr, size, [](RegionManager* manager, uint64_t offset, uint64_t bytes) {
		    return manager->MayHaveHot(offset, bytes);
	    })) {
		return;
	}
	std::scoped_lock hot_lock(m_hot_mutex);
	for (size_t i = 0; i < m_hot_pages.size();) {
		const auto address = m_hot_pages[i].manager->GetCpuAddr() + m_hot_pages[i].page * TRACKER_PAGE_SIZE;
		if (!inside(address)) {
			i++;
			continue;
		}
		if (never) {
			m_hot_never.push_back(address);
		}
		RetireHotPage(i, check);
	}
}

void MemoryTracker::UntrackMemory(uint64_t vaddr, uint64_t size) {
	CheckNotInUploadCallback();
	RetireHotPages(vaddr, size, false, false);
	std::vector<RegionManager*> managers;
	managers.reserve((vaddr % TRACKER_REGION_SIZE + size + TRACKER_REGION_SIZE - 1) /
	                 TRACKER_REGION_SIZE);
	Iterate<false>(vaddr, size, [&](RegionManager* manager, uint64_t, uint64_t) {
		managers.push_back(manager);
	});

	std::vector<std::unique_lock<TrackingSpinLock>> locks;
	locks.reserve(managers.size());
	for (auto* manager: managers) {
		locks.emplace_back(manager->lock);
	}
	if (Iterate<false>(vaddr, size, [](RegionManager* manager, uint64_t offset, uint64_t bytes) {
		    return manager->IsModified<DirtySource::Gpu>(offset, bytes);
	    })) {
		EXIT("cannot untrack GPU-dirty memory\n");
	}
	Iterate<false>(vaddr, size, [this](RegionManager* manager, uint64_t offset, uint64_t bytes) {
		QueueCpuDirty(manager);
		manager->ChangeState<DirtySource::Cpu, true>(manager->GetCpuAddr() + offset, bytes);
		m_cpu_generation.fetch_add(1, std::memory_order_release);
	});
}

} // namespace Libs::Graphics
