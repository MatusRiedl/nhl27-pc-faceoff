#ifndef KYTY_LIBS_CROSSCREASE_LIVE_H_
#define KYTY_LIBS_CROSSCREASE_LIVE_H_

// CrossCrease live rink (NHL 27 PPSA34063 v01.003.001, online play only).
//
// While a match runs, reads the puck, the game clock, the period and the skaters' positions from the
// game's static data 60 times a second (a frame is kept whenever something moved) and sends them twice a
// second to the CrossCrease server, which shows them on crosscrease.com (a rink seen from above on the
// Matches page). Goals are recognised from the puck entering a net just before the clock stops, and the
// team stats (score, shots, hits, blocked shots, passes, faceoffs, time on attack, penalty minutes, power
// plays) are read from the game's own team table whenever they change. Only game state is sent. Requests
// are signed with the player's CrossCrease sign-in secret, which itself never leaves the PC. The server
// accepts data only from players in a running online match.
//
// Does nothing offline, for other games or versions, or when the static layout does not match.
// Research and addresses: CrossCrease Blaze archive, NHL27/PS5/v01.003.001/Research/puck-tracking.md.

#include <cstdint>

namespace Libs::CrossCreaseLive {

// Called once after the main executable is loaded and relocated.
void Start(uint64_t eboot_base);

} // namespace Libs::CrossCreaseLive

#endif /* KYTY_LIBS_CROSSCREASE_LIVE_H_ */
