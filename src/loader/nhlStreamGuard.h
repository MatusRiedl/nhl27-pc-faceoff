#ifndef KYTY_LOADER_NHL_STREAM_GUARD_H_
#define KYTY_LOADER_NHL_STREAM_GUARD_H_

#include <cstdint>

// NHL 27 (PPSA34063 v01.003.001): the game crashes when a job drops the last reference to a render handle while
// the game has no open frame for its handles. That job builds a picture for a piece of equipment and holds its own
// references; when the player moves on before it ends, it is the last owner. The game then reads through a null
// frame pointer. The guard waits for the game to open its next frame and lets the release run again from its start.
namespace Loader::NhlStreamGuard {

constexpr uint64_t FAULT_PC   = 0x90b96124e; // reads FRAME_FIELD of the open frame (rax)
constexpr uint64_t RETRY_PC   = 0x90b961221; // reads the stream and its frame again, from rbx, r12 and r8 only
constexpr uint64_t RETURN_PC  = 0x90b9613a1; // the function's end: returns r14d, which is 0 here; no lock is held
constexpr uint64_t FRAME_AT   = 0x400;       // stream: the open frame, null between two frames
constexpr uint64_t FRAME_FIELD = 0x428;
constexpr uint32_t WAIT_MS       = 250; // several frames, also on a slow PC
constexpr uint32_t WAIT_AGAIN_MS = 5;   // for a second after a wait that found no frame
constexpr uint32_t AGAIN_MS      = 1000;

struct Fault {
	uint64_t pc      = 0;
	uint64_t address = 0;
	bool     read    = false;
	uint64_t rax     = 0;
	uint64_t rbp     = 0;
};

using ReadFn = bool (*)(uint64_t address, void* out, uint64_t size);

// The game's code at the three places, as the guard expects it.
bool CodeMatches(ReadFn read);

// This fault, in this game's code (CodeMatches).
bool IsOurs(const Fault& fault, ReadFn read);

// Waits for the open frame of the stream the code has at [rbp - 0x40]. True: run again from RETRY_PC.
// False: no frame in time, the handle stays (a small leak) and the code goes on at RETURN_PC.
bool WaitForFrame(const Fault& fault, ReadFn read, uint32_t limit_ms, double* waited_ms);

// Windows: adds the handler in front of the others (the general one ends the process), and prints one line when the
// code is loaded: armed, or the code differs. KYTY_NHL_STREAM_GUARD=0: off.
bool Install() noexcept; // noexcept: the caller keeps its PGO profile

struct Counts {
	uint64_t released = 0;
	uint64_t kept     = 0;
};
Counts Totals();

} // namespace Loader::NhlStreamGuard

#endif // KYTY_LOADER_NHL_STREAM_GUARD_H_
