#ifndef EMULATOR_SRC_COMMON_SLOTVECTOR_H_
#define EMULATOR_SRC_COMMON_SLOTVECTOR_H_

#include "common/assert.h"
#include "common/abi.h"

#include <array>
#include <atomic>
#include <compare>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <limits>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace Common {

struct SlotId {
	static constexpr uint32_t INVALID_INDEX = std::numeric_limits<uint32_t>::max();

	constexpr SlotId() noexcept = default;
	constexpr SlotId(uint32_t value) noexcept: index(value), generation(1) {}
	constexpr SlotId(uint32_t value, uint32_t slot_generation) noexcept
	    : index(value), generation(slot_generation) {}

	[[nodiscard]] constexpr explicit operator bool() const noexcept { return index != INVALID_INDEX; }
	constexpr auto operator<=>(const SlotId&) const noexcept = default;

	uint32_t index = INVALID_INDEX;
	uint32_t generation = 0;
};

// Stable-address slot storage for cache resources that are intentionally non-movable.
//
// Thread-safe bookkeeping. Image and buffer frees are deferred with
// CommandScheduler::DeferHostOperation and run on whichever thread pops the pending operations,
// without the cache lock, while the execution thread inserts and other threads look slots up.
// The old storage (std::deque values + std::vector generations + std::vector free list) could
// reallocate under a reader (is_allocated then read freed memory) and a concurrent erase/insert
// could corrupt the free list; both end in "condition (!is_allocated(id)) is true" from
// operator[] (crashes after 20-35 min of franchise menus). Now:
//   - slots live in fixed chunks reached through a fixed table of chunk pointers: nothing moves;
//   - the per-slot live generation is atomic, so lookups stay lock-free;
//   - insert/erase bookkeeping (free list, generations, construction) is serialised by a small
//     internal lock that never calls out, so it cannot take part in a lock-order deadlock.
// The stale-id EXIT in operator[] is kept: a real use-after-free still stops (with a host stack).
template <typename T>
class SlotVector {
	static constexpr uint32_t ChunkShift = 8;
	static constexpr uint32_t ChunkSize  = 1u << ChunkShift;
	static constexpr uint32_t ChunkMask  = ChunkSize - 1;
	static constexpr uint32_t MaxChunks  = 1u << 14; // 4 M slots

public:
	SlotVector() = default;
	KYTY_CLASS_NO_COPY(SlotVector);

	~SlotVector() {
		for (auto& chunk: m_chunks) {
			delete chunk.load(std::memory_order_relaxed);
		}
	}

	[[nodiscard]] T& operator[](SlotId id) noexcept {
		EXIT_IF(!is_allocated(id));
		return *SlotAt(id.index).value;
	}

	[[nodiscard]] const T& operator[](SlotId id) const noexcept {
		EXIT_IF(!is_allocated(id));
		return *SlotAt(id.index).value;
	}

	[[nodiscard]] T* try_get(SlotId id) noexcept {
		return is_allocated(id) ? &*SlotAt(id.index).value : nullptr;
	}

	[[nodiscard]] const T* try_get(SlotId id) const noexcept {
		return is_allocated(id) ? &*SlotAt(id.index).value : nullptr;
	}

	[[nodiscard]] bool is_allocated(SlotId id) const noexcept {
		if (id.generation == 0 || id.index >= m_count.load(std::memory_order_acquire)) {
			return false;
		}
		const Chunk* chunk = m_chunks[id.index >> ChunkShift].load(std::memory_order_acquire);
		return chunk != nullptr &&
		       chunk->live[id.index & ChunkMask].load(std::memory_order_acquire) == id.generation;
	}

	template <typename... Args>
	[[nodiscard]] SlotId insert(Args&&... args) {
		// Reserve the index under the writer lock, construct outside it: a constructor (Vulkan
		// allocation) may evict and erase other slots of this vector.
		uint32_t index = 0;
		{
			WriterGuard guard {*this};
			if (m_free_list.empty()) {
				index = m_next.load(std::memory_order_relaxed);
				EXIT_IF(index >= MaxChunks * ChunkSize);
				auto& chunk_ptr = m_chunks[index >> ChunkShift];
				if (chunk_ptr.load(std::memory_order_relaxed) == nullptr) {
					chunk_ptr.store(new Chunk(), std::memory_order_release);
				}
				m_next.store(index + 1, std::memory_order_relaxed);
			} else {
				index = m_free_list.back();
				m_free_list.pop_back();
			}
		}
		// The reserved index is neither live nor on the free list: only this thread touches it.
		auto& slot = SlotAt(index);
		EXIT_IF(slot.value.has_value());
		slot.value.emplace(std::forward<Args>(args)...);
		const uint32_t generation = slot.generation;
		m_size.fetch_add(1, std::memory_order_relaxed);
		LiveAt(index).store(generation, std::memory_order_release);
		uint32_t count = m_count.load(std::memory_order_relaxed);
		while (count <= index &&
		       !m_count.compare_exchange_weak(count, index + 1, std::memory_order_release,
		                                      std::memory_order_relaxed)) {
		}
		return SlotId {index, generation};
	}

