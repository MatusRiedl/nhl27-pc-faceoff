#include "graphics/host_gpu/renderer/depthMerge.h"
#include "common/inlineFunction.h"
#include "common/spscQueue.h"
#include "graphics/host_gpu/renderer/commandRecorder.h"
#include "graphics/host_gpu/renderer/hostCopyQueue.h"
#include "graphics/host_gpu/renderer/pipeline/programStore.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <thread>
#include <vector>

VULKAN_HPP_DEFAULT_DISPATCH_LOADER_DYNAMIC_STORAGE

namespace {

using Libs::Graphics::CommandChunkQueue;
using Libs::Graphics::CommandStream;

void Check(bool value, const char* text) {
	if (!value) {
		std::fprintf(stderr, "GpuPipelineTests: failed: %s\n", text);
		std::abort();
	}
}

std::vector<uint64_t> g_log;

// Busy-waits longer than the spin budget, so the other side falls back to its kernel wait.
void Stall(std::chrono::nanoseconds duration) {
	const auto end = std::chrono::steady_clock::now() + duration;
	while (std::chrono::steady_clock::now() < end) {
		Common::SpinPause();
	}
}

struct SubmitPayload {
	uint64_t tick = 0;
};

vk::CommandBuffer NoCommandBuffer() {
	return nullptr;
}

void TestCommandStreamOrder() {
	CommandStream stream;
	for (uint64_t i = 0; i < 10; i++) {
		stream.Record([i](vk::CommandBuffer) { g_log.push_back(i); });
	}
	stream.RecordSpecial<SubmitPayload>(CommandStream::RecordKind::Submit)->tick = 77;
	stream.Record([](vk::CommandBuffer) { g_log.push_back(100); });
	Check(stream.CommandCount() == 11, "command count");

	auto chunks = stream.TakeChunks();
	Check(chunks.size() == 1, "small stream fits one chunk");

	g_log.clear();
	uint64_t submits = 0;
	for (const auto& chunk: chunks) {
		CommandStream::Replay(*chunk, NoCommandBuffer, [&](const CommandStream::Entry& entry) {
			Check(entry.kind == CommandStream::RecordKind::Submit, "special kind");
			const auto* payload = static_cast<const SubmitPayload*>(entry.Payload());
			Check(payload->tick == 77, "submit payload");
			g_log.push_back(1000 + payload->tick);
			submits++;
		});
	}
	Check(submits == 1, "one submit");
	// The submit was recorded after command 9.
	const std::vector<uint64_t> expected_order {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 1077, 100};
	Check(g_log == expected_order, "replay preserves record order");
}

void TestCommandStreamArraysStayInChunk() {
	CommandStream stream;
	// Fill most of a chunk, then record commands whose arrays would not fit: the stream must
	// move the arrays and the command to a new chunk together.
	std::vector<uint32_t> big(CommandStream::ChunkCapacity / sizeof(uint32_t) / 2 + 100, 7u);
	uint64_t              sum = 0;
	for (int round = 0; round < 8; round++) {
		const auto count = static_cast<uint32_t>(big.size() - round);
		stream.Reserve(CommandStream::RoundUp(sizeof(uint32_t) * count) + 128);
		const auto* copy = stream.Copy(big.data(), count);
		stream.Record([copy, count, &sum](vk::CommandBuffer) {
			for (uint32_t i = 0; i < count; i++) {
				sum += copy[i];
			}
		});
	}
	auto chunks = stream.TakeChunks();
	Check(chunks.size() >= 4, "large arrays roll over to new chunks");
	for (auto& chunk: chunks) {
		CommandStream::Replay(*chunk, NoCommandBuffer, [](const CommandStream::Entry&) {
			Check(false, "no special records");
		});
		stream.Recycle(std::move(chunk));
	}
	uint64_t expected = 0;
	for (int round = 0; round < 8; round++) {
		expected += uint64_t {7} * (big.size() - round);
	}
	Check(sum == expected, "arrays are intact after rollover");

	// Oversized single commands get a chunk of their own.
	std::vector<uint32_t> huge(CommandStream::ChunkCapacity / sizeof(uint32_t) * 2, 3u);
	stream.Reserve(CommandStream::RoundUp(sizeof(uint32_t) * huge.size()) + 128);
	const auto* copy  = stream.Copy(huge.data(), huge.size());
	const auto  count = huge.size();
	uint64_t    total = 0;
	stream.Record([copy, count, &total](vk::CommandBuffer) {
		for (size_t i = 0; i < count; i++) {
			total += copy[i];
		}
	});
	chunks = stream.TakeChunks();
	Check(chunks.size() == 1 && chunks[0]->capacity > CommandStream::ChunkCapacity,
	      "oversized chunk");
	CommandStream::Replay(*chunks[0], NoCommandBuffer, [](const CommandStream::Entry&) {});
	Check(total == uint64_t {3} * huge.size(), "oversized command replays");
}

// A producer records commands with arrays and submits into a queue-backed stream while a
// consumer replays and recycles the chunks, as the Vulkan recording thread does.
void TestCommandChunkQueueThreads() {
	constexpr uint64_t Commands = 200000;
	CommandChunkQueue  queue;
	uint64_t           replayed_sum     = 0;
	uint64_t           replayed_count   = 0;
	std::atomic_uint64_t submits {0};
	uint64_t           last_submit_tick = 0;
	bool               ordered          = true;
	uint64_t           next_expected    = 0;

	std::jthread consumer([&] {
		for (;;) {
			auto chunk = queue.Pop();
			if (chunk == nullptr) {
				return;
			}
			// The callables write through pointers into consumer-owned state.
			CommandStream::Replay(*chunk, NoCommandBuffer, [&](const CommandStream::Entry& entry) {
				const auto* payload = static_cast<const SubmitPayload*>(entry.Payload());
				ordered &= payload->tick == last_submit_tick + 1;
				last_submit_tick = payload->tick;
				submits.fetch_add(1, std::memory_order_release);
			});
			queue.Recycle(std::move(chunk));
		}
	});

	struct Sink {
		uint64_t* sum;
		uint64_t* count;
		uint64_t* next;
		bool*     ordered;
	};
	const Sink sink {&replayed_sum, &replayed_count, &next_expected, &ordered};

	uint64_t expected_sum = 0;
	uint64_t tick         = 0;
	{
		CommandStream stream(&queue);
		for (uint64_t i = 0; i < Commands; i++) {
			const auto words = static_cast<uint32_t>(1 + i % 61);
			uint32_t   data[61];
			for (uint32_t w = 0; w < words; w++) {
				data[w] = static_cast<uint32_t>(i + w);
				expected_sum += data[w];
			}
			stream.Reserve(CommandStream::RoundUp(sizeof(uint32_t) * words) + 128);
			const auto* copy = stream.Copy(data, words);
			stream.Record([sink, copy, words, i](vk::CommandBuffer) {
				*sink.ordered &= *sink.next == i;
				*sink.next = i + 1;
				for (uint32_t w = 0; w < words; w++) {
					*sink.sum += copy[w];
				}
				(*sink.count)++;
			});
			if (i % 997 == 996) {
				stream.RecordSpecial<SubmitPayload>(CommandStream::RecordKind::Submit)->tick =
				    ++tick;
				stream.Publish();
			}
		}
		stream.RecordSpecial<SubmitPayload>(CommandStream::RecordKind::Submit)->tick = ++tick;
		stream.Publish();
	}
	// The last record is a submit: once it is replayed, so is everything before it.
	while (submits.load(std::memory_order_acquire) != tick) {
		Common::SpinPause();
	}
	queue.Stop();
	consumer.join();

	Check(ordered, "the consumer replays commands and submits in record order");
	Check(replayed_count == Commands, "every command is replayed once");
	Check(replayed_sum == expected_sum, "array contents survive the handoff");
	Check(submits == tick && last_submit_tick == tick, "every submit is replayed once");
}

// Move-only elements pass through a small queue in order while both sides sleep and wake.
void TestSpscQueue() {
	constexpr uint64_t              Count = 1000000;
	Common::SpscQueue<std::unique_ptr<uint64_t>> queue(8);
	Check(queue.Capacity() == 8, "capacity is a power of two");
	uint64_t     received = 0;
	bool         ordered  = true;
	std::jthread consumer([&] {
		for (;;) {
			auto value = queue.Pop();
			if (!value) {
				return;
			}
			ordered &= **value == received;
			received++;
			// Let the producer fill the queue now and then.
			if (received % 100000 == 0) {
				Stall(std::chrono::milliseconds(3));
			}
		}
	});
	for (uint64_t i = 0; i < Count; i++) {
		queue.Push(std::make_unique<uint64_t>(i));
		// Let the consumer sleep on an empty queue now and then.
		if (i % 250000 == 0) {
			Stall(std::chrono::milliseconds(3));
		}
	}
	queue.Stop();
	consumer.join();
	Check(ordered && received == Count, "every element arrives once, in order");

	// Elements left in a stopped queue are still popped, then destroyed with the queue.
	Common::SpscQueue<std::unique_ptr<uint64_t>> leftover(4);
	leftover.Push(std::make_unique<uint64_t>(1));
	leftover.Push(std::make_unique<uint64_t>(2));
	leftover.Stop();
	auto first = leftover.Pop();
	Check(first && **first == 1, "a stopped queue drains before it reports the stop");
}

// Threads that raise the idle hook's counter and wake the consumer get an answer while the consumer
// spins, while it sleeps and while it is busy, and no element is lost or late.
void TestSpscQueueIdleHook() {
	struct Hook {
		std::atomic_uint32_t  pending {0};
		std::atomic_uint64_t  served {0};
		uint64_t              runs = 0;
		std::atomic_uint32_t  asked[3] {};
		std::atomic_uint32_t  answered[3] {};
		static void           Run(void* context) {
			auto& hook = *static_cast<Hook*>(context);
			hook.runs++;
			hook.pending.store(0, std::memory_order_seq_cst);
			for (int i = 0; i < 3; i++) {
				const auto want = hook.asked[i].load(std::memory_order_seq_cst);
				if (hook.answered[i].load(std::memory_order_relaxed) != want) {
					hook.answered[i].store(want, std::memory_order_release);
					hook.served.fetch_add(1, std::memory_order_relaxed);
				}
			}
		}
	} hook;
	constexpr uint32_t            Asks     = 20000;
	constexpr uint64_t            Elements = 20000;
	Common::SpscQueue<uint64_t>   queue(8);
	queue.SetIdleHook(&Hook::Run, &hook, &hook.pending);
	uint64_t     received = 0;
	bool         ordered  = true;
	std::jthread consumer([&] {
		for (;;) {
			// As the execution thread: a busy consumer looks between its elements.
			if (hook.pending.load(std::memory_order_seq_cst) != 0) {
				Hook::Run(&hook);
			}
			auto value = queue.Pop();
			if (!value) {
				break;
			}
			ordered &= *value == received;
			received++;
		}
		Hook::Run(&hook);
	});
	std::jthread producer([&] {
		for (uint64_t i = 0; i < Elements; i++) {
			queue.Push(uint64_t {i});
			if (i % 2000 == 0) {
				Stall(std::chrono::milliseconds(3));
			}
		}
	});
	std::atomic_uint32_t late {0};
	const auto           ask = [&](int index) {
		for (uint32_t i = 1; i <= Asks; i++) {
			hook.asked[index].store(i, std::memory_order_seq_cst);
			hook.pending.fetch_add(1, std::memory_order_seq_cst);
			queue.WakeConsumer();
			const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			while (hook.answered[index].load(std::memory_order_acquire) != i) {
				Common::SpinPause();
				if (std::chrono::steady_clock::now() > end) {
					late.fetch_add(1);
					return;
				}
			}
			// The consumer sleeps after 2 ms without an element.
			if (index == 0 && i % 500 == 0) {
				Stall(std::chrono::milliseconds(4));
			}
		}
	};
	{
		std::jthread a([&] { ask(0); });
		std::jthread b([&] { ask(1); });
		std::jthread c([&] { ask(2); });
	}
	producer.join();
	queue.Stop();
	consumer.join();
	Check(late.load() == 0, "every request is answered by an idle or a busy consumer");
	Check(hook.served.load() == uint64_t {3} * Asks, "every request is answered once");
	Check(ordered && received == Elements, "elements stay in order beside the idle hook");
}

// A waiter sees the writes made before the counter reached its target.
void TestProgressCounter() {
	constexpr uint64_t     Rounds = 200000;
	Common::ProgressCounter counter;
	std::vector<uint64_t>  data(Rounds + 1, 0);
	std::jthread           advancer([&] {
		for (uint64_t i = 1; i <= Rounds; i++) {
			data[i] = i * 3;
			counter.Advance(i);
			if (i % 50000 == 0) {
				Stall(std::chrono::milliseconds(3));
			}
		}
	});
	bool visible = true;
	for (uint64_t target = 1; target <= Rounds; target += 7) {
		counter.WaitFor(target);
		visible &= data[target] == target * 3;
	}
	counter.WaitFor(Rounds);
	advancer.join();
	Check(visible, "writes before Advance() are visible after WaitFor()");
	Check(counter.Load() == Rounds, "final value");

	// Published values wake a waiter at the next Notify(), as the execution thread does.
	Common::ProgressCounter lazy;
	std::jthread            publisher([&] {
		for (uint64_t i = 1; i <= Rounds; i++) {
			lazy.Publish(i);
			if (i % 16 == 0) {
				lazy.Notify();
			}
			if (i % 40000 == 0) {
				Stall(std::chrono::milliseconds(3));
			}
		}
		lazy.Notify();
	});
	for (uint64_t target = 1; target <= Rounds; target += 997) {
		lazy.WaitFor(target);
	}
	lazy.WaitFor(Rounds);
	publisher.join();
	Check(lazy.Load() == Rounds, "published final value");
}

// Small callables live in place, large ones on the heap; both move and destroy once.
void TestInlineFunction() {
	static int destroyed = 0;
	struct Probe {
		int* calls;
		Probe(int* c): calls(c) {}
		Probe(Probe&& other) noexcept: calls(other.calls) { other.calls = nullptr; }
		~Probe() {
			if (calls != nullptr) {
				destroyed++;
			}
		}
		void operator()() const { (*calls)++; }
	};
	int calls = 0;
	{
		Common::InlineFunction<32> small(Probe {&calls});
		auto moved = std::move(small);
		Check(!small && moved, "moving empties the source");
		moved();
		std::array<uint64_t, 16> big {};
		big[15] = 7;
		Common::InlineFunction<32> large([big, &calls] { calls += static_cast<int>(big[15]); });
		Common::InlineFunction<32> large_moved;
		large_moved = std::move(large);
		large_moved();
	}
	Check(calls == 8, "calls reach the callables");
	Check(destroyed == 1, "the small callable is destroyed once");
}

// Copies complete in order, in full and partial batches; WaitFor() and Drain() see their bytes,
// also after the copy thread slept on an empty queue, and a waiter on another thread (the
// recording thread) sees the copies counted before its target.
void TestHostCopyQueue() {
	constexpr size_t           Copies = 20000;
	constexpr size_t           Bytes  = 300;
	std::vector<uint8_t>       sources(Copies * Bytes);
	std::vector<uint8_t>       targets(Copies * Bytes, 0);
	for (size_t i = 0; i < sources.size(); i++) {
		sources[i] = static_cast<uint8_t>(i * 7 + i / 251);
	}
	Libs::Graphics::HostCopyQueue queue;
	std::atomic_uint64_t          published {0};
	std::atomic_bool              stop {false};
	bool                          seen = true;
	std::jthread                  waiter([&] {
		// Like the recording thread: waits for the copies counted before a submission.
		while (!stop.load(std::memory_order_acquire)) {
			const auto target = published.load(std::memory_order_acquire);
			queue.WaitFor(target);
			for (uint64_t i = target >= 8 ? target - 8 : 0; i < target; i++) {
				seen &= targets[i * Bytes + Bytes - 1] == sources[i * Bytes + Bytes - 1];
			}
		}
	});
	bool drained = true;
	for (size_t i = 0; i < Copies; i++) {
		queue.Copy(targets.data() + i * Bytes, sources.data() + i * Bytes, Bytes);
		// Flushes every few copies, as the execution thread does after each draw; Copy() hands
		// over full batches itself.
		if (i % 3 == 0) {
			published.store(queue.Flush(), std::memory_order_release);
		}
		if (i % 997 == 0) {
			queue.Drain();
			drained &= std::memcmp(targets.data(), sources.data(), (i + 1) * Bytes) == 0;
		}
		if (i % 5000 == 0) {
			Stall(std::chrono::milliseconds(3));
		}
	}
	queue.Drain();
	stop.store(true, std::memory_order_release);
	waiter.join();
	// Drain() does the copies of a batch that was not handed over itself: they are not counted.
	Check(queue.Flush() <= Copies && queue.Flush() >= Copies - Copies / 100, "the copies handed over are counted");
	Check(drained, "Drain() waits for every queued copy");
	Check(seen, "WaitFor() on another thread sees the copies before its target");
	Check(targets == sources, "every copy lands");
}

// Drain() takes batches from the copy thread: a copy still comes after the calls queued before it, and
// large copies (handed over in pieces) land whole.
void TestHostCopyQueueShared() {
	constexpr size_t Rounds = 3000;
	constexpr size_t Large  = 300 * 1024 + 123;
	struct Cell {
		uint64_t source = 0;
		uint64_t value  = 0;
	};
	std::vector<Cell>    cells(Rounds);
	std::vector<uint64_t> read(Rounds * 20, 0);
	std::vector<uint8_t> from(Large), to(Large, 0);
	for (size_t i = 0; i < from.size(); i++) {
		from[i] = static_cast<uint8_t>(i * 13 + i / 255);
	}
	Libs::Graphics::HostCopyQueue queue;
	bool                          whole = true;
	for (size_t i = 0; i < Rounds; i++) {
		cells[i].value = i + 1;
		// Some copies nobody depends on, then the call, then copies of what it wrote.
		for (size_t j = 0; j < i % 23; j++) {
			queue.Copy(&read[i * 20], &cells[i].source, sizeof(uint64_t));
		}
		queue.Call([](void* cell) { static_cast<Cell*>(cell)->source = static_cast<Cell*>(cell)->value; }, &cells[i]);
		for (size_t j = 0; j < 20; j++) {
			queue.Copy(&read[i * 20 + j], &cells[i].source, sizeof(uint64_t));
		}
		if (i % 3 == 0) {
			queue.Drain();
		}
		if (i % 50 == 0) {
			std::fill(to.begin(), to.end(), uint8_t {0});
			queue.Copy(to.data(), from.data(), to.size());
			queue.Drain();
			whole &= to == from;
		}
	}
	queue.Drain();
	bool ordered = true;
	for (size_t i = 0; i < read.size(); i++) {
		ordered &= read[i] == i / 20 + 1;
	}
	Check(ordered, "a copy sees the calls queued before it");
	Check(whole, "a large copy lands whole");
}

} // namespace


