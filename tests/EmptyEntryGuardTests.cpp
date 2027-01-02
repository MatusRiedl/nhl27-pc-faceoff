// The guard for four places where the game reads through an empty pointer (loader/nhlEmptyEntryGuard.h).
// 1. The decision, with made-up registers and code. 2. Windows: the handler, with small functions at the game's
// addresses that hold the same instructions.
#include "common/common.h"
#include "loader/nhlEmptyEntryGuard.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <map>
#include <tuple>
#include <vector>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#include <windows.h> // IWYU pragma: keep
#endif

namespace {

using namespace Loader::NhlEmptyEntryGuard;

int g_failed = 0;

void Check(bool ok, const char* what) {
	if (!ok) {
		std::printf("FAILED: %s\n", what);
		g_failed++;
	}
}

using Bytes = std::vector<uint8_t>;

const Bytes PICTURE      = {0x48, 0x8b, 0x07, 0xff, 0x50, 0x78};
const Bytes PICTURE_NEXT = {0x48, 0x8b, 0xbb, 0xb8, 0x00, 0x00, 0x00, 0x48, 0x85, 0xff, 0x74, 0x14};
const Bytes DESCRIPTOR   = {0xc4, 0xc2, 0x79, 0x2a, 0x03, 0xc4, 0xc2, 0x79, 0x2a, 0x4b, 0x10};
const Bytes RELEASE      = {0x48, 0x8b, 0x40, 0x18, 0x48, 0x85, 0xc0, 0x75, 0xf4};
const Bytes RELEASE_NEXT = {0x44, 0x89, 0xf0, 0x48, 0x83, 0xc4, 0x18, 0x5b};
// The two loops of a drawing pass, with the load of the entry in front: mov rsi, [r8 + rdx * 8]; inc rdx (and rdx, rcx).
const Bytes PASS_LOAD      = {0x49, 0x8b, 0x34, 0xd0, 0x48, 0xff, 0xc2};
const Bytes PASS           = {0x48, 0x8b, 0x36, 0x48, 0x8b, 0x3c, 0xce, 0x49, 0x89, 0x7e, 0x08, 0x4c,
                              0x89, 0x34, 0xce, 0x49, 0x83, 0xc6, 0x18, 0x49, 0x39, 0xd7, 0x75, 0xe1};
const Bytes PASS_MAIN_LOAD = {0x49, 0x8b, 0x14, 0xc8, 0x48, 0xff, 0xc1};
const Bytes PASS_MAIN      = {0x48, 0x8b, 0x12, 0x48, 0x8b, 0x32, 0x49, 0x89, 0x76, 0x08, 0x4c,
                              0x89, 0x32, 0x49, 0x83, 0xc6, 0x18, 0x49, 0x39, 0xcf, 0x75, 0xe3};

std::map<uint64_t, Bytes> g_code;

void GameCode() {
	g_code = {{PICTURE_PC, PICTURE},
	          {PICTURE_WAIT, PICTURE_NEXT},
	          {DESCRIPTOR_PC, DESCRIPTOR},
	          {RELEASE_PC, RELEASE},
	          {RELEASE_END, RELEASE_NEXT},
	          {PASS_PC, PASS},
	          {PASS_MAIN_PC, PASS_MAIN}};
}

bool FakeRead(uint64_t address, void* out, uint64_t size) {
	const auto it = g_code.find(address);
	if (it == g_code.end() || it->second.size() < size) {
		return false;
	}
	std::memcpy(out, it->second.data(), size);
	return true;
}

int Try(Registers r, uint64_t address) {
	return Resolve(&r, address, FakeRead);
}

void Decision() {
	GameCode();
	Registers picture {PICTURE_PC, 0x1800000000000000, 1, 0, 0};
	Check(Resolve(&picture, 0, FakeRead) == 0 && picture.pc == PICTURE_WAIT, "no image: the way for a missing one");
	Registers entry {DESCRIPTOR_PC, 1, 1, 1, 0};
	Check(Resolve(&entry, 0, FakeRead) == 1 && entry.pc == DESCRIPTOR_PC && entry.r11 != 0 && entry.r11 % 16 == 0,
	      "an empty entry: the same instruction again, from aligned memory");
	std::array<uint8_t, 32> zero {};
	Check(std::memcmp(reinterpret_cast<const void*>(entry.r11), zero.data(), zero.size()) == 0, "32 zero bytes");
	Registers release {RELEASE_PC, 0, 0, 1, 1};
	Check(Resolve(&release, 0x18, FakeRead) == 2 && release.pc == RELEASE_END, "no object: the function's end");

	Registers pass {PASS_PC, 1, 1, 1, 1, 0, 3};
	Check(Resolve(&pass, 0, FakeRead) == 3 && pass.pc == PASS_NEXT && pass.rdx == 3, "no list: the next one");
	Registers main {PASS_MAIN_PC, 1, 3, 1, 1, 1, 0};
	Check(Resolve(&main, 0, FakeRead) == 3 && main.pc == PASS_MAIN_NEXT && main.rcx == 3, "no list, the other loop");

	Check(Try({PASS_PC, 0, 0, 0, 0, 0x50, 0}, 0x50) == -1, "a list pointer that is wrong, not empty");
	Check(Try({PASS_MAIN_PC, 0, 0, 0, 0, 0, 0x50}, 0x50) == -1, "the same in the other loop");
	Check(Try({PICTURE_PC + 1, 0, 0, 0, 0}, 0) == -1, "another place");
	Check(Try({PICTURE_PC, 0, 0, 0x50, 0}, 0x50) == -1, "an image pointer that is wrong, not empty");
	Check(Try({DESCRIPTOR_PC, 0, 0, 0, 0x50}, 0x50) == -1, "an entry that is wrong, not empty");
	Check(Try({DESCRIPTOR_PC, 0, 0, 0, 0}, 0x10) == -1, "another address than the register says");
	Check(Try({RELEASE_PC, 0x50, 0x50, 0, 0}, 0x68) == -1, "an object pointer that is wrong, not empty");
	Check(Try({RELEASE_PC, 0, 0x50, 0, 0}, 0x18) == -1, "a break later in the chain");

	for (const auto& [at, r, address]: std::initializer_list<std::tuple<uint64_t, Registers, uint64_t>> {
	         {PICTURE_PC, {PICTURE_PC, 0, 0, 0, 0}, 0},
	         {PICTURE_WAIT, {PICTURE_PC, 0, 0, 0, 0}, 0},
	         {DESCRIPTOR_PC, {DESCRIPTOR_PC, 0, 0, 0, 0}, 0},
	         {RELEASE_PC, {RELEASE_PC, 0, 0, 0, 0}, 0x18},
	         {RELEASE_END, {RELEASE_PC, 0, 0, 0, 0}, 0x18},
	         {PASS_PC, {PASS_PC, 0, 0, 0, 0}, 0},
	         {PASS_MAIN_PC, {PASS_MAIN_PC, 0, 0, 0, 0}, 0}}) {
		GameCode();
		Check(Try(r, address) >= 0, "ours before the change");
		g_code[at][2] ^= 1;
		Check(Try(r, address) == -1, "other game code is left alone");
		g_code.erase(at);
		Check(Try(r, address) == -1, "code that cannot be read is left alone");
	}
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS

bool Map(uint64_t address) {
	constexpr uint64_t block = 0x10000;
	const uint64_t     at    = address & ~(block - 1);
	auto* p = VirtualAlloc(reinterpret_cast<void*>(at), block, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
	return reinterpret_cast<uint64_t>(p) == at;
}

void Put(uint64_t at, const Bytes& bytes) {
	std::memcpy(reinterpret_cast<void*>(at), bytes.data(), bytes.size());
	FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(at), bytes.size());
}

Bytes Join(std::initializer_list<Bytes> parts) {
	Bytes all;
	for (const auto& p: parts) {
		all.insert(all.end(), p.begin(), p.end());
	}
	return all;
}

void Live() {
	// The copy loop of the game: rcx = target, r9 = list, r8 = bytes of the list, r10 = 0. mov rcx/r9/r8 come from
	// the call (rcx, rdx, r8): mov r9, rdx; xor r10d, r10d; loop: mov r11, [r9 + r10].
	const uint64_t loop = DESCRIPTOR_PC - 4;
	Put(loop - 6, {0x49, 0x89, 0xd1, 0x45, 0x31, 0xd2});
	Put(loop, Join({{0x4f, 0x8b, 0x1c, 0x11},
	                DESCRIPTOR,
	                {0xc4, 0xa1, 0x79, 0xe7, 0x04, 0x91, 0xc4, 0xa1, 0x79, 0xe7, 0x4c, 0x91, 0x10, 0x49, 0x83, 0xc2,
	                 0x08, 0x4d, 0x39, 0xd0, 0x75, 0xdb, 0xc3}}));
	alignas(32) std::array<std::array<uint8_t, 32>, 5> source {};
	alignas(32) std::array<std::array<uint8_t, 32>, 5> target {};
	std::array<const void*, 5>                         list {};
	for (size_t i = 0; i < source.size(); i++) {
		source[i].fill(static_cast<uint8_t>(i + 1));
		target[i].fill(0xee);
		list[i] = source[i].data();
	}
	list[1] = nullptr;
	list[4] = nullptr;
	reinterpret_cast<void (*)(void*, const void*, uint64_t)>(loop - 6)(target.data(), list.data(), sizeof(list));
	source[1].fill(0);
	source[4].fill(0);
	Check(target == source, "a list with two empty entries: zeros there, every other entry is copied");
	Check(Count(1) == 2, "counted");

	// The picture: push rbx; sub rsp, 0x20; mov rbx, rcx; mov rdi, [rbx + 0x80] (rdi is kept in the red zone's place).
	const uint64_t entry = PICTURE_PC - 0x13;
	Put(entry, {0x53, 0x57, 0x48, 0x83, 0xec, 0x28, 0x48, 0x89, 0xcb, 0x90, 0x90, 0x90,
	            0x48, 0x8b, 0xbb, 0x80, 0x00, 0x00, 0x00});
	// An image: mov rax, [rdi]; call [rax + 0x78]; add rsp, 0x28; pop rdi; pop rbx; ret.
	Put(PICTURE_PC, Join({PICTURE, {0x48, 0x83, 0xc4, 0x28, 0x5f, 0x5b, 0xc3}}));
	// None: mov rdi, [rbx + 0xb8]; test rdi, rdi; je + 0x14 to: mov eax, 7; and the same end.
	Put(PICTURE_WAIT, PICTURE_NEXT);
	Put(PICTURE_WAIT + 0x20, {0xb8, 0x07, 0x00, 0x00, 0x00, 0x48, 0x83, 0xc4, 0x28, 0x5f, 0x5b, 0xc3});
	const auto           draw = reinterpret_cast<uint32_t (*)(void*)>(entry);
	std::array<uint64_t, 32> object {};
	std::array<uint64_t, 32> table {};
	const uint64_t           image = reinterpret_cast<uint64_t>(table.data());
	const auto               three = +[]() -> uint32_t { return 3; };
	table[0x78 / 8]                = reinterpret_cast<uint64_t>(three);
	object[0x80 / 8]               = reinterpret_cast<uint64_t>(&image);
	Check(draw(object.data()) == 3 && Count(0) == 0, "a picture with an image: no exception");
	object[0x80 / 8] = 0;
	Check(draw(object.data()) == 7 && Count(0) == 1, "a picture without one: the game's way for that");

	// The release: push rbp; mov rbp, rsp; five pushes; sub rsp, 0x18; r14d = 0; rax = rcx; jump to the read.
	const uint64_t start = RELEASE_PC - 0x40;
	Put(start, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x18,
	            0x45, 0x31, 0xf6, 0x48, 0x89, 0xc8, 0xeb, 0x24});
	Put(RELEASE_PC - 3, {0x49, 0x89, 0xc5}); // mov r13, rax: the chain's loop starts here
	// After the chain: mov r14d, 5; jump to the end.
	Put(RELEASE_PC, Join({RELEASE, {0x41, 0xbe, 0x05, 0x00, 0x00, 0x00, 0xe9, 0x1c, 0x01, 0x00, 0x00}}));
	Put(RELEASE_END, Join({RELEASE_NEXT, {0x41, 0x5c, 0x41, 0x5d, 0x41, 0x5e, 0x41, 0x5f, 0x5d, 0xc3}}));
	const auto              release = reinterpret_cast<uint32_t (*)(void*)>(start);
	std::array<uint64_t, 4> last {};
	std::array<uint64_t, 4> first {0, 0, 0, reinterpret_cast<uint64_t>(last.data())};
	Check(release(first.data()) == 5 && Count(2) == 0, "an object: no exception");
	Check(release(nullptr) == 0 && Count(2) == 1, "none: the function's end, 0");

	// The pass: every list gets this pass's node in front of its chain. rcx = lists, rdx = nodes, r8 = how many lists,
	// r9 = number of the thread. push rsi, rdi, r14, r15; mov r14, rdx; mov r15, r8; mov r8, rcx; mov rcx, r9; and
	// xor edx, edx (the other loop: xor ecx, ecx); jump to the loop. After it: pop r15, r14, rdi, rsi; ret.
	const Bytes enter = {0x56, 0x57, 0x41, 0x56, 0x41, 0x57, 0x49, 0x89, 0xd6, 0x4d, 0x89, 0xc7, 0x49, 0x89, 0xc8, 0x4c, 0x89, 0xc9};
	const Bytes leave = {0x41, 0x5f, 0x41, 0x5e, 0x5f, 0x5e, 0xc3};
	struct Node {
		uint64_t pass, next, count;
	};
	int n = 0;
	for (const auto& [pc, load, loop_code, zero, thread]:
	     std::initializer_list<std::tuple<uint64_t, Bytes, Bytes, Bytes, uint64_t>> {
	         {PASS_PC, PASS_LOAD, PASS, {0x31, 0xd2}, 2}, {PASS_MAIN_PC, PASS_MAIN_LOAD, PASS_MAIN, {0x31, 0xc9}, 0}}) {
		// One loop after the other: the real ones are closer together than this test's way in and out.
		Put(pc - 7, Join({load, loop_code, leave}));
		Put(pc - 7 - 20, Join({enter, zero}));
		const auto add = reinterpret_cast<void (*)(const void*, Node*, uint64_t, uint64_t)>(pc - 7 - 20);
		std::array<std::array<uint64_t, 4>, 13> chains {};
		std::array<const void*, 13>             fields {};
		std::array<const void*, 13>             lists {};
		for (size_t i = 0; i < lists.size(); i++) {
			chains[i].fill(100 + i);
			fields[i] = chains[i].data();
			lists[i]  = &fields[i];
		}
		std::array<Node, 13> nodes {};
		add(lists.data(), nodes.data(), lists.size(), thread);
		Check(Count(3) == static_cast<uint64_t>(n), "a pass with every list: no exception");
		bool good = true;
		for (size_t i = 0; i < lists.size(); i++) {
			good = good && chains[i][thread] == reinterpret_cast<uint64_t>(&nodes[i]) && nodes[i].next == 100 + i;
			chains[i].fill(100 + i);
		}
		Check(good, "every list has the pass");
		// The lists that were empty in both reports.
		lists[2] = lists[3] = lists[7] = nullptr;
		nodes                          = {};
		add(lists.data(), nodes.data(), lists.size(), thread);
		n += 3;
		Check(Count(3) == static_cast<uint64_t>(n), "three empty entries: counted");
		good = true;
		for (size_t i = 0; i < lists.size(); i++) {
			const bool there = lists[i] != nullptr;
			good = good && chains[i][thread] == (there ? reinterpret_cast<uint64_t>(&nodes[i]) : 100 + i) &&
			       nodes[i].next == (there ? 100 + i : 0);
		}
		Check(good, "the other ten lists have the pass, each with its own node");
	}
}

#endif

} // namespace

int main() {
	Decision();
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	if (!Map(PICTURE_PC) || !Map(DESCRIPTOR_PC) || !Map(RELEASE_PC) ||
	    !Map(PASS_PC)) {
		std::printf("FAILED: the game's addresses are in use\n");
		return 1;
	}
	Check(Install() && Install(), "the handler is installed, once");
	Live();
#endif
	std::printf(g_failed == 0 ? "EmptyEntryGuardTests: OK\n" : "EmptyEntryGuardTests: FAILED\n");
	return g_failed == 0 ? 0 : 1;
}
