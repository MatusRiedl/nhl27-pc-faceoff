# Quick start

## 1. Install

1. Download the newest `Faceoff-v….zip` from the [release page](../../releases/latest).
2. Extract it anywhere you can write to, with at least 2 GB free. Not inside `Program Files`.
3. Start `Faceoff.exe`. If Windows SmartScreen warns, choose **More info**, then **Run anyway**. If Faceoff asks for
   Microsoft's WebView2 Runtime, install it and start Faceoff again.

**The Faceoff window stays black?** Wait: it closes and tries another way, up to 4 times, and remembers the one that
works. If none works, it offers to start NHL 27 without the window. Overlay programs (RivaTuner Statistics Server, MSI
Afterburner) are the usual cause. `update_log.txt` in the Faceoff folder names the part that failed.

**Coming from RC3, RC4 or RC5:** extract the zip into your old folder and let it overwrite. Faceoff moves the old
build into `builds/` on the first start, and your saves, shader cache and game folder stay. To keep saves from another
Kyty install, copy `_SaveData`, `_DownloadData` and `_Trophies` into the Faceoff folder.

## 2. Point it at the game

Press **Browse** on the Play tab and pick your NHL 27 folder, the one that holds `eboot.bin` (PPSA34063, game version
01.003.001). Faceoff shows the title and version with a check mark when it's right. If files are missing or have the
wrong size, Faceoff names them. Copy or unpack the game again: an incomplete folder closes the game after 15 seconds or
stops it while it loads.

## 3. Pick a build and settings

- **Emulator build:** the newest build is the default, and every update selects the new build. The dropdown also lists the
  builds already on your PC, so you can switch back.
- **Graphics tab:** 1440p windowed is the default. The upscaler is the game's own FSR 2 at Quality (it renders 67%
  of your resolution). DLSS (GeForce RTX cards) and XeSS (most cards) are the other choices. A lower resolution or a
  lower quality is faster. 4K Quality renders 2560×1440 and needs a strong card; Balanced or Performance is lighter.
- **Frame generation (experimental):** on a GeForce RTX 40 or 50 series card, pick DLSS, then turn on **Frame
  generation**. About twice as many frames reach the screen; input lag goes up a little. It needs
  Hardware-accelerated GPU scheduling on in Windows (Settings → Display → Graphics). **Generated frames** picks
  2x, 3x or 4x (3x and 4x need an RTX 50 series card).
- **DLSS 5 (experimental):** on any GeForce RTX card, turn on **DLSS 5**. Faceoff downloads the DLSS 5 file
  (276 MB) the first time; **Choose file…** takes your own `nvngx_dlssnr.dll` instead.
  It costs about 3 ms a frame and about 1.3 GB more RAM.
- **A card with 8 GB or less:** press **Use recommended settings** on the Graphics tab (1080p, DLSS or FSR Performance,
  1080p game output, frame generation off). Faceoff shows the changes first.
- **Ultrawide screen (21:9, 32:9):** **Aspect ratio → Ultrawide** draws a wider view. Menus stay 16:9 in the middle.
- **4:3 screen:** the picture keeps 16:9 with black bars. **Aspect ratio → Stretch** fills the screen instead.

## 4. Play

Plug in a controller first, then press **Play NHL 27**. To skip the window next time, turn on **Start the game right
away** on the Play tab (hold Shift while Faceoff starts to open the window). The first arena load stutters for 30 s or longer while
shaders compile; after that the shader cache is warm. Close the game window when you're done.

Keyboard: J = Cross, L = Circle, I = Triangle, K = Square, arrow keys = D-pad, WASD = left stick, Enter = Options,
Q / E = L1 / R1. To change any key or controller button, open Faceoff's **Controls** tab: click a box, then press
the key, mouse button or controller button you want.

## 5. Play online (ALPHA)

Play offline once first. Then make your online ID on the **Multiplayer** tab (or use your old ID file) and press
**Play NHL 27**. Main menu → **Online Versus** → **Play Online Versus**. Both players need the same Faceoff version and NHL 27
01.003.001. Keep your ID file and never share it. If you are paired but the match never starts, forward UDP 3659 on your
router. Details: `docs/online.md` in the source.

## If something goes wrong

- **The game won't start and a window names `MSVCP140.dll` or `VCRUNTIME140.dll`:** install the latest Microsoft
  Visual C++ Redistributable (x64).
- **The game closes in a long match, or Faceoff's This PC card says the memory room is short:** press **Fix it**
  there (it sets the paging file to "System managed"; then restart Windows) and close other large apps. A match needs about 28 GB of commit room.
- **Nothing happens on a CPU without AVX2:** the build needs AVX2 (Intel Haswell / AMD Zen or newer).
- **`could not reserve 13824 MB for guest direct memory`:** you started again too soon after closing. Wait a few
  seconds.
- **The game closes after about 15 seconds:** the game folder is likely incomplete. Look at the game card on the Play
  tab and at the end of the play log: it lists the last files that the game could not open.
- **A crash or any other problem:** press **Make a report** in the Log window and send the zip on
  [Discord](https://gg.puckpeak.com). It holds the logs, the settings, the PC data and the last Windows errors, without
  names and paths. Faceoff uploads nothing.
