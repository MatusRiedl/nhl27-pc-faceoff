#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_AHEADBUILDS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_AHEADBUILDS_H_

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace Libs::Graphics {

// Pipelines built ahead of the draw that needs them (KYTY_PIPELINE_AHEAD=2), without any GPU type so
// it is tested on its own (tests/AheadBuildsTests.cpp).
//
// The resolve threads Offer the key of every draw they prepare. A key nobody knows is queued, and a
// builder thread makes its output. The execution thread Takes a key when a draw needs it:
//   queued    the draw makes it itself, at once (the builders leave it alone);
//   building  the draw waits for that one builder, which is ahead of it;
//   done      the draw gets the output.
// So nothing is built twice, and no draw is ever left out.
template <class Key, class Hash, class Input, class Output>
class AheadBuilds {
public:
	struct Job {
		std::unique_ptr<Input>  input;
		std::unique_ptr<Output> output;

	private:
		friend class AheadBuilds;
		enum class State : uint8_t { Known, Queued, Building, Done };
		State state = State::Known;
	};
	struct Work {
		const Key* key = nullptr; // null: stopped
		Job*       job = nullptr;
	};
	struct Stats {
		uint64_t queued = 0, built = 0, failed = 0;             // builders
		uint64_t taken_done = 0, taken_waited = 0, inline_queued = 0, inline_unknown = 0; // draws
		size_t   waiting = 0;                                   // queued now
	};

	// The key has a pipeline, or a draw is making it: never queued.
	void Know(const Key& key) {
		const std::lock_guard lock(m_mutex);
		m_jobs.try_emplace(key);
	}

	// Queues the key when it is new. make_input runs only then.
	template <class MakeInput>
	bool Offer(const Key& key, MakeInput&& make_input) {
		{
			const std::lock_guard lock(m_mutex);
			if (m_stopped) {
				return false;
			}
			const auto [found, inserted] = m_jobs.try_emplace(key);
			if (!inserted) {
				return false;
			}
			found->second.input = make_input();
			if (found->second.input == nullptr) {
				return false; // stays known: its draw makes it
			}
			found->second.state = Job::State::Queued;
			m_queue.push_back(&*found);
			m_stats.queued++;
		}
		m_work.notify_one();
		return true;
	}

	// Builder thread: the oldest queued key, or {} once stopped.
	Work Next() {
		std::unique_lock lock(m_mutex);
		for (;;) {
			m_work.wait(lock, [this] { return m_stopped || !m_queue.empty(); });
			if (m_stopped) {
				return {};
			}
			auto* entry = m_queue.front();
			m_queue.pop_front();
			if (entry->second.state == Job::State::Queued) {
				entry->second.state = Job::State::Building;
				return {&entry->first, &entry->second};
			}
		}
	}

	// Builder thread: the job's output, or null when it could not be built (its draw makes it).
	void Finish(const Work& work, std::unique_ptr<Output> output) {
		{
			const std::lock_guard lock(m_mutex);
			(output != nullptr ? m_stats.built : m_stats.failed)++;
			work.job->input.reset();
			work.job->output = std::move(output);
			work.job->state  = work.job->output != nullptr ? Job::State::Done : Job::State::Known;
		}
		m_done.notify_all();
	}

	// Execution thread: the output built for the key, or null when the draw has to make it. From here
	// on the key is known.
	std::unique_ptr<Output> Take(const Key& key) {
		std::unique_lock lock(m_mutex);
		const auto [found, inserted] = m_jobs.try_emplace(key);
		auto& job = found->second; // elements of an unordered_map stay where they are
		if (job.state == Job::State::Building) {
			m_done.wait(lock, [&job] { return job.state != Job::State::Building; });
			m_stats.taken_waited += job.state == Job::State::Done ? 1 : 0;
		} else if (job.state == Job::State::Done) {
			m_stats.taken_done++;
		} else if (job.state == Job::State::Queued) {
			m_stats.inline_queued++;
			job.input.reset();
		} else {
			m_stats.inline_unknown++;
		}
		job.state = Job::State::Known;
		return std::move(job.output);
	}

	// No more work: builders end after the job they have.
	void Stop() {
		{
			const std::lock_guard lock(m_mutex);
			m_stopped = true;
		}
		m_work.notify_all();
	}

	// After the builders ended: what no draw asked for.
	template <class Use>
	void Drain(Use&& use) {
		const std::lock_guard lock(m_mutex);
		m_queue.clear();
		for (auto& [key, job]: m_jobs) {
			if (job.output != nullptr) {
				use(*job.output);
				job.output.reset();
			}
		}
	}

	[[nodiscard]] Stats Get() {
		const std::lock_guard lock(m_mutex);
		auto stats = m_stats;
		for (const auto* entry: m_queue) {
			stats.waiting += entry->second.state == Job::State::Queued ? 1 : 0;
		}
		return stats;
	}

private:
	using Map = std::unordered_map<Key, Job, Hash>;
	std::mutex                            m_mutex;
	std::condition_variable               m_work;
	std::condition_variable               m_done;
	Map                                   m_jobs;
	std::deque<typename Map::value_type*> m_queue;
	Stats                                 m_stats;
	bool                                  m_stopped = false;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_AHEADBUILDS_H_