Libs::Graphics::StoredProgram MakeStoredProgram(uint32_t seed) {
	Libs::Graphics::StoredProgram program;
	program.stage           = seed % 2 == 0 ? Libs::Graphics::ShaderType::Pixel
	                                        : Libs::Graphics::ShaderType::Vertex;
	program.hash            = 0x1234567800000000ull + seed;
	program.code            = {seed, seed + 1, seed + 2, 0xbf810000u};
	program.code_size       = static_cast<uint32_t>(program.code.size());
	program.user_data_count = 3;
	program.user_data[1]    = seed * 7;
	program.static_state    = {seed, 42};
	program.input_info.assign(64, static_cast<uint8_t>(seed));
	program.push_data_cursor = seed % 5;
	program.specialization.buffers.resize(2);
	program.specialization.buffers[1].packed_stride = seed;
	program.specialization.images.resize(1);
	program.specialization.images[0].mip_count = seed + 1;
	return program;
}

bool SameStoredProgram(const Libs::Graphics::StoredProgram& a,
                       const Libs::Graphics::StoredProgram& b) {
	return a.stage == b.stage && a.hash == b.hash && a.user_data_count == b.user_data_count &&
	       a.code_size == b.code_size && a.static_state == b.static_state && a.code == b.code &&
	       a.back_code == b.back_code && a.user_data == b.user_data &&
	       a.input_info == b.input_info && a.push_data_cursor == b.push_data_cursor &&
	       a.specialization == b.specialization;
}

