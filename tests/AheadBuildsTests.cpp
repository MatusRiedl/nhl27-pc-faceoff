// AheadBuilds (KYTY_PIPELINE_AHEAD=2): each key is built once, and a draw always gets its pipeline.
#include "graphics/host_gpu/renderer/pipeline/aheadBuilds.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <thread>
#include <vector>

using namespace Libs::Graphics;
using namespace std::chrono_literals;
using Builds = AheadBuilds<int, std::hash<int>, int, int>;

#define CHECK(x) do { if (!(x)) { std::printf("FAILED line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

static auto Input(int value) { return [value] { return std::make_unique<int>(value); }; }

static void States() {
	Builds b;
	b.Know(1);
	CHECK(!b.Offer(1, Input(1)));                       // has a pipeline
	CHECK(b.Offer(2, Input(20)) && !b.Offer(2, Input(20))); // queued once
	CHECK(b.Offer(3, Input(30)) && b.Offer(4, Input(40)));
	CHECK(b.Take(2) == nullptr);                        // queued: the draw makes it
	CHECK(!b.Offer(2, Input(20)));                      // and nobody else does
	const auto three = b.Next();                        // 2 is skipped
	CHECK(*three.key == 3 && *three.job->input == 30);
	b.Finish(three, std::make_unique<int>(300));
	CHECK(three.job->input == nullptr);
	auto done = b.Take(3);
	CHECK(done != nullptr && *done == 300);
	CHECK(b.Take(3) == nullptr);                        // once
	const auto four = b.Next();
	b.Finish(four, nullptr);                            // failed: the draw makes it
	CHECK(b.Take(4) == nullptr && !b.Offer(4, Input(40)));
	CHECK(b.Take(9) == nullptr && !b.Offer(9, Input(90))); // never seen before its draw
	CHECK(b.Offer(5, Input(50)) && b.Offer(6, Input(60)));
	const auto five = b.Next();
	b.Finish(five, std::make_unique<int>(500));
	const auto stats = b.Get();
	CHECK(stats.queued == 5 && stats.built == 2 && stats.failed == 1 && stats.taken_done == 1 && stats.waiting == 1);
	b.Stop();
	CHECK(b.Next().key == nullptr && !b.Offer(7, Input(70)));
	int left = 0;
	b.Drain([&](int& value) { left += value; });
	CHECK(left == 500);
}

static void Waits() {
	Builds b;
	b.Offer(1, Input(1));
	const auto work = b.Next();
	std::thread builder([&] { std::this_thread::sleep_for(50ms); b.Finish(work, std::make_unique<int>(11)); });
	const auto begin = std::chrono::steady_clock::now();
	auto       got   = b.Take(1);
	CHECK(got != nullptr && *got == 11 && std::chrono::steady_clock::now() - begin > 20ms);
	builder.join();
	CHECK(b.Get().taken_waited == 1);
	b.Offer(2, Input(2));
	const auto bad = b.Next();
	std::thread failing([&] { std::this_thread::sleep_for(20ms); b.Finish(bad, nullptr); });
	CHECK(b.Take(2) == nullptr); // a failed build ends the wait too
	failing.join();
}

// Two resolve threads, four builders and a draw thread: every key is made exactly once.
static void Threads() {
	constexpr int Keys = 4000;
	Builds                        b;
	std::vector<std::atomic<int>> made(Keys);
	std::vector<std::thread>      builders, resolvers;
	std::atomic<int>              resolved {0};
	for (int i = 0; i < 4; i++) {
		builders.emplace_back([&] {
			for (auto work = b.Next(); work.key != nullptr; work = b.Next()) {
				const int key = *work.key;
				CHECK(*work.job->input == key * 2);
				made[key]++;
				if (key % 64 == 0) std::this_thread::sleep_for(1ms);
				b.Finish(work, key % 97 == 0 ? nullptr : std::make_unique<int>(key * 3));
				if (key % 97 == 0) made[key]--;
			}
		});
	}
	for (int i = 0; i < 2; i++) {
		resolvers.emplace_back([&] {
			for (int key = 0; key < Keys; key++) {
				b.Offer(key, Input(key * 2));
				resolved = std::max(resolved.load(), key);
			}
		});
	}
	for (int key = 0; key < Keys; key++) {
		if (auto got = b.Take(key); got != nullptr) CHECK(*got == key * 3);
		else made[key]++;
	}
	for (auto& t: resolvers) t.join();
	b.Stop();
	for (auto& t: builders) t.join();
	for (int key = 0; key < Keys; key++) CHECK(made[key] == 1);
	int left = 0;
	b.Drain([&](int&) { left++; });
	CHECK(left == 0);
}

int main() {
	States();
	Waits();
	for (int i = 0; i < 20; i++) Threads();
	std::printf("AheadBuilds: all passed\n");
}
