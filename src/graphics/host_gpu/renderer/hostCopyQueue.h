#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_HOSTCOPYQUEUE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_HOSTCOPYQUEUE_H_

#include "common/common.h"
#include "common/spscQueue.h"
#include "graphics/host_gpu/renderer/cache/pageHeat.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <thread>
#include <utility>

namespace Libs::Graphics {

// Host memory copies the execution thread of the GPU hands to a thread of their own: the guest
// data that draws stream into the stream buffer. One producer thread queues copies; the copy
// thread takes the batches in order. The producer gathers copies into batches and hands over a batch
// when it is full or on Flush(), so the handoff fence is paid once per batch. Completion is a
// counter of finished copies: waiting for it acquires the copied bytes (the copy thread publishes
// the count with a release store after the copies, ProgressCounter::WaitFor() acquires it).
//
// The producer must wait for its copies before anything may read their destinations (a queue
// submission, through Flush() and WaitFor() on the submitting thread) and before the guest may
// legally overwrite their sources (any guest-visible effect, through Drain()).
//
// With KYTY_COPY_HELP=1 (default off: no gain in 92,000 frames compared inside five games) a
// producer in Drain() does not only wait: it takes batches the copy thread has not started. Copies are independent of each other, but a copy must come
// after the calls queued before it (page protections), so the producer takes none while a call is
// still to run. Batches then finish out of order: the counters follow the finished prefix.
// Waiting in Drain() was 16 % of the execution thread in slow frames and 4.5 % in play (v0.72).
class HostCopyQueue {
public:
	static constexpr size_t BatchSize = 8;
	static constexpr size_t Batches   = 2048;

	// configure_thread runs first on the copy thread (pinning, priority).
	explicit HostCopyQueue(std::function<void()> configure_thread = {})
	    : m_batches(Batches), m_thread([this, configure = std::move(configure_thread)] {
		      if (configure) {
			      configure();
		      }
		      Run();
	      }) {}
	~HostCopyQueue() {
		(void)Flush();
		m_batches.Stop();
		if (m_thread.joinable()) {
			m_thread.join();
		}
	}
	KYTY_CLASS_NO_COPY(HostCopyQueue);

	// Producer: queues a copy of `size` bytes; `source` must stay readable and `destination`
	// writable until the copy completed. learn_vaddr: the guest address of an uploaded range
	// (PageHeat learns whether its pages changed), 0 for other copies.
	void Copy(void* destination, const void* source, size_t size, uint64_t learn_vaddr = 0) {
		// A large copy goes in pieces, so that Drain() can share it. A piece of a learned range
		// ends at a multiple of its size: its pages stay whole.
		while (size > PieceBytes && m_help) {
			const size_t piece = PieceBytes - static_cast<size_t>(learn_vaddr & (PieceBytes - 1));
			Add({destination, source, piece, nullptr, learn_vaddr});
			destination = static_cast<uint8_t*>(destination) + piece;
			source      = static_cast<const uint8_t*>(source) + piece;
			size -= piece;
			learn_vaddr += learn_vaddr != 0 ? piece : 0;
		}
		Add({destination, source, size, nullptr, learn_vaddr});
	}
	// Producer: queues a call of function(argument) on the copy thread, in order with the copies.
	void Call(void (*function)(void*), void* argument) {
		m_pending_call = true;
		Add({argument, nullptr, 0, function});
	}
	// Producer: hands the gathered copies to the copy thread; returns the number of copies
	// queued so far.
	uint64_t Flush() {
		if (m_pending.count != 0) {
			m_queued += m_pending.count;
			if (m_pending_call) {
				m_calls_end    = m_batches.Tail() + 1;
				m_pending_call = false;
			}
			m_batches.Push(m_pending);
			m_pending.count = 0;
		}
		return m_queued;
	}
	// Producer: whether a Drain() now would wait for the copy thread.
	[[nodiscard]] bool Pending() const noexcept {
		return m_completed.Load() != m_queued + m_pending.count;
	}
	// The submitting thread (the producer, or the recording thread when command buffers are recorded on a
	// thread of their own): waits until the first `count` copies completed. It waits on a counter of its
	// own. A ProgressCounter serves ONE waiting thread: its Notify() looks at the last stored target only, so
	// with the producer in Drain() on the same counter, one of the two could clear the other's target and
	// that one would sleep past its wake-up.
	void WaitFor(uint64_t count) noexcept { m_submitted.WaitFor(count); }
	// Producer: waits until every queued copy completed. The copies not handed over yet are done
	// here (the copy thread, mostly idle by then, would have to wake for them), unless they include
	// a call or one is still to run on the copy thread: a page copied before its protection loses a
	// write in between. They are independent of the earlier copies: each writes its own destination.
	void Drain() {
		if (m_pending.count != 0) {
			if (!m_pending_call && m_batches.Finished() >= m_calls_end) {
				for (size_t i = 0; i < m_pending.count; i++) {
					const auto& job = m_pending.jobs[i];
					std::memcpy(job.destination, job.source, job.size);
				}
				m_pending.count = 0;
			}
		}
		const auto queued = Flush();
		if (m_completed.Load() != queued) {
			if (m_help) {
				Help(queued);
			}
			m_completed.WaitFor(queued);
		}
	}

private:
	struct Job {
		void*       destination = nullptr;
		const void* source      = nullptr;
		size_t      size        = 0;
		// A call instead of a copy (destination is its argument).
		void (*function)(void*) = nullptr;
		uint64_t learn_vaddr    = 0;
	};
	static constexpr size_t PieceBytes = 64 * 1024;
	static_assert(PieceBytes % PageHeat::PageBytes == 0);