void TestProgramStore() {
	const auto dir  = std::filesystem::temp_directory_path() / "kyty_program_store_test";
	const auto path = dir / "test.programs";
	std::error_code error;
	std::filesystem::remove_all(dir, error);
	{
		Libs::Graphics::ProgramStore store;
		Check(store.Open(path).empty(), "a new store is empty");
		store.Append(MakeStoredProgram(1));
		store.Append(MakeStoredProgram(2));
		store.Append(MakeStoredProgram(1));
	}
	const auto valid_size = std::filesystem::file_size(path);
	{
		Libs::Graphics::ProgramStore store;
		const auto programs = store.Open(path);
		Check(programs.size() == 2, "records load once each");
		Check(SameStoredProgram(programs[0], MakeStoredProgram(1)) &&
		          SameStoredProgram(programs[1], MakeStoredProgram(2)),
		      "records round-trip");
	}
	{
		// A record torn by a crash ends the file.
		std::ofstream file(path, std::ios::binary | std::ios::app);
		const char torn[] = {0x40, 0x00, 0x00, 0x00, 0x01, 0x02};
		file.write(torn, sizeof(torn));
	}
	{
		Libs::Graphics::ProgramStore store;
		Check(store.Open(path).size() == 2, "a torn record is ignored");
		store.Append(MakeStoredProgram(3));
	}
	Check(std::filesystem::file_size(path) > valid_size, "appends after dropping a torn record");
	{
		Libs::Graphics::ProgramStore store;
		Check(store.Open(path).size() == 3, "records after a dropped torn record load");
	}
	{
		// Another layout: the store starts over.
		std::ofstream file(path, std::ios::binary | std::ios::trunc);
		file << "KytyPrograms0:1:2:3:4:5" << '\n';
	}
	{
		Libs::Graphics::ProgramStore store;
		Check(store.Open(path).empty(), "a store of another layout is dropped");
		store.Append(MakeStoredProgram(4));
	}
	{
		Libs::Graphics::ProgramStore store;
		const auto programs = store.Open(path);
		Check(programs.size() == 1 && SameStoredProgram(programs[0], MakeStoredProgram(4)),
		      "a restarted store keeps new records");
	}
	std::filesystem::remove_all(dir, error);
}

