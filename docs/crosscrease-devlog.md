# CrossCrease development log

## 2026-12-30 — NHL 27 Discord presence

Base Faceoff v0.70.2 (b1aeca36). The Windows emulator starts a worker after
ELF loading and shader startup, immediately before guest execution in
src/emulator.cpp. The package param.json and runtime both identified PPSA34063
(local content version 01.003.001). The IPC handle closes on worker shutdown or
process exit, including the emulator's quick-exit path. No watcher is installed.

Built the Release kyty_emulator target with clang-cl 19, AVX2, DLSS, DLSSG,
XeSS, KYTY_BUILD_LAUNCHER=OFF and FFMPEG_PREBUILT_DIR for pinned 9ac4cfd195f1.
The local fixture used an isolated pipe prefix and checked title filtering,
opt-out, PID, application ID, assets, ping, disconnect, reconnect with stable
timestamp and cancellation during an idle read. For a live check, launch the
built emulator directly with the game directory, SDL dummy audio and controller
volume zero. Discord acknowledged SET_ACTIVITY with cover=1 and badge=1.
The owner confirmed the rendered card on direct launch and again through
Faceoff 0.70.3. An isolated launcher copy initially updated to stock RC18.
After selecting the local discord build in its own faceoff.json and restarting,
Play launched the verified custom executable. Its log confirmed PPSA34063
and Discord accepted both images. Stock RC18 and the separate CrossCrease
adapter were not tested for this change.
