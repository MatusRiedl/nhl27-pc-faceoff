#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_HOSTCOPYQUEUE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_HOSTCOPYQUEUE_H_

#include "common/common.h"
#include "common/spscQueue.h"
#include "graphics/host_gpu/renderer/cache/pageHeat.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <thread>
#include <utility>

namespace Libs::Graphics {

// Host memory copies the execution thread of the GPU hands to a thread of their own: the guest
// data that draws stream into the stream buffer. One producer thread queues copies; the copy
// thread performs them in order. The producer gathers copies into batches and hands over a batch
// when it is full or on Flush(), so the handoff fence is paid once per batch. Completion is a
// counter of finished copies: waiting for it acquires the copied bytes (the copy thread publishes
// the count with a release store after the copies, ProgressCounter::WaitFor() acquires it).
//
// The producer must wait for its copies before anything may read their destinations (a queue
// submission, through Flush() and WaitFor() on the submitting thread) and before the guest may
// legally overwrite their sources (any guest-visible effect, through Drain()).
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
		m_pending.jobs[m_pending.count++] = {destination, source, size, nullptr, learn_vaddr};
		if (m_pending.count == BatchSize) {
			(void)Flush();
		}
	}
	// Producer: queues a call of function(argument) on the copy thread, in order with the copies.
	void Call(void (*function)(void*), void* argument) {
		m_pending.jobs[m_pending.count++] = {argument, nullptr, 0, function};
		m_calls_end                       = m_queued + m_pending.count;
		if (m_pending.count == BatchSize) {
			(void)Flush();
		}
	}
	// Producer: hands the gathered copies to the copy thread; returns the number of copies
	// queued so far.
	uint64_t Flush() {
		if (m_pending.count != 0) {
			m_queued += m_pending.count;
			m_batches.Push(std::move(m_pending));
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
	// a call or one is still to run on the copy thread: the calls protect pages, and a page copied before
	// its protection loses a write in between. They are independent of the earlier copies: each writes
	// its own destination. (The loop finds nothing new; without it the hot callers lose their PGO profile.)
	void Drain() {
		if (m_pending.count != 0) {
			bool calls = m_completed.Load() < m_calls_end;
			for (size_t i = 0; i < m_pending.count; i++) {
				calls = calls || m_pending.jobs[i].function != nullptr;
			}
			if (!calls) {
				for (size_t i = 0; i < m_pending.count; i++) {
					const auto& job = m_pending.jobs[i];
					std::memcpy(job.destination, job.source, job.size);
				}
				m_pending.count = 0;
			}
		}
		const auto queued = Flush();
		if (m_completed.Load() != queued) {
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

	void Run() {
		uint64_t done = 0;
		for (;;) {
			auto batch = m_batches.TryPop();
			if (!batch) {
				// Every queued copy completed: wake a waiter that may have gone to sleep.
				m_completed.Notify();
				m_submitted.Notify();
				batch = m_batches.Pop();
				if (!batch) {
					break;
				}
			}
			for (size_t i = 0; i < batch->count; i++) {
				const auto& job = batch->jobs[i];
				if (job.function != nullptr) {
					job.function(job.destination);
				} else if (job.learn_vaddr != 0) {
					CopyAndLearn(job);
				} else {
					std::memcpy(job.destination, job.source, job.size);
				}
			}
			done += batch->count;
			m_completed.Publish(done);
			m_submitted.Publish(done);
		}
		m_completed.Notify();
		m_submitted.Notify();
	}

	Common::SpscQueue<Batch> m_batches;
	// Finished copies, for the producer (Pending(), Drain()).
	Common::ProgressCounter  m_completed;
	// The same count, for the submitting thread (WaitFor()).
	Common::ProgressCounter  m_submitted;
	// Producer side.
	alignas(64) Batch m_pending;
	uint64_t    m_queued = 0;
	uint64_t    m_calls_end = 0; // the number of queued jobs up to the last call
	std::thread m_thread;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_HOSTCOPYQUEUE_H_