static void TestDepthMerge() {
	using namespace Libs::Graphics;
	using namespace DepthMerge;
	static_assert(Pair(0x91ccc22f882c4ab5ULL, 0x9eaaf80c6d8ef848ULL));
	static_assert(!Pair(0x91ccc22f882c4ab5ULL, 0x136eed67e0cb25f8ULL));
	Check(Whole(0, 1, 0, 1, 1, 1) && !Whole(1, 1, 0, 1, 2, 1) && !Whole(0, 1, 0, 1, 1, 2),
	      "whole depth range");
	RenderState s {};
	s.width = 2560;
	s.height = 1440;
	s.num_color_attachments = 1;
	auto &c = s.color_attachments[0];
	c.image_view = (VkImageView)(uintptr_t)1;
	c.image_layout = vk::ImageLayout::eColorAttachmentOptimal;
	auto &d = s.depth_stencil_attachment;
	d.image_view = (VkImageView)(uintptr_t)2;
	d.image_layout = readOnly;
	d.has_stencil = d.has_depth = true;
	Check(Shape(s), "read-only candidate");
	const auto ordinary = d;
	Check(StoreOp(d) == vk::AttachmentStoreOp::eStore, "default store");
	d.no_depth_stencil_store = true;
	Check(d != ordinary && StoreOp(d) == vk::AttachmentStoreOp::eNone, "distinct no-store pass");
	d.depth_clear = true;
	Check(StoreOp(d) == vk::AttachmentStoreOp::eStore, "keep depth clear");
	d.depth_clear = false;
	d.stencil_clear = true;
	Check(StoreOp(d) == vk::AttachmentStoreOp::eStore, "keep stencil clear");
	d.stencil_clear = false;
	d.image_layout = vk::ImageLayout::eDepthStencilAttachmentOptimal;
	Check(StoreOp(d) == vk::AttachmentStoreOp::eStore, "keep writable attachment");
	d = ordinary;
	static_assert(!SupportedExtent(2560,1080) && !SupportedExtent(1920,1440));
	static_assert(!SupportedExtent(3840,2160) && !SupportedExtent(1280,720));
	static_assert(!SupportedExtent(1920,1088) && !SupportedExtent(1919,1080));
	s.width=1920; s.height=1080;
	Check(Shape(s), "1080p");
	const auto color_view = c.image_view;
	c.image_view = d.image_view;
	Check(!Shape(s), "attachment view alias");
	c.image_view = nullptr;
	Check(!Shape(s), "missing color view");
	c.image_view = color_view;
	Check(!Whole(0, 1, 0, 2, 1, 1), "layer count mismatch");
	s.num_layers=2;
	Check(!Shape(s), "array target");
	s.num_layers=1; s.num_color_attachments=2;
	Check(!Shape(s), "multiple targets");
	s.num_color_attachments=1; d.has_stencil=false;
	Check(!Shape(s), "depth alone");
	d.has_stencil=true; d.has_depth=false;
	Check(!Shape(s), "stencil alone");
	d.has_depth=true; c.image_layout=vk::ImageLayout::eGeneral;
	Check(!Shape(s), "color feedback");
	c.image_layout=vk::ImageLayout::eColorAttachmentOptimal;
	Check(!Whole(0,1,1,1,1,1) && !Whole(0,1,0,1,2,1) && !Whole(0,0,0,0,0,0), "partial ranges");
	const Planes z{{0x10000,4096},{0x20000,512},{0x30000,64}};
	Check(z.Valid() && z.Disjoint({0x11000,16}) && z.Disjoint({}), "adjacent and absent ranges");
	Check(!z.Disjoint({0xffff,2}) && !z.Disjoint({0x201ff,32}) && !z.Disjoint({0x30001,1}),
	      "depth, stencil and HTile aliases");
	Check(!z.Disjoint({UINT64_MAX,2}) && !z.Disjoint({0x20000,0}), "malformed range");
	Check(!z.Separate({{0x40000,16},{0x30000,16},{}}) &&
	      !z.Separate({{0x40000,16},{},{0x10000,8}}), "cross-plane aliases");
	d.stencil_clear = true;
	Check(!Shape(s), "stencil clear");
	d.stencil_clear = false;
	d.depth_clear = true;
	Check(!Shape(s), "depth clear");
	d.depth_clear = false;
	c.is_clear = true;
	Check(!Shape(s), "color clear");
	c.is_clear = false;
	d.image_layout = vk::ImageLayout::eDepthStencilAttachmentOptimal;
	Check(!Shape(s), "writable layout");
	Gate g {};
	Key k {(VkImage)(uintptr_t)3, (VkImage)(uintptr_t)4, 7, 9};
	auto arm = [&] { return g.Arm(k, true, readOnly, combined, stages, false); };
	Check(!arm(), "first draw cannot join");
	g.last=k; g.last.depth=k.color;
	Check(!g.Arm(g.last,true,readOnly,combined,stages,false), "aliased handles");
	g.last=k; g.last.colorGen=0;
	Check(!g.Arm(g.last,true,readOnly,combined,stages,false), "untracked generation");
	g.last = k;
	Check(!g.Arm(k, false, readOnly, combined, stages, false), "closed or changed pass");
	Check(!g.Arm(k, true, readOnly, combined, stages, true), "split mip state");
	Check(!g.Arm(k, true, readOnly, combined, vk::PipelineStageFlagBits2::eTransfer, false),
	      "stage changed");
	Check(!g.Arm(k, true, readOnly, vk::AccessFlagBits2::eShaderRead, stages, false),
	      "mask changed");
	Check(!g.Arm(k, true, vk::ImageLayout::eGeneral, combined, stages, false), "layout changed");
	++g.last.depthGen;
	Check(!arm(), "recycled depth");
	g.last = k;
	++g.last.colorGen;
	Check(!arm(), "recycled color");
	g.last = k;
	g.last.depth = k.color;
	Check(!arm(), "different backing");
	g.last = k;
	for (int i = 0; i < 20; i++) {
		Check(arm() && !arm() && g.Continue() && !g.pending && !g.last, "consume once");
		g.last = k;
	}
	Check(!g.End().image && !arm(), "no extra barrier after successful chain");
	g.last = k;
	Check(arm(), "arm before interruption");
	Check(!g.Arm(k, true, readOnly, combined, stages, false), "cannot replace pending dependency");
	auto b = g.End();
	Check(b.image == k.depth && b.oldLayout == readOnly && b.newLayout == readOnly &&
	          b.srcQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED && b.dstQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED &&
	          !b.subresourceRange.baseMipLevel && !b.subresourceRange.baseArrayLayer &&
	          b.srcAccessMask == combined && b.dstAccessMask == combined &&
	          b.srcStageMask == stages && b.dstStageMask == stages &&
	          b.subresourceRange.aspectMask ==
	              (vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil) &&
	          b.subresourceRange.levelCount == VK_REMAINING_MIP_LEVELS &&
	          b.subresourceRange.layerCount == VK_REMAINING_ARRAY_LAYERS,
	      "restore dependency on interrupted preparation");
	Check(!g.End().image && !g.Continue() && !arm(), "no duplicate dependency or stale token");
}

int main() {
	TestDepthMerge();
	TestProgramStore();
	TestCommandStreamOrder();
	TestCommandStreamArraysStayInChunk();
	TestCommandChunkQueueThreads();
	TestSpscQueue();
	TestSpscQueueIdleHook();
	TestProgressCounter();
	TestInlineFunction();
	TestHostCopyQueue();
	TestHostCopyQueueShared();
	std::printf("GpuPipelineTests: all tests passed\n");
	return 0;
}