	void Add(const Job& job) {
		m_pending.jobs[m_pending.count++] = job;
		if (m_pending.count == BatchSize) {
			(void)Flush();
		}
	}

	// Copies a page at a time, so that the hash reads bytes that are still in the first-level cache.
	static void CopyAndLearn(const Job& job) {
		constexpr size_t Step = PageHeat::PageBytes;
		auto*            to   = static_cast<uint8_t*>(job.destination);
		const auto*      from = static_cast<const uint8_t*>(job.source);
		for (size_t done = 0; done < job.size;) {
			const uint64_t at    = job.learn_vaddr + done;
			const size_t   chunk = std::min<size_t>(Step - (at & (Step - 1)), job.size - done);
			std::memcpy(to + done, from + done, chunk);
			if (chunk == Step) {
				PageHeat::Learn(at, from + done, chunk);
			}
			done += chunk;
		}
	}
	struct Batch {
		std::array<Job, BatchSize> jobs {};
		size_t                     count = 0;
	};

	// The batches handed over: one producer adds them, the copy thread and the producer in Drain()
	// claim them in order, and a slot is free again once every batch up to it finished.
	class Ring {
	public:
		explicit Ring(size_t capacity): m_slots(std::make_unique<Slot[]>(capacity)), m_capacity(capacity) {}

		[[nodiscard]] uint64_t Tail() const noexcept { return m_tail.load(std::memory_order_relaxed); }
		// Batches finished without a gap from the first.
		[[nodiscard]] uint64_t Finished() const noexcept { return m_finished.load(std::memory_order_acquire); }

		void Push(const Batch& batch) {
			const auto tail = m_tail.load(std::memory_order_relaxed);
			for (Common::SpinWait spin; tail - m_finished.load(std::memory_order_acquire) >= m_capacity;) {
				if (!spin.Spin()) {
					std::this_thread::yield();
				}
			}
			m_slots[tail % m_capacity].batch = batch;
			m_tail.store(tail + 1, std::memory_order_seq_cst);
			if (m_sleeping.load(std::memory_order_seq_cst)) {
				Wake();
			}
		}
		// The next batch nobody took, or null.
		Batch* Claim(uint64_t& index) noexcept {
			index = m_claimed.load(std::memory_order_relaxed);
			do {
				if (index >= m_tail.load(std::memory_order_acquire)) {
					return nullptr;
				}
			} while (!m_claimed.compare_exchange_weak(index, index + 1, std::memory_order_acq_rel,
			                                          std::memory_order_relaxed));
			return &m_slots[index % m_capacity].batch;
		}
		// After the work of a claimed batch: publish(copies) with the copies of all batches in the prefix.
		void Finish(uint64_t index, const auto& publish) noexcept {
			while (m_advancing.exchange(true, std::memory_order_acquire)) {
				Common::SpinPause();
			}
			m_slots[index % m_capacity].done = true;
			auto finished = m_finished.load(std::memory_order_relaxed);
			for (;; finished++) {
				auto& slot = m_slots[finished % m_capacity];
				if (!slot.done) {
					break;
				}
				slot.done = false;
				m_copies += slot.batch.count;
			}
			publish(m_copies);
			m_finished.store(finished, std::memory_order_release);
			m_advancing.store(false, std::memory_order_release);
		}
		// Copy thread: false once Stop() was called and no batch is left to take.
		bool Wait() {
			const auto empty = [this] {
				return m_claimed.load(std::memory_order_seq_cst) >= m_tail.load(std::memory_order_seq_cst);
			};
			for (Common::SpinWait spin; spin.Spin();) {
				if (!empty()) {
					return true;
				}
			}
			for (;;) {
				const auto signal = m_signal.load(std::memory_order_seq_cst);
				m_sleeping.store(true, std::memory_order_seq_cst);
				if (!empty()) {
					break;
				}
				if (m_stopped.load(std::memory_order_seq_cst)) {
					m_sleeping.store(false, std::memory_order_relaxed);
					return false;
				}
				m_signal.wait(signal, std::memory_order_seq_cst);
			}
			m_sleeping.store(false, std::memory_order_relaxed);
			return true;
		}
		void Stop() {
			m_stopped.store(true, std::memory_order_seq_cst);
			Wake();
		}

