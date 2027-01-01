NHL 27 FACEOFF for Linux and macOS: EXPERIMENTAL

Linux: a player (mayorgergich) played more than two hours on a build of v0.70.3 with their own fixes, on an NVIDIA card with 8 GB.
This package has the same fixes, but it was not played yet. macOS: nobody has tried the game yet.
It can fail to start, show wrong pictures or stop.
The Faceoff window is for Windows only. Here you start the game with a script.

You need
- Linux: x86-64, a Vulkan 1.3 driver, 16 GB of memory or more.
- macOS: Apple Silicon with Rosetta 2, or an Intel Mac. Expect low speed.
- Your own copy of NHL 27: a folder with eboot.bin.

Start
1. Unpack this package into a folder of its own.
2. macOS only: xattr -dr com.apple.quarantine .
3. ./play-nhl27.sh "/path/to/the/game/folder"

DLSS on Linux (NVIDIA RTX): put libnvidia-ngx-dlss.so.<version> from NVIDIA's public DLSS SDK in a folder "dlss" next to
kyty_emulator, and write KYTY_DLSS=1 to my.env.

Online play (test, needs python3 and NHL 27 01.003.001)
1. Play offline once, to see that the game runs.
2. python3 online.py id NAME       your online ID: 3 to 16 letters, digits, - or _. Your first sign-in claims the name.
   Did you play online on Windows? Use that ID: python3 online.py id --file /path/to/crosscrease-identity.json
   Keep a copy of the ID file and never share it. It is in ~/.config/faceoff.
3. ./play-nhl27.sh --online        or write ONLINE=1 to my.env. If online is not possible, the script says why and starts offline.
"Sign in required" with "all the active profiles": the game sees a second controller, and only the first player is signed in.
Unplug it. If one controller shows up twice (the real one and a virtual one made from it), hide the real one in my.env with its
numbers from lsusb: SDL_GAMECONTROLLER_IGNORE_DEVICES=0x3537/0x1022

Not in this version: FSR 3 and 4, XeSS and frame generation.
Settings: write KEY=VALUE lines to a file my.env, for example SCREEN=2560x1440.

Report: please send play_log.txt and play_log_errors.txt, your system and your graphics card.
