<div align="center">

[![Faceoff: NHL 27 on your PC. DLSS 5, frame generation up to 4x (RTX 50), up to 4K, and an fps limit of 60, 120, 144 or off. Brought to you by PuckPeak.com](docs/hero.png)](../../releases/latest)

# 🏒 FACEOFF: NHL 27 on PC

### One free launcher: it sets up the emulator, starts NHL 27 and updates itself.

DLSS, XeSS and FSR 2 upscaling · DLSS 5 and frame generation (experimental) · mods · online play (ALPHA)<br>
*You need your own copy of NHL 27.*

[![Download Faceoff](https://img.shields.io/github/v/release/MatusRiedl/nhl27-pc-faceoff?style=for-the-badge&label=Download&labelColor=1f9d55&color=14532d&logo=github&logoColor=white)](../../releases/latest)
[![Downloads](https://img.shields.io/github/downloads/MatusRiedl/nhl27-pc-faceoff/total?style=for-the-badge&label=Downloads&labelColor=3b2a7a&color=7C4DFF)](../../releases)
[![Join the Puck Peak Discord](https://img.shields.io/badge/Discord-Join_Puck_Peak-5865F2?style=for-the-badge&logo=discord&logoColor=white)](https://gg.puckpeak.com)
[![Buy me a coffee](https://img.shields.io/badge/Ko--fi-Buy_me_a_coffee-FF5E5B?style=for-the-badge&logo=ko-fi&logoColor=white)](https://ko-fi.com/iksperial)

[Quick start](QUICKSTART.md) &nbsp;·&nbsp; [What's new](CHANGELOG.md) &nbsp;·&nbsp; [Play online](docs/online.md) &nbsp;·&nbsp; [Known issues](#known-issues)

</div>

## 🎬 See it in action

<div align="center">

[![Play the video: NHL 27 on PC with DLSS 5 and frame generation](https://i.ytimg.com/vi/e2d0sAg7Z9w/maxresdefault.jpg)](https://youtu.be/e2d0sAg7Z9w)

**[▶ Watch on YouTube: NHL 27 on PC with DLSS 5 and frame generation](https://youtu.be/e2d0sAg7Z9w)**

</div>

## 🚀 Get started

1. **Download** the newest `Faceoff-v….zip` from the [release page](../../releases/latest). Extract it to a folder that
   you can write to (not `Program Files`), with at least 2 GB free.
2. **Start `Faceoff.exe`.** Windows SmartScreen warns because the exe is not signed: choose **More info**, then **Run anyway**.
3. **Browse** to your NHL 27 folder, the one that holds `eboot.bin`.
4. **Press Play NHL 27.** The first start takes longer while the shaders compile, and the first arena load can stutter. **Rebuild shaders** on the Play page builds most of them first.
   This happens once, and again after a graphics driver update.

Controls, troubleshooting and updates from old versions: [QUICKSTART.md](QUICKSTART.md).

## ✨ What you get

<table>
<tr>
<td width="50%"><img src="docs/shot_graphics.png" alt="The Graphics tab: frame rate, upscaler, frame generation, and the This PC card"></td>
<td width="50%"><img src="docs/shot_controls.png" alt="The Controls tab with mouse buttons set as keys"></td>
</tr>
<tr>
<td align="center"><b>Graphics:</b> every setting on one page, and a card that checks your PC</td>
<td align="center"><b>Controls:</b> keyboard, mouse buttons and controller</td>
</tr>
<tr>
<td><img src="docs/shot_mods.png" alt="The Mods tab: Roster Editor by hilals, Live Editor by Friskky1, Savegame Editor by Bobic1983 and NHL 27 Manager by mayorgergich"></td>
<td><img src="docs/shot_rink.png" alt="A sample live game on the moving rink, with the score and the stats"></td>
</tr>
<tr>
<td align="center"><b>Mods:</b> community tools, one click to get and start</td>
<td align="center"><b>Live rink:</b> watch online games as they happen (sample game)</td>
</tr>
</table>

**Picture and speed**
- 🖥 **720p to 4K**, in a window or fullscreen. Ultrawide screens get a wider view. Stretch for 4:3 screens.
- ⏱ **Frame rate limit:** 60, 120, 144 or Unlimited in play. The real frame rate depends on your PC. Menus and replays can
  run at 60 too.
- 🔍 **Three upscalers:** NVIDIA DLSS, Intel XeSS and the game's own FSR 2, with quality presets and sharpening.
- 🧠 **DLSS 5** (experimental) on any GeForce RTX card. Use the file that Faceoff downloads, or your own.
- 🎞 **Frame generation** (experimental): 2x on RTX 40, up to 4x on RTX 50 (or on RTX 40 with MFG Unlocker, not tested).
- ⚡ **A quick start:** the game's first picture in about 8 seconds on our test PC.

**Easy to use**
- 🔄 **It updates itself.** Faceoff looks for a new release, installs it and restarts. Your saves stay.
- ✅ **It checks before you play:** game files, memory, graphics card and shader cache. **Use recommended settings** helps
  cards with 8 GB or less.
- 🧱 **Rebuild shaders:** one button builds the shaders before you play, for a smoother first game.
- ▶ **Start the game right away:** open Faceoff, and NHL 27 starts by itself (off by default).
- 📁 **Game folder tools:** set up from a zip, 7z or rar of your own game folder, or shrink the game files to save disk space.
- 🧾 **Make a report:** one click puts the logs into a zip for a bug report. Faceoff uploads nothing.

**Mods and online**
- 🧩 **Mods tab:** Roster Editor by hilals, Live Editor by Friskky1, Savegame Editor by Bobic1983, and NHL 27 Manager by mayorgergich. Faceoff gets them from their creators' own GitHub
  pages. Puck Peak does not check them.
- 🌐 **Online play (ALPHA)** through a community server, with live games on a moving rink. [How to play online](docs/online.md).
- 👥 **Friends panel (F3, ALPHA)** in online games: friend requests, chat and challenges to Online Versus.

> 🆕 **New in v0.73.3:** crash fixes from your reports: Franchise Mode with a coach without statistics, damaged graphics commands and empty entries.
> Faceoff asks you to rebuild the shaders once after this update. [All changes](CHANGELOG.md).

## 💻 What you need

| Part | What to have |
|---|---|
| **Game** | Your own dump of NHL 27: **PPSA34063**, tested with 01.003.001 |
| **Windows** | 10 or 11, 64-bit, with the latest Microsoft Visual C++ Redistributable (x64) |
| **Linux, macOS** | Experimental: a package with a start script, without the Faceoff app. Online play from the script is a test |
| **Processor** | With AVX2 (Intel Haswell, AMD Zen or newer). Without AVX2 the game does not start |
| **RAM** | 32 GB recommended, 16 GB at least (tight: close other large apps) |
| **Graphics card** | A current driver. About 8-9 GB of video memory at 1440p; with 8 GB or less, use 1080p |
| **Paging file** | Managed by Windows. A match needs about 28 GB of RAM and paging file together. **Fix it** on the Graphics tab sets this for you |
| **Frame generation** | GeForce RTX 40 or 50 (3x and 4x: RTX 50, or RTX 40 with MFG Unlocker), with hardware-accelerated GPU scheduling on in Windows |
| **DLSS 5** | Any GeForce RTX card. The file (276 MB) downloads the first time you turn it on |

Tested on a Ryzen 7 9800X3D, an RTX 5080 and 32 GB of RAM. We have not tried other graphics cards ourselves; 16 GB of RAM
and 8 GB of video memory were tested with an imitation. For frame generation on RTX 20 and 30, and for
3x and 4x on RTX 40, the Graphics tab offers **MFG Unlocker**, a community tool. We have no such card, so it is not tested.

## Known issues

The main ones are short heavy moments in some replays, stutter the first time a scene is shown, and slowdowns on cards with
8 GB or less.

<details>
<summary><b>Show all known issues</b></summary>

- **Short heavy moments** at a few points of a match, for example some goal replays: 1-6 s of slower frames.
- **Stutter** when a cutscene cuts to the next one, when play starts, and when your PC shows a scene for the first time.
- **Cards with 8 GB or less:** the game can slow to 10-20 fps for 2-5 s after a scene change, with single stops of up to
  about 2 s. **Use recommended settings** makes this shorter.
- **AMD cards:** glowing helmets and broken trails were reported on an RX 5700 XT. v0.70.0 has two changes for this, but we
  have no AMD card to check them. Please tell us what you see.
- **Frame generation:** input lag goes up a little, the HUD can smear in fast moves, and VSync is off from its first turn-on
  until you close the game. 3x, 4x and DLSS 5 together with frame generation had little testing.
- **Unlimited frame rate:** the frame rate goes up and down with the scene (50-120 fps on the test PC). Use 60 if you want
  even frames.
- **Rare crashes:** inside the NVIDIA driver while it compiles a shader on a fresh cache, while creating a Be a Pro player,
  and a silent exit right after the window opens.
- **Starting again right after closing** can fail with `could not reserve 13824 MB for guest direct memory`. Wait a few
  seconds and try again.
- **"Sign in required"** in your profile: press OK. Offline modes work.
- **Picture faults:** shadows can look blocky in places. The known faults of the KytyPS5 emulator (jersey cloth, some skin
  tones, facial hair, bright pixels, logos) are still there.

</details>

Hit a crash? Press **Make a report** in Faceoff's Log window and send the zip on [Discord](https://gg.puckpeak.com). Or turn on
**Send crash reports** in Faceoff, and crashes are reported for you. It is off until you say yes
([what a report has in it](docs/crash-reports.md)).

## 🏒 The Puck Peak family

| Game | App | |
|---|---|---|
| **NHL 27 PC** | Faceoff | You are here |
| **NHL 19 PC** | Overtime | [Open the page](https://github.com/MatusRiedl/nhl19-pc-online-overtime) |
| **NHL Legacy PC** | Blueline | [Open the page](https://github.com/MatusRiedl/nhl-legacy-pc-online-blueline) |

## How it works

NHL 27 runs on our build of [duy64/KytyPS5-nhl](https://github.com/duy64/KytyPS5-nhl), a fork of the KytyPS5 emulator, with
changes for speed, memory, stability and picture faults in this game.

<details>
<summary><b>What is in the folder</b></summary>

| Part | What it does |
|---|---|
| `Faceoff.exe` | The launcher (pywebview): game folder, build picker, settings, mods, updates, crash log |
| `builds/<build>/` | One emulator build each: `kyty_emulator.exe`, its `cfgGlobal.json` and assets. Old builds stay, so you can switch back |
| `_SaveData`, `_Trophies`, `_PipelineCache` | Saves, trophies and the shader cache, next to `Faceoff.exe`, shared by every build |
| `src/` (this repository) | The emulator source: KytyPS5 with the NHL 27 changes |
| `tools/nhl27/` | The start script and settings shipped in the zip |

The emulator runs with the Faceoff folder as its working folder, so whichever build you pick, it uses the same saves and
cache. `Play-NHL27.cmd` is a plain fallback that starts the build Faceoff last picked. Don't start `kyty_emulator.exe`
directly: it would run without the NHL 27 settings. Downloads are checked against their SHA-256.

</details>

## What this project does not ship

No game files, eboot, firmware, keys or extracted EA assets are in this repository or in the release. You need your own
legally obtained copy of NHL 27.

## Credits

duy64 (KytyPS5-nhl and its NHL 27 fixes), nmzik, TheCruZ, Artyom Zabroda, superkeka, pengui07, pargi and the
[KytyPS5](https://github.com/KytyPS5/KytyPS5) authors, on top of the original [Kyty](https://github.com/InoriRus/Kyty).

hilals (the sparkle fix and packed game folders in v0.60.1), Luke-F-Harris (the replay crash fix in v0.70.0),
wololo-wololo (roster uploads in v0.70.0), Jetsku (the lead for small processors in v0.70.0) and Nawid3333 (KytyPS5: the fix
for AMD's shader compiler in v0.70.0). In v0.70.2: wololo-wololo (the Franchise crash fix), ENT3R-CZ (joined depth steps),
Bobic1983 (Savegame Editor) and trigz514 (the settings of Simple ice). In v0.70.3: Bobic1983 (the sparks and crest fix, team names on the leader boards),
CebbyS (the menu jersey), wololo-wololo (crash reports) and ENT3R-CZ (the Depth Merge measurements).
In v0.71: BustaCarl - CrossCrease (seven crash and freeze fixes) and mayorgergich (Linux: DLSS, the memory checks and more).
In v0.72.1: BustaCarl - CrossCrease (all fixes of the version).
In v0.73.0: BustaCarl - CrossCrease (the friends panel, World of CHEL line-up, Discord and crash fixes), mayorgergich (several patch
files, online play on Linux and macOS, Music Manager and NHL 27 Manager) and Bobic1983 (the hair fix).
In v0.73.1: BustaCarl - CrossCrease (the keyboard, roster descriptions, chat times), Bobic1983 (the Franchise stats) and mayorgergich (NHL 27 Manager).
In v0.73.2: Bobic1983 (the rink glass over hair) and BustaCarl - CrossCrease (two crash fixes).
In v0.73.3: BustaCarl - CrossCrease (all fixes of the version).
Ideas and code for speed also come from alielmorsy's and Erlou93's yotei ports and TheCruZ's KytyPS5 work. AnyPS5 (boykopovar) was used as a reference only; no code was copied from it.

<details>
<summary><b>NVIDIA and Intel SDKs, DLSS 5 and trademarks</b></summary>

Upscaling SDKs (binaries only, under their own licences; the texts are in `builds/<build>/licenses/` in the release zip):
Intel XeSS SDK 3.0.2 (XeSS Super Resolution, (c) Intel Corporation, `libxess.dll`) and the NVIDIA DLSS SDK 310.9.16 NGX
library, (c) NVIDIA Corporation, linked into the emulator, with its `nvngx_dlss.dll`. DLSS needs a GeForce RTX card and a
recent NVIDIA driver.

Frame generation uses NVIDIA DLSS Frame Generation (`nvngx_dlssg.dll`, (c) NVIDIA Corporation, NVIDIA RTX SDK licence)
through the NVIDIA Streamline SDK 2.14.16 (`sl.*.dll`, MIT licence). It needs a GeForce RTX 40 or 50 series card. MFG
Unlocker for RTX 20 and 30 is by dashdogy (MIT licence) and is not in the release zip.

DLSS 5 needs the file `nvngx_dlssnr.dll` ((c) NVIDIA Corporation). It is not in the release zip: Faceoff downloads it when
you turn DLSS 5 on, or you choose your own. The one that Faceoff downloads is a community build for all GeForce RTX cards,
not NVIDIA's original file. The emulator loads it through its own small forwarder (`nvngx.dll_dlssnr.dll`, built from
`src/dlss5Forwarder/`).

NVIDIA, GeForce RTX, DLSS, Intel and XeSS are trademarks of their owners; this project is not affiliated with or endorsed
by them.

</details>

The changes, measurements and notes were made with an AI coding assistant (Claude) driving the builds, test runs and log
analysis; play testing is by hand. Each release's details are in [CHANGELOG.md](CHANGELOG.md).

## Disclaimer

Faceoff is an unofficial fan project by [Puck Peak](https://www.puckpeak.com). It is not affiliated with, endorsed by or
sponsored by Electronic Arts, EA SPORTS, Sony Interactive Entertainment, the NHL or the NHLPA. All trademarks belong to
their owners. Faceoff is free and nothing is sold; donations are voluntary and unlock nothing.

## NHL 27 in Discord

On Windows, Discord shows NHL 27 with its cover, a community badge and the time played while the game runs. Discord must run and
"Share your detected activities" must be on. No account name, opponent, score or file path is sent.

To turn it off, use **Show NHL 27 in Discord** on the Play tab. Without Faceoff: set the environment variable
`KYTY_NHL27_DISCORD` to `0`.

## License

The emulator is [GPL-2.0](LICENSE); bundled libraries' licences are in `licenses/` in the release zip. The source of each
release is tagged in this repository (the release page's "Source code" downloads); releases up to v0.10.1 also attach it as
`*-src.zip`.
