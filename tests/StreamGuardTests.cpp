// The guard for a render handle that a job releases while the game has no open frame (loader/nhlStreamGuard.h).
// Part 1: the decision and the wait, against made-up memory.
// Part 2 (Windows): the installed handler against a small function at the game's addresses.
// Part 3 (Windows, only with an argument): the same against the game's own function. The argument is a local file with
// the 4096 bytes at guest address 0x90b961000; such a file never goes into the repository.

#include "loader/nhlStreamGuard.h"

#include "common/common.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <map>
#include <thread>
#include <vector>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#include <windows.h> // IWYU pragma: keep
#endif

namespace {

using namespace Loader::NhlStreamGuard;

int g_failed = 0;

void Check(bool ok, const char* what) {
	if (!ok) {
		std::printf("FAILED: %s\n", what);
		g_failed++;
	}
}

void Sleep_ms(int ms) {
	std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

std::map<uint64_t, std::vector<uint8_t>> g_code;
std::atomic<uint64_t>                    g_frame {0};
std::atomic<bool>                        g_stream_gone {false};
constexpr uint64_t                       STREAM = 0x212eb24510;
constexpr uint64_t                       RBP    = 0x7edf29e60;

bool FakeRead(uint64_t address, void* out, uint64_t size) {
	if (const auto it = g_code.find(address); it != g_code.end() && it->second.size() >= size) {
		std::memcpy(out, it->second.data(), size);
		return true;
	}
	if (address == RBP - 0x40 && size == sizeof(uint64_t)) {
		std::memcpy(out, &STREAM, sizeof(STREAM));
		return true;
	}
	if (address == STREAM + FRAME_AT && size == sizeof(uint64_t) && !g_stream_gone) {
		const uint64_t value = g_frame.load();
		std::memcpy(out, &value, sizeof(value));
		return true;
	}
	return false;
}

void GameCode() {
	g_code[FAULT_PC]  = {0x8b, 0xb8, 0x28, 0x04, 0x00, 0x00};
	g_code[RETRY_PC]  = {0x89, 0xd9, 0x89, 0xda};
	g_code[RETURN_PC] = {0x44, 0x89, 0xf0};
}

void Decision() {
	GameCode();
	Check(CodeMatches(FakeRead), "the game's code is recognized");
	const Fault ours {FAULT_PC, 0x428, true, 0, RBP};
	Check(IsOurs(ours, FakeRead), "the fault of the reports is ours");
	for (int i = 0; i < 4; i++) {
		Fault f = ours;
		f.pc += i == 0 ? 1 : 0;
		f.address -= i == 1 ? 8 : 0;
		f.read = i != 2;
		f.rax  = i == 3 ? 8 : 0;
		Check(!IsOurs(f, FakeRead), "another fault is not ours");
	}
	for (const uint64_t at: {FAULT_PC, RETRY_PC, RETURN_PC}) {
		GameCode();
		g_code[at][1] ^= 1;
		Check(!CodeMatches(FakeRead), "other game code is recognized");
		Check(!IsOurs(ours, FakeRead), "other game code is left alone");
		g_code.erase(at);
		Check(!IsOurs(ours, FakeRead), "code that cannot be read is left alone");
	}
	GameCode();

	double ms = 0;
	g_frame   = 0x1234;
	Check(WaitForFrame(ours, FakeRead, 250, &ms) && ms < 50, "an open frame: no wait");
	g_frame = 0;
	Check(!WaitForFrame(ours, FakeRead, 30, &ms) && ms >= 30 && ms < 1000, "no frame: gives up at the limit");
	std::thread opener([] {
		Sleep_ms(40);
		g_frame = 0x1234;
	});
	Check(WaitForFrame(ours, FakeRead, 5000, &ms) && ms > 20 && ms < 4000, "the frame opens: waits for it");
	opener.join();
	g_frame       = 0;
	g_stream_gone = true;
	Check(!WaitForFrame(ours, FakeRead, 5000, &ms) && ms < 1000, "the stream is gone: gives up at once");
	g_stream_gone  = false;
	Fault no_stack = ours;
	no_stack.rbp   = 0x1000;
	Check(!WaitForFrame(no_stack, FakeRead, 5000, &ms) && ms < 1000, "a stack that cannot be read: gives up at once");
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS

constexpr uint64_t BLOCK = 0x10000;

bool Map(uint64_t address) {
	const uint64_t at = address & ~(BLOCK - 1);
	auto* p = VirtualAlloc(reinterpret_cast<void*>(at), BLOCK, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
	return reinterpret_cast<uint64_t>(p) == at;
}

void Put(uint64_t at, std::initializer_list<uint8_t> bytes) {
	std::memcpy(reinterpret_cast<void*>(at), bytes.begin(), bytes.size());
	FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(at), bytes.size());
}

void Live() {
	// rcx = stream. Frame, saved registers, [rbp - 0x40] = rcx, r14d = 0, ebx = 0x286, jump to RETRY_PC.
	const uint64_t entry = 0x90b961200;
	Put(entry, {0x55, 0x48, 0x89, 0xe5, 0x53, 0x57, 0x56, 0x41, 0x56, 0x41, 0x54, 0x48, 0x83, 0xec, 0x60,
	            0x48, 0x89, 0x4d, 0xc0, 0x45, 0x31, 0xf6, 0xbb, 0x86, 0x02, 0x00, 0x00, 0xeb, 0x04});
	// mov ecx, ebx; mov edx, ebx; mov rax, [rbp - 0x40]; mov rax, [rax + 0x400]; jump to FAULT_PC.
	Put(RETRY_PC, {0x89, 0xd9, 0x89, 0xda, 0x48, 0x8b, 0x45, 0xc0, 0x48, 0x8b, 0x80, 0x00, 0x04, 0x00, 0x00, 0xeb, 0x1c});
	// mov edi, [rax + 0x428]; mov eax, edi; jump behind the instruction at RETURN_PC.
	Put(FAULT_PC, {0x8b, 0xb8, 0x28, 0x04, 0x00, 0x00, 0x89, 0xf8, 0xe9, 0x49, 0x01, 0x00, 0x00});
	// mov eax, r14d; lea rsp, [rbp - 0x28]; pops; ret.
	Put(RETURN_PC, {0x44, 0x89, 0xf0, 0x48, 0x8d, 0x65, 0xd8, 0x41, 0x5c, 0x41, 0x5e, 0x5e, 0x5f, 0x5b, 0x5d, 0xc3});
	const auto call = reinterpret_cast<uint32_t (*)(uint8_t*)>(entry);

	std::vector<uint8_t> stream(0x500);
	std::vector<uint8_t> frame(0x500);
	const uint32_t       version = 77;
	std::memcpy(frame.data() + FRAME_FIELD, &version, sizeof(version));
	auto* const    open = reinterpret_cast<std::atomic<uint64_t>*>(stream.data() + FRAME_AT);
	const uint64_t on   = reinterpret_cast<uint64_t>(frame.data());

	open->store(on);
	Check(call(stream.data()) == 77 && Totals().released == 0 && Totals().kept == 0, "an open frame: no exception");

	open->store(0);
	std::thread opener([&] {
		Sleep_ms(30);
		open->store(on);
	});
	Check(call(stream.data()) == 77, "no frame, then one: the code runs again and gets it");
	opener.join();
	Check(Totals().released >= 1 && Totals().kept == 0, "counted as released");

	open->store(0);
	const auto start = std::chrono::steady_clock::now();
	Check(call(stream.data()) == 0, "never a frame: the function returns 0");
	Check(call(stream.data()) == 0, "again");
	const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
	Check(Totals().kept == 2, "counted as kept");
	Check(ms >= WAIT_MS && ms < 2.0 * WAIT_MS, "the second wait is short");

	Sleep_ms(AGAIN_MS + 100);
	std::atomic<bool> stop {false};
	std::atomic<int>  good {0};
	std::thread       game([&] {
        while (!stop) {
            open->store(0);
            Sleep_ms(4);
            open->store(on);
            Sleep_ms(1);
        }
	});
	std::vector<std::thread> jobs;
	for (int j = 0; j < 8; j++) {
		jobs.emplace_back([&] {
			for (int i = 0; i < 100; i++) {
				good += call(stream.data()) == 77 ? 1 : 0;
				Sleep_ms(1);
			}
		});
	}
	for (auto& j: jobs) {
		j.join();
	}
	stop = true;
	game.join();
	std::printf("8 threads x 100 releases: %d good, %llu waited, %llu kept in all\n", good.load(),
	            static_cast<unsigned long long>(Totals().released), static_cast<unsigned long long>(Totals().kept));
	Check(good.load() == 800, "a game that opens and closes its frame: no release is lost");
	Check(Totals().released > 20, "the releases did wait");
}

// What the game's function reads and writes, from its listing.
struct World {
	std::vector<uint8_t> manager = std::vector<uint8_t>(0x800);
	std::vector<uint8_t> block   = std::vector<uint8_t>(0x98 * 0x200);
	std::vector<uint8_t> stream  = std::vector<uint8_t>(0x500);
	std::vector<uint8_t> frame   = std::vector<uint8_t>(0x500);
	std::vector<uint8_t> page    = std::vector<uint8_t>(0x2000);
	std::vector<uint8_t> entry   = std::vector<uint8_t>(0x100);
	std::vector<uint8_t> list    = std::vector<uint8_t>(0x100);

	static constexpr uint32_t HANDLE  = 0x288;
	static constexpr uint32_t ID      = HANDLE - 2;
	static constexpr uint32_t VERSION = 77;
	static constexpr uint64_t ELEMENT = 0x98 * 0x96; // 0x286 + 0x10 = 0x296: block 5, place 0x96

	template <typename T>
	static void Set(std::vector<uint8_t>& v, uint64_t at, T value) {
		std::memcpy(v.data() + at, &value, sizeof(value));
	}
	static void Set(std::vector<uint8_t>& v, uint64_t at, const std::vector<uint8_t>& to) {
		Set(v, at, reinterpret_cast<uint64_t>(to.data()));
	}
	template <typename T>
	static T Get(const std::vector<uint8_t>& v, uint64_t at) {
		T value {};
		std::memcpy(&value, v.data() + at, sizeof(value));
		return value;
	}

	explicit World(uint32_t count) {
		Set(manager, 0xb0 + 5 * 8, block);
		Set(manager, 0x60 + 4 * 8, stream);
		Set<uint32_t>(block, ELEMENT + 0x88, count);
		Set<uint8_t>(block, ELEMENT + 0x91, 4);
		Set(stream, 0, page);
		Set(page, (ID & 0x3ff) * 8, entry);
		Set<uint32_t>(frame, FRAME_FIELD, VERSION);
		Set(frame, 0x408, list);
	}
	void Open() { reinterpret_cast<std::atomic<uint64_t>*>(stream.data() + FRAME_AT)->store(reinterpret_cast<uint64_t>(frame.data())); }

	[[nodiscard]] uint32_t Count() const { return Get<uint32_t>(block, ELEMENT + 0x88); }
	[[nodiscard]] uint32_t Listed() const { return Get<uint32_t>(frame, 0x410); }
	[[nodiscard]] bool     Released() const {
        return Count() == 0 && Listed() == 1 && Get<uint32_t>(list, 0x10) == ID &&
               Get<uint64_t>(frame, 0) == reinterpret_cast<uint64_t>(page.data()) &&
               Get<uint32_t>(entry, 0x94) == VERSION && Get<uint32_t>(block, ELEMENT + 0x84) == VERSION;
	}
};

void RealFunction(const char* file) {
	std::vector<uint8_t> code(0x1000);
	FILE*                f = std::fopen(file, "rb");
	if (f == nullptr || std::fread(code.data(), 1, code.size(), f) != code.size()) {
		Check(false, "the local file with the game's code");
		return;
	}
	std::fclose(f);
	std::memcpy(reinterpret_cast<void*>(0x90b961000), code.data(), code.size());
	FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(0x90b961000), code.size());
	for (const uint64_t other: {0x90b546730ULL, 0x900d3e190ULL}) {
		Check(Map(other), "memory for the other functions");
	}
	for (const uint64_t other: {0x90b546730ULL, 0x90b5450a0ULL, 0x900d3e190ULL, 0x900d3e1b0ULL}) {
		Put(other, {0xc3}); // what it calls on this path: two clean-ups, lock and unlock
	}
	const auto call = reinterpret_cast<uint32_t(__attribute__((sysv_abi))*)(uint8_t*, uint32_t)>(0x90b9611b0);
	const auto base = Totals();

	World two(2);
	two.Open();
	Check(call(two.manager.data(), World::HANDLE) == 1 && two.Count() == 1 && two.Listed() == 0, "real: not the last owner");

	World plain(1);
	plain.Open();
	Check(call(plain.manager.data(), World::HANDLE) == 0 && plain.Released(), "real: an open frame, the handle is released");
	Check(Totals().released == base.released && Totals().kept == base.kept, "real: without the guard");

	Sleep_ms(AGAIN_MS + 100);
	for (int i = 0; i < 20; i++) {
		World       late(1);
		std::thread opener([&] {
			Sleep_ms(5 + i);
			late.Open();
		});
		const uint32_t left = call(late.manager.data(), World::HANDLE);
		opener.join();
		Check(left == 0 && late.Released(), "real: the frame opens later, the handle is released all the same");
	}
	Check(Totals().released == base.released + 20 && Totals().kept == base.kept, "real: by the guard, 20 of 20");

	World never(1);
	Check(call(never.manager.data(), World::HANDLE) == 0 && never.Count() == 0 && never.Listed() == 0,
	      "real: never a frame, the function returns and the handle stays");
	Check(Totals().kept == base.kept + 1, "real: counted as kept");
	std::printf("the game's own function: done\n");
	Sleep_ms(4000); // for the line of the guard about the loaded code
}

#endif

} // namespace

int main(int argc, char** argv) {
	Decision();
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	if (!Map(FAULT_PC)) {
		std::printf("the game's addresses are in use: parts 2 and 3 are left out\n");
	} else {
		Check(Install() && Install(), "the handler is installed, once");
		Live();
		if (argc > 1) {
			RealFunction(argv[1]);
		}
	}
#endif
	std::printf(g_failed == 0 ? "StreamGuardTests: OK\n" : "StreamGuardTests: FAILED\n");
	return g_failed == 0 ? 0 : 1;
}