	void erase(SlotId id) noexcept {
		// Retire the slot (not live, new generation) under the lock, destroy outside it, then
		// publish the index for reuse.
		{
			WriterGuard guard {*this};
			EXIT_IF(!is_allocated(id));
			auto& slot = SlotAt(id.index);
			LiveAt(id.index).store(0, std::memory_order_release);
			if (++slot.generation == 0) {
				slot.generation = 1;
			}
		}
		SlotAt(id.index).value.reset();
		m_size.fetch_sub(1, std::memory_order_relaxed);
		WriterGuard guard {*this};
		m_free_list.push_back(id.index);
	}

	[[nodiscard]] size_t size() const noexcept { return m_size.load(std::memory_order_relaxed); }
	[[nodiscard]] size_t capacity() const noexcept { return m_count.load(std::memory_order_acquire); }

	template <typename F>
	void ForEach(F&& fn) {
		const uint32_t count = m_count.load(std::memory_order_acquire);
		for (uint32_t index = 0; index < count; ++index) {
			Chunk* chunk = m_chunks[index >> ChunkShift].load(std::memory_order_acquire);
			if (chunk == nullptr) {
				index |= ChunkMask;
				continue;
			}
			auto& slot = chunk->slots[index & ChunkMask];
			if (slot.value) {
				fn(SlotId {index, slot.generation}, *slot.value);
			}
		}
	}

	template <typename F>
	void ForEach(F&& fn) const {
		const uint32_t count = m_count.load(std::memory_order_acquire);
		for (uint32_t index = 0; index < count; ++index) {
			const Chunk* chunk = m_chunks[index >> ChunkShift].load(std::memory_order_acquire);
			if (chunk == nullptr) {
				index |= ChunkMask;
				continue;
			}
			const auto& slot = chunk->slots[index & ChunkMask];
			if (slot.value) {
				fn(SlotId {index, slot.generation}, *slot.value);
			}
		}
	}

private:
	struct Slot {
		std::optional<T> value;
		uint32_t         generation = 1;
	};
	struct Chunk {
		std::array<Slot, ChunkSize>                  slots {};
		// Generation of each allocated slot, 0 for a free one (generations start at 1, skip 0).
		std::array<std::atomic<uint32_t>, ChunkSize> live {};
	};

	// Writers spin briefly; they only touch the free list and one slot. The first writer thread
	// is remembered and a write from another thread is reported once (diagnostic: which caches
	// really see cross-thread erases).
	struct WriterGuard {
		explicit WriterGuard(SlotVector& v) noexcept: owner(v) {
			while (owner.m_write.test_and_set(std::memory_order_acquire)) {
#if defined(__x86_64__) || defined(_M_X64)
				__builtin_ia32_pause();
#endif
			}
			NoteWriterThread(owner);
		}
		~WriterGuard() { owner.m_write.clear(std::memory_order_release); }
		SlotVector& owner;
	};

	static void NoteWriterThread(SlotVector& v) noexcept {
		static thread_local const uint64_t tid =
		    static_cast<uint64_t>(std::hash<std::thread::id> {}(std::this_thread::get_id()));
		if (v.m_writer == 0) {
			v.m_writer = tid;
		} else if (v.m_writer != tid && !v.m_reported_cross_thread) {
			v.m_reported_cross_thread = true;
			std::printf("NHL27SLOT: %s written from a second thread (%llx, first %llx)\n",
			            __PRETTY_FUNCTION__, static_cast<unsigned long long>(tid),
			            static_cast<unsigned long long>(v.m_writer));
			std::fflush(stdout);
		}
	}

	[[nodiscard]] Slot& SlotAt(uint32_t index) const noexcept {
		return m_chunks[index >> ChunkShift].load(std::memory_order_acquire)->slots[index & ChunkMask];
	}
	[[nodiscard]] std::atomic<uint32_t>& LiveAt(uint32_t index) const noexcept {
		return m_chunks[index >> ChunkShift].load(std::memory_order_acquire)->live[index & ChunkMask];
	}

	std::array<std::atomic<Chunk*>, MaxChunks> m_chunks {};
	std::atomic<uint32_t>                      m_count {0}; // slots ever published (ForEach bound)
	std::atomic<uint32_t>                      m_next {0};  // next never-used index (writer lock)
	std::vector<uint32_t>                      m_free_list;
	std::atomic<size_t>                        m_size {0};
	std::atomic_flag                           m_write = ATOMIC_FLAG_INIT;
	uint64_t                                   m_writer = 0;
	bool                                       m_reported_cross_thread = false;
};

} // namespace Common

template <>
struct std::hash<Common::SlotId> {
	[[nodiscard]] size_t operator()(Common::SlotId id) const noexcept {
		return std::hash<uint64_t> {}((static_cast<uint64_t>(id.generation) << 32u) | id.index);
	}
};

#endif // EMULATOR_SRC_COMMON_SLOTVECTOR_H_
