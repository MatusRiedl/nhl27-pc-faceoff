# CrossCrease development log

## 2027-01-02 — Website codes for roster comments

The signed PC issues a five-minute website code directly from the shared F3 panel or the Python
client. PC sign-in still uses its own ten-minute code. The Multiplayer tab itself is maintained
outside this repository. Its button and display callbacks are described in the launcher guide.

Checked the panel and social host with Faceoff's Windows Clang 19 build flags. Exercised the real
panel in a standalone SDL test window with disposable local ID and NHL 27 services. A website code
worked once, the PC code survived, and closing the panel discarded a delayed reply. Checked expiry,
malformed replies and throttling. All eight Python client tests passed. No live account was used.
The packaged game and the private Faceoff launcher UI still need testing.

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

## 2027-01-01 — Missing card during RC21 testing

The running emulator matched the full SHA-256 from the installed RC21
v0.72.1 build manifest and lacked the NHL 27 application ID. Discord Desktop
had a live IPC endpoint. A temporary publisher scoped to this process and
its start time received SET_ACTIVITY acknowledgement with both artwork
fields. This does not persist across launches. Check the actual emulator
hash first, since the Faceoff launcher version does not identify its build.
## 2027-01-01 — Faceoff v0.72.1 integration

Upstream 180e011d now loads the game on either the guest or window thread.
GameStart carries the package title ID to the guest thread. Both load paths
start the Discord worker just before RuntimeLinker::Execute. Shader-only
preparation exits without reaching that call.

Rebuilt the Windows Release emulator and verified the application ID, badge
URL, details and opt-out variable in the linked executable. Repeated the
isolated IPC fixture with the same worker source and a test pipe prefix.
Both connections, elapsed time continuity, ping and shutdown passed.
The live desktop check above used the earlier build, not this revision.
