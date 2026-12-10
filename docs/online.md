# Online play (ALPHA)

The game's online modes talk to EA's servers. An emulated PS5 can't use them, and Faceoff never contacts them. A community
server stands in: sign-in, Online Versus matchmaking, results and records. The match itself runs directly between the two
players' PCs. Faceoff's **Multiplayer** tab shows who runs the server.

Status: **a test.** Full online matches are not tested with v0.50.0. Other online modes than Online Versus are not
supported yet.

## Play

1. Play offline once, to see that the game runs.
2. **Multiplayer** tab: choose your online ID (3 to 16 letters, digits, `-` or `_`). Your first sign-in claims the name. Did
   you play online before? Use your old ID file (**I have an ID file**).
3. Press **Play NHL 27**. It goes online by itself when everything is ready. If not, it starts offline, and the tab says
   what is in the way.
4. Main menu → **Online Versus** → **Play Online Versus**. Pick team, jersey and playbook and confirm your controls. The
   search starts by itself. Search at the same time as your friend, in the same mode.

Online play uses the same build, settings, saves and shader cache as offline play.

## What you need

- NHL 27 (PPSA34063) with update **01.003.001**. With another version the game starts offline, and Faceoff says so.
- The same Faceoff version on both PCs, so that both games compute the same match.
- Windows Firewall: allow `kyty_emulator.exe` when Windows asks (private and public networks).
- Matches run over **UDP 3659** between the two PCs. If you are paired but the match never starts, forward UDP 3659 on your
  router to your PC.
- VPN programs can stay on: the emulator uses the network card that Windows uses for the Internet.

## Your ID file

The Multiplayer tab shows your ID file (**Change** → **Show my ID file**). It holds your online ID and the secret that proves
that the name is yours.

- **Keep it, and never share it.** Copy it to a new PC to keep your name. Without it nobody can use the name again.
- Updates keep it. **Make a report** never takes it along.

## If something goes wrong

- **The game starts, but the online modes never connect:** your name was claimed before with another ID file (another folder
  or PC). The server takes a name only with the file of its first sign-in. Use that file, or make a new name.
- **You are paired, but the match never starts:** see UDP 3659 above.
- **"Offline this time":** the text behind it says why, for example no Internet or another game version.

## How it works

- Faceoff looks up the server's address at each start. EA's host names go to that address, and the emulator refuses every
  other name. If the online settings are missing or broken, the emulator refuses each name too.
- For this one start, the emulator replaces the key of the certificate authority that the game trusts with the
  server's, in memory. The game files do not change. No private key is included.
- The online code does nothing in offline play.

## Live rink

During an online match, Faceoff reads where the puck and the skaters are, the game clock and the period from the
game (NHL 27 1.003.001 only), about 30 times a second. Twice a second it sends them to the online server, which shows
the match live on its Matches page as a rink seen from above. It also reports a goal when the puck
enters a net just before the clock stops, and the team stats from the game's own table (score, shots, hits, blocked shots,
passes, faceoffs, time on attack, penalty minutes, power plays) whenever they change. To find that table, Faceoff searches
the game's memory once per match, which takes about a second on its own thread.

- It is always on in online matches and needs no setting. One player in a match is enough for the match to show.
- Only game state is sent: positions, clock, period, goals and team stats. Each report is signed with your sign-in secret, which
  itself never leaves the PC. The server accepts reports only from players in a running online match.
- Nothing is read or sent in offline play, in menus, or for other games and versions.

## Build info

So the online server's admins can tell which Faceoff a player runs when they look into a problem, Faceoff sends its
build after sign-in and then once an hour: the build name shown in the window title, the release or commit, the game's
title ID and version, the Windows version and, on Wine or Proton, Wine's version.

- Nothing else is sent: no paths, hardware IDs or addresses. It is signed like the live rink reports.
- It is sent only when online is on, for any game played online. Nothing is sent in offline play.
