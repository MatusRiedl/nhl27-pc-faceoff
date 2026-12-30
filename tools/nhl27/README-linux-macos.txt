NHL 27 FACEOFF for Linux and macOS: EXPERIMENTAL

Nobody on the team could test the game itself on these systems. It can fail to start, show wrong pictures or stop.
The Faceoff window is for Windows only. Here you start the game with a script.

You need
- Linux: x86-64, a Vulkan 1.3 driver, 16 GB of memory or more.
- macOS: Apple Silicon with Rosetta 2, or an Intel Mac. Expect low speed.
- Your own copy of NHL 27: a folder with eboot.bin.

Start
1. Unpack this package into a folder of its own.
2. macOS only: xattr -dr com.apple.quarantine .
3. ./play-nhl27.sh "/path/to/the/game/folder"

Not in this version: DLSS, FSR 3 and 4, XeSS, frame generation and online play.
Settings: write KEY=VALUE lines to a file my.env, for example SCREEN=2560x1440.

Report: please send play_log.txt and play_log_errors.txt, your system and your graphics card.