	private:
		struct alignas(64) Slot {
			Batch batch;
			bool  done = false; // under m_advancing
		};
		void Wake() {
			m_signal.fetch_add(1, std::memory_order_seq_cst);
			m_signal.notify_all();
		}

		std::unique_ptr<Slot[]>           m_slots;
		size_t                            m_capacity;
		uint64_t                          m_copies = 0; // under m_advancing
		alignas(64) std::atomic<uint64_t> m_tail {0};
		alignas(64) std::atomic<uint64_t> m_claimed {0};
		alignas(64) std::atomic<uint64_t> m_finished {0};
		std::atomic<bool>                 m_advancing {false};
		alignas(64) std::atomic<bool>     m_sleeping {false};
		std::atomic<bool>                 m_stopped {false};
		std::atomic<uint32_t>             m_signal {0};
	};

	static void Work(const Batch& batch) {
		for (size_t i = 0; i < batch.count; i++) {
			const auto& job = batch.jobs[i];
			if (job.function != nullptr) {
				job.function(job.destination);
			} else if (job.learn_vaddr != 0) {
				CopyAndLearn(job);
			} else {
				std::memcpy(job.destination, job.source, job.size);
			}
		}
	}
	bool WorkNext() {
		uint64_t   index = 0;
		const auto batch = m_batches.Claim(index);
		if (batch == nullptr) {
			return false;
		}
		Work(*batch);
		m_batches.Finish(index, [this](uint64_t copies) {
			m_completed.Publish(copies);
			m_submitted.Publish(copies);
		});
		return true;
	}
	// Producer in Drain(): takes batches until none is left. A claimed batch is never before the
	// finished prefix, so once that passed the last call, no call is among them or still running.
	[[gnu::noinline]] void Help(uint64_t queued) {
		for (Common::SpinWait spin; m_batches.Finished() < m_calls_end;) {
			if (m_completed.Load() == queued || !spin.Spin()) {
				return;
			}
		}
		bool worked = false;
		while (WorkNext()) {
			worked = true;
		}
		if (worked) {
			// The submitting thread may sleep on a copy finished here.
			m_submitted.Notify();
		}
	}

	void Run() {
		do {
			while (WorkNext()) {
			}
			// Every queued copy is done or in the producer's hands: wake a waiter that may have gone to sleep.
			m_completed.Notify();
			m_submitted.Notify();
		} while (m_batches.Wait());
		m_completed.Notify();
		m_submitted.Notify();
	}

	Ring                     m_batches;
	// Finished copies, for the producer (Pending(), Drain()).
	Common::ProgressCounter  m_completed;
	// The same count, for the submitting thread (WaitFor()).
	Common::ProgressCounter  m_submitted;
	// Producer side.
	alignas(64) Batch m_pending;
	bool        m_pending_call = false; // m_pending holds a call
	uint64_t    m_calls_end    = 0;     // the batch after the last one with a call
	uint64_t    m_queued       = 0;
	const bool  m_help         = [] {
		const char* value = std::getenv("KYTY_COPY_HELP");
		return value != nullptr && value[0] == '1';
	}();
	std::thread m_thread;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_HOSTCOPYQUEUE_H_
