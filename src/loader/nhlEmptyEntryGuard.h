#ifndef KYTY_LOADER_NHL_EMPTY_ENTRY_GUARD_H_
#define KYTY_LOADER_NHL_EMPTY_ENTRY_GUARD_H_

#include <cstdint>

// NHL 27 (PPSA34063 v01.003.001): four places where the game reads through a pointer without a check, and players'
// games ended there because it was empty. Each place has a safe way on, which the game's own code takes:
//  - a small picture (80 x 80, reports 444, 449, 463) that has no image yet: the function's own way for that case,
//    which takes the stand-in image when it is there and otherwise tries again in the next frame;
//  - the descriptors of a view, copied from a list of pointers (reports 205 and twelve more): the loop copies 32 zero
//    bytes for the empty entry, a descriptor without a resource;
//  - the last release of a handle whose object is already gone (reports 451 and 459): the function's end;
//  - the lists that a drawing pass is added to (reports 454 and 499): the entry is left out. The same function (at
//    0x9095ccae0) leaves empty entries out in its first loop over this list, and the second loop forgets the check.
// Why the entry is empty in the first three is not known. The guard only acts on exactly this fault, in exactly this code.
namespace Loader::NhlEmptyEntryGuard {

struct Registers {
	uint64_t pc  = 0;
	uint64_t rax = 0;
	uint64_t rcx = 0;
	uint64_t rdi = 0;
	uint64_t r11 = 0;
	uint64_t rsi = 0;
	uint64_t rdx = 0;
};

using ReadFn = bool (*)(uint64_t address, void* out, uint64_t size);

constexpr uint64_t PICTURE_PC    = 0x907e342e6; // mov rax, [rdi]: the image at [object + 0x80]
constexpr uint64_t PICTURE_WAIT  = 0x907e34a8e; // no image: the stand-in, or nothing and again in the next frame
constexpr uint64_t DESCRIPTOR_PC = 0x9300dbbf4; // vmovntdqa xmm0, [r11]
constexpr uint64_t RELEASE_PC    = 0x90091ba50; // mov rax, [rax + 0x18]: the object of the handle
constexpr uint64_t RELEASE_END   = 0x90091bb80; // returns r14d, 0 here; no lock is held
constexpr uint64_t PASS_PC       = 0x9095cce37; // mov rsi, [rsi]: a list of the pass, in a thread with a number
constexpr uint64_t PASS_NEXT     = 0x9095cce46; // the next list
constexpr uint64_t PASS_MAIN_PC  = 0x9095cce67; // mov rdx, [rdx]: the same loop, in a thread without one
constexpr uint64_t PASS_MAIN_NEXT = 0x9095cce74;

constexpr int PLACES = 4;

// The place (0 to 3) of a read fault at `address`, with the registers changed so that the game goes on; -1: not ours.
int Resolve(Registers* registers, uint64_t address, ReadFn read);

// Windows: adds the handler in front of the general one, which ends the process. KYTY_NHL_EMPTY_ENTRY_GUARD=0: off.
bool Install() noexcept;

// How often each place was passed.
uint64_t Count(int place);

} // namespace Loader::NhlEmptyEntryGuard

#endif // KYTY_LOADER_NHL_EMPTY_ENTRY_GUARD_H_
