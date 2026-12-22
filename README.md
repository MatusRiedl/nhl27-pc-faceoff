<div align="center">

# 🏒 FACEOFF: NHL 27 on PC

### Play **NHL 27** on your Windows PC: menus at 30 fps, play at 60, the game on screen in about 8 seconds.
*One launcher picks the emulator build, sets it up and starts the game. Brought to you by [Puck Peak](https://www.puckpeak.com).*

[**⬇ Download the latest version**](../../releases/latest)
&nbsp;·&nbsp; [Quick start](QUICKSTART.md) &nbsp;·&nbsp; [What's new](CHANGELOG.md)

[![Join the Puck Peak Discord](https://img.shields.io/badge/Discord-Join_Puck_Peak-5865F2?style=for-the-badge&logo=discord&logoColor=white)](https://gg.puckpeak.com)
[![Buy me a coffee](https://img.shields.io/badge/Ko--fi-Buy_me_a_coffee-FF5E5B?style=for-the-badge&logo=ko-fi&logoColor=white)](https://ko-fi.com/iksperial)

Questions, news and help: **[gg.puckpeak.com](https://gg.puckpeak.com)**<br>
Support the development, updates and maintenance: **[Buy me a coffee](https://ko-fi.com/iksperial)** ☕

<img src="docs/shot_play.png" width="720" alt="The Faceoff launcher, ready to play NHL 27">

</div>

## ✨ What you get

- 🖥 **A launcher, not a pile of scripts.** Unzip, start `Faceoff.exe`, point it at your NHL 27 folder and press
  **Play NHL 27**. Faceoff checks the game, the emulator and the shader cache and shows a check mark for each.
- ⚡ **A tuned emulator.** NHL 27 runs on our build of [duy64/KytyPS5-nhl](https://github.com/duy64/KytyPS5-nhl), a
  KytyPS5 fork: the game's own frame pacing (30 fps menus, 60 fps play), PGO and AVX2 builds, shaders built in the
  background, no full-match GPU hang, less memory, and fixes for Be a Pro crashes and broken images.
- 🆕 **New in v0.70.0:** more frames on small processors (up to 8 threads), a **Mods** tab, mouse buttons as keys, your own
  DLSS 5 file, a one-click fix for the Windows paging file, a better way out when the graphics card is full, **MFG Unlocker**
  for frame generation on RTX 20 and 30 (a test), a fix for the black Faceoff window (most of all with RivaTuner or MSI
  Afterburner), **Start the game right away**, two changes for glitches on AMD cards, and likely fixes for a rare crash in
  replays (by Luke-F-Harris) and for broken letters in menus.
- 🚀 **Since v0.60.1: a start in about half the time.** From the start of the emulator to the game's first picture
  in about 8 s, before about 17 s (test PC, 8 cores). Packed game folders (`ampr_zstd-*.pak`) work as they are, and
  a fix for white sparkles in cutscenes (both by hilals). All changes: [CHANGELOG.md](CHANGELOG.md).
- 🔀 **Pick your build.** A dropdown on the Play tab lists the newest build and the builds on your PC. Every update
  selects the new build; older ones stay so you can switch back. Downloads are checked against their SHA-256.
- 🎛 **Graphics tab.** Resolution (720p to 4K; the game renders a share of it, so lower is faster), windowed or
  fullscreen, Keep 16:9 or Stretch on an ultrawide or 4:3 screen, the upscaler (the game's own FSR 2, NVIDIA DLSS or
  Intel XeSS) with quality presets, DLSS frame generation 2x/3x/4x (experimental, RTX 40/50), DLSS 5 (experimental,
  any RTX card), sharpening, **Frame rate** (60, 120, 144 or Unlimited; menus at 60 if you want), and an Advanced
  section. **Use recommended settings** picks settings for a card with 8 GB or less. Trophy pop-ups on the Play tab.
- 📁 **Game folder tools.** Faceoff names the missing or wrong-size files in your game folder before you play.
  **Set up from archive** unpacks a zip, 7z or rar of your own game folder; **Shrink game files** uses Windows'
  compression to save disk space, with undo.
- 🎮 **Controls tab.** Rebind the keyboard, the mouse buttons and the controller: click a box, then press the key or button.
- 🌐 **Multiplayer tab (ALPHA).** Online play through a community server, as a test. The tab shows who plays now and
  the live games on a moving rink, also while you play. [How to play online](docs/online.md).
- 👥 **Friends panel (F3, ALPHA).** In the game: find players, friend requests, chat, and challenges to Online
  Versus. One friends list with the server's NHL 17 and NHL 20 players. Online play only.
- 🔄 **Updates itself.** Faceoff checks for a new release at every start and every 30 minutes, then installs it and restarts by itself.
- 🔒 **Your saves stay put.** Saves, trophies and the shader cache live next to `Faceoff.exe`, shared by every build.
  Updates never touch them.
- 🧾 **Crash reports one click away.** After a crash Faceoff shows the play log and jumps to the error. **Make a report**
  puts the logs and the PC data in one zip for a bug report; Faceoff uploads nothing.
- 🏒 **The Puck Peak family.** Same look as Blueline and Overtime, with the app dock to jump between them.

<div align="center">
<img src="docs/shot_graphics.png" width="48%" alt="The Graphics tab: resolution, frame rate, upscaler, and the This PC card"> <img src="docs/shot_controls.png" width="48%" alt="The Controls tab: keyboard and controller rebinding">
<img src="docs/shot_running.png" width="48%" alt="In game: the Play button shows the time played"> <img src="docs/shot_log.png" width="48%" alt="The play log after a crash, with the session's fps and Jump to error">
</div>

## 🚀 Get started

1. Download `Faceoff-v0.70.0.zip` from the [release page](../../releases/latest) and extract it anywhere you can write
   to (not inside `Program Files`, at least 2 GB free).
2. Start `Faceoff.exe`. Windows SmartScreen warns because the exe is not signed: choose **More info**, then
   **Run anyway**.
3. **Browse** to your NHL 27 folder, the one that holds `eboot.bin`.
4. Press the green **Play NHL 27** button. The first start takes longer while the shaders compile, and the first
   arena load can stutter; that happens once (and again after a graphics driver update).

**Coming from RC5:** Faceoff offers the update by itself and keeps your saves and shader cache. Take the new
`Faceoff.exe` out of the release zip once and put it over the old one: RC5's launcher reads 0.10.x and later as older. From v0.10.0 on, everything updates by itself.

Step by step, with controls and troubleshooting: [QUICKSTART.md](QUICKSTART.md).

## What you need

- Windows 10 or 11, 64-bit.
- A CPU with AVX2 (Intel Haswell / AMD Zen or newer). Without AVX2 the game won't start.
- 16 GB of RAM at least (tight: close other large apps; tested with an imitation of a 16 GB PC, not on a real one);
  32 GB recommended. About 8-9 GB of video memory at 1440p. With 8 GB or less, use 1080p (**Graphics tab → Use
  recommended settings**).
  Windows also needs room to commit about 28 GB for a match (RAM plus pagefile), so keep the pagefile
  system-managed and close other large apps. Faceoff's **This PC** card shows whether your PC has that room, and **Fix it**
  there sets the pagefile for you.
- The latest Microsoft Visual C++ Redistributable (x64) and a current GPU driver.
- For frame generation (experimental): a GeForce RTX 40 or 50 series card (3x and 4x: RTX 50) and
  Hardware-accelerated GPU scheduling on in Windows (Settings → Display → Graphics). RTX 20 and 30: only with **MFG
  Unlocker**, a community tool that Faceoff downloads from its creator's page when you press its button. Not tested.
- For DLSS 5 (experimental): any GeForce RTX card. Faceoff downloads the DLSS 5 file (276 MB) the first time, or you
  choose your own `nvngx_dlssnr.dll` on the Graphics tab.
- Your own dump of NHL 27: **PPSA34063, tested with 01.003.001**.

Tested on a Ryzen 7 9800X3D, an RTX 5080 and 32 GB of RAM. Other GPUs have not been tried here.

## Known issues

- **Short heavy moments** at a few points of a match, for example some goal replays: 1-6 s of slower frames.
- **Cards with 8 GB or less:** the game can slow to 10-20 fps for 2-5 s after a scene change, with single stops of up
  to about 2 s. **Use recommended settings** helps: in three test matches the stops added up to 12-14 s, against 22 s
  with the default settings (tested with an imitation of an 8 GB card).
- **Stutter** when a cutscene cuts to the next one, and when play starts.
- **Shadows** can look blocky in places.
- **Rare crashes:** inside the NVIDIA driver while compiling a shader on a fresh cache, while creating a Be a Pro
  player, and a silent exit right after the window opens.
- **Starting again right after closing** can fail with `could not reserve 13824 MB for guest direct memory`. Wait a
  few seconds and try again.
- **Frame generation** (experimental): input lag goes up a little, the HUD can smear in fast moves, and VSync is
  off from its first turn-on until you close the game. 3x, 4x and DLSS 5 together with frame generation had little testing.
- **A broken intro picture** now and then.
- **Unlimited frame rate:** the frame rate goes up and down with the scene (50-120 fps on the test PC). Use 60 if you
  want even frames.
- If your profile shows "Sign in required", press OK. Offline modes work; online play is ALPHA (Multiplayer tab, see
  [docs/online.md](docs/online.md)).
- The upstream known bugs (jersey cloth, some skin tones, facial hair, bright pixels, logos) are unchanged.

Hit a crash? Press **Make a report** in Faceoff's Log window and send the zip on [Discord](https://gg.puckpeak.com).

## How it works

| Part | What it does |
|---|---|
| `Faceoff.exe` | The launcher (pywebview): game folder, build picker, settings, auto-update, crash log |
| `builds/<build>/` | One emulator build each: `kyty_emulator.exe`, its `cfgGlobal.json` and assets |
| `_SaveData`, `_Trophies`, `_PipelineCache` | Saves, trophies and the shader cache, next to `Faceoff.exe`, shared by every build |
| `src/` (this repository) | The emulator source: KytyPS5 with the NHL 27 changes |
| `tools/nhl27/` | The start script and settings shipped in the zip |

The emulator runs with the Faceoff folder as its working folder, so whichever build you pick, it uses the same saves
and cache. `Play-NHL27.cmd` is a plain fallback that starts the build Faceoff last picked. Don't start
`kyty_emulator.exe` directly: it would run without the NHL 27 settings.

## What this project does not ship

No game files, eboot, firmware, keys or extracted EA assets are in this repository or in the release. You need your
own legally obtained copy of NHL 27.

## Credits

duy64 (KytyPS5-nhl and its NHL 27 fixes), nmzik, TheCruZ, Artyom Zabroda, superkeka, pengui07, pargi and the
[KytyPS5](https://github.com/KytyPS5/KytyPS5) authors, on top of the original [Kyty](https://github.com/InoriRus/Kyty).
hilals (the sparkle fix and packed game folders in v0.60.1), Luke-F-Harris (the replay crash fix in v0.70.0),
wololo-wololo (roster uploads in v0.70.0), Jetsku (the lead for small processors in v0.70.0) and Nawid3333 (KytyPS5: the fix
for AMD's shader compiler and the idea for full graphics cards in v0.70.0). AnyPS5 (boykopovar) was used as a reference only; no code
was copied from it.

Upscaling SDKs (binaries only, under their own licences; the texts are in `builds/rc16/licenses/` in the release zip):
Intel XeSS SDK 3.0.2 (XeSS Super Resolution, (c) Intel Corporation, `libxess.dll`) and the NVIDIA DLSS SDK 310.9.16
NGX library, (c) NVIDIA Corporation, linked into the emulator, with its `nvngx_dlss.dll`. DLSS needs a GeForce RTX
card and a recent NVIDIA driver.
Frame generation uses NVIDIA DLSS Frame Generation (`nvngx_dlssg.dll`, (c) NVIDIA Corporation, NVIDIA RTX SDK
licence) through the NVIDIA Streamline SDK 2.14.16 (`sl.*.dll`, MIT licence). It needs a GeForce RTX 40 or 50
series card. MFG Unlocker for RTX 20 and 30 is by dashdogy (MIT licence) and is not in the release zip.
DLSS 5 needs the file `nvngx_dlssnr.dll` ((c) NVIDIA Corporation). It is not in the release zip: Faceoff downloads it when you
turn DLSS 5 on, or you choose your own. The one that Faceoff downloads is a community build for all GeForce RTX cards, not
NVIDIA's original file. The emulator loads it through its own small forwarder
(`nvngx.dll_dlssnr.dll`, built from `src/dlss5Forwarder/`).
NVIDIA, GeForce RTX, DLSS, Intel and XeSS are trademarks of their owners; this project is not affiliated with or endorsed by them.

The changes, measurements and notes were made with an AI coding assistant (Claude) driving the builds, test runs and
log analysis; play testing is by hand. Each release's details are in [CHANGELOG.md](CHANGELOG.md).

## Disclaimer

Faceoff is an unofficial fan project by [Puck Peak](https://www.puckpeak.com). It is not affiliated with, endorsed by
or sponsored by Electronic Arts, EA SPORTS, Sony Interactive Entertainment, the NHL or the NHLPA. All trademarks
belong to their owners. Faceoff is free and nothing is sold; donations are voluntary and unlock nothing.

## License

The emulator is [GPL-2.0](LICENSE); bundled libraries' licences are in `licenses/` in the release zip. The source of
each release is tagged in this repository (the release page's "Source code" downloads); releases up to v0.10.1 also
attach it as `*-src.zip`.
