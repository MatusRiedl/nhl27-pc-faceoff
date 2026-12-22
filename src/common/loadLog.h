#ifndef KYTY_COMMON_LOAD_LOG_H_
#define KYTY_COMMON_LOAD_LOG_H_

#include <cstdint>

// NHL27LOAD: how busy the graphics card and the processor are, every 5 s, so a log and the overlay can say
// what limits the frame rate. Windows only ("GPU Engine" performance counters, any card maker).
//   NHL27LOAD t=310 card=97 other=0 cpu=34 pc=41 cap=60
//   card  = the emulator's busiest engine on the card, % of the time
//   other = all other programs' busiest engines together (without the Windows desktop)
//   cpu   = the emulator's share of the processors it may use, pc = the whole PC
//   cap   = the frame rate setting in effect (Hz)
namespace Common::LoadLog {

struct Load {
	int card  = -1; // -1 = not known (yet)
	int other = -1;
	int cpu   = -1;
	int pc    = -1;
};

// KYTY_LOAD_LOG=0 turns it off.
void Start();
[[nodiscard]] Load Latest() noexcept;

void                   SetCap(uint32_t hz) noexcept;
[[nodiscard]] uint32_t Cap() noexcept;

enum class Limit { Unknown, Cap, Card, OtherPrograms, Processor };
// The rule Faceoff uses too (faceoff/api.py limited_by).
[[nodiscard]] Limit LimitedBy(double fps, uint32_t cap, const Load& load) noexcept;

} // namespace Common::LoadLog

#endif /* KYTY_COMMON_LOAD_LOG_H_ */
