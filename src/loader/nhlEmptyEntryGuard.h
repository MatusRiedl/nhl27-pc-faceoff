#ifndef KYTY_LOADER_NHL_EMPTY_ENTRY_GUARD_H_
#define KYTY_LOADER_NHL_EMPTY_ENTRY_GUARD_H_

#include <cstdint>

// NHL 27 (PPSA34063 v01.003.001): three places where the game reads through a pointer without a check, and players'
// games ended there because it was empty. Each place has a safe way on, which the game's own code takes:
//  - a small picture (80 x 80, reports 444, 449, 463) that has no image yet: the function's own way for that case,
//    which takes the stand-in image when it is there and otherwise tries again in the next frame;
//  - the descriptors of a view, copied from a list of pointers (reports 205 and twelve more): the loop copies 32 zero
//    bytes for the empty entry, a descriptor without a resource;
//  - the last release of a handle whose object is already gone (reports 451 and 459): the function's end.
// Why the entry is empty is not known. The guard only acts on exactly this fault, in exactly this code.
namespace Loader::NhlEmptyEntryGuard {

struct Registers {
	uint64_t pc  = 0;
	uint64_t rax = 0;
	uint64_t rcx = 0;
	uint64_t rdi = 0;
	uint64_t r11 = 0;
};

using ReadFn = bool (*)(uint64_t address, void* out, uint64_t size);

constexpr uint64_t PICTURE_PC    = 0x907e342e6; // mov rax, [rdi]: the image at [object + 0x80]
constexpr uint64_t PICTURE_WAIT  = 0x907e34a8e; // no image: the stand-in, or nothing and again in the next frame
constexpr uint64_t DESCRIPTOR_PC = 0x9300dbbf4; // vmovntdqa xmm0, [r11]
constexpr uint64_t RELEASE_PC    = 0x90091ba50; // mov rax, [rax + 0x18]: the object of the handle
constexpr uint64_t RELEASE_END   = 0x90091bb80; // returns r14d, 0 here; no lock is held

constexpr int PLACES = 3;

// The place (0 to 2) of a read fault at `address`, with the registers changed so that the game goes on; -1: not ours.
int Resolve(Registers* registers, uint64_t address, ReadFn read);

// Windows: adds the handler in front of the general one, which ends the process. KYTY_NHL_EMPTY_ENTRY_GUARD=0: off.
bool Install() noexcept;

// How often each place was passed.
uint64_t Count(int place);

} // namespace Loader::NhlEmptyEntryGuard

#endif // KYTY_LOADER_NHL_EMPTY_ENTRY_GUARD_H_
