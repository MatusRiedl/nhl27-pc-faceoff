# What's new

Newest first. Download: [the release page](../../releases/latest).

## Unreleased

- 🛡️ **One more empty entry no longer ends the game:** a list of drawing passes (reports 454 and 499). The game leaves empty
  entries out when it goes through this list the first time and forgets it the second time; now they are left out both times. The log
  says so (NHL27EMPTYENTRY). `KYTY_NHL_EMPTY_ENTRY_GUARD=0` turns it off. By BustaCarl - CrossCrease.

## v0.73.3

With work by BustaCarl - CrossCrease.

- 🛠️ **Two more kinds of damaged graphics commands no longer end the game.** A command, or an entry in a table, for a
  register that does not exist is left out with a line in the log (NHL27SHDAMAGE). Until now the game closed (reports 480 and 497). Why they are damaged is
  still open. By BustaCarl - CrossCrease.
- 🏒 **Franchise Mode: simulating days no longer ends the game when a coach has no statistics yet.** The game copied a row that
  was not there (reports 491 and 492); it now gets an empty one. The fault is in the game itself. NHL 27 01.003.001 only.
  `KYTY_NHL_COACH_STATS_GUARD=0` turns it off. By BustaCarl - CrossCrease.
- 🛡️ **Three places where an empty entry ended the game are passed now:** a small logo without a picture (reports 444, 449 and
  463), the list of pictures for a view (report 205 and twelve more) and the release of an object that is already gone (451 and 459). The
  log says so (NHL27EMPTYENTRY). Why the entries are empty is still open, so a picture can be missing for a moment.
  `KYTY_NHL_EMPTY_ENTRY_GUARD=0` turns it off. By BustaCarl - CrossCrease.
- 📁 **The check of the game folder before the start finds more:** a missing `MemoryInit.ini`, and main files that are empty or
  locked by another program. And when the game divides by zero (reports 464 and 476), the log and the crash report now name the
  game files that failed. By BustaCarl - CrossCrease.
- 🎮 **Radeon RX 570, 580 and 590: two more tries when the driver refuses a shader** (report 246 and the same ones). The game gets
  the same shader with other instructions. **Not tested on such a card yet,** so it may still not start there; the log then
  shows which tries the driver refused (NHL27PIPEREFUSED). Other cards are not affected. By BustaCarl - CrossCrease.
- 🧱 **This version needs its shaders built again once.** Faceoff asks you after the update: click **Rebuild now**.

## v0.73.2

With work by Bobic1983 and BustaCarl - CrossCrease.

- 💇 **Optional: hair behind the rink glass gets the haze of the glass.** Without it, the soft edges of hair, beards and brows
  look sharp and dark there. Off by default: **Hair behind glass** on the Graphics tab, under Advanced, or `KYTY_HAIR_GLASS=1`.
  It takes 200 MB of video memory when the game renders at 1080p, 350 MB at 1440p and 790 MB at 4K. With less than 1 GB left it stays off.
  NHL 27 01.003.001 only. If you see flickering glass, turn it off and tell us. By Bobic1983.
- 🛠️ **The game no longer ends when one draw command arrives damaged** (a fatal error in `shader.cpp`). The damaged part is left
  out of the picture for that frame, and the log says so in an `NHL27SHDAMAGE` line. Why the command is damaged on some PCs
  is still open. By BustaCarl - CrossCrease.
- 🛡️ **The game no longer closes right after its first picture on PCs where Windows forces Control Flow Guard on**
  (error 0xc0000409 in ntdll.dll). Nothing changes on other PCs. By BustaCarl - CrossCrease.
- 🧱 **Rebuild shaders:** this version needs its shaders built again once. Faceoff asks you after the update, and one click does it:
  it builds the shaders for this version, then deletes the old ones. The button on the Play page (before: "Prepare shaders") does the same.

## v0.73.1

With work by BustaCarl - CrossCrease, Bobic1983 and mayorgergich.

- 📊 **Franchise Mode: two wrong stats are right now.** The player card before a game counted preseason and playoffs too; it now
  shows one part of the season, as in the menu. In the goalie list, a goalie who played for two teams in one season now has the right save percentage and
  goals-against average. Both faults are in the game itself. Only the display changes, not your save. NHL 27 01.003.001 only,
  and not in a start with online play. `KYTY_NHL_CARD_SEASON_STATS=0` and `KYTY_NHL_GOALIE_AVERAGES=0` turn them off. By Bobic1983.
- 🛠️ **Optional: the game's own player editor in Franchise Mode.** Most of it is grey there; `KYTY_NHL_FRANCHISE_PLAYER_EDITOR=1`
  unlocks it: names, looks, attributes, contract and more, with all heads of the game. Off by default, franchise saves only, NHL 27
  01.003.001 only, and not in a start with online play. **Edited players stay edited in your save, also when you turn it off
  again.** Not tested yet: the start of a new season after an edit. By Bobic1983.
- ⌨️ **A new on-screen keyboard** everywhere in the game: a larger text field that scrolls, a character count and Ctrl+V to paste.
  Other fields keep their own limits. By BustaCarl - CrossCrease.
- 📝 **Roster Sharing (online): descriptions of up to 1,024 characters.** Dashes, quotes and other punctuation no longer clear the
  text. **Full description** beside More Options, or F4, shows the whole text; Left and Right change the file. The game's own
  confirmation screen shows a short preview. It needs the matching update of the online server. By BustaCarl - CrossCrease.
- 🕒 **Friends panel (F3): every chat message shows when it was sent,** in your time zone. In the match and party chat the time
  shows after the next update of the online server. By BustaCarl - CrossCrease.
- 💬 **A website code to comment on community rosters:** F3, then the person icon, then **Make website code**, or **Website code** on
  the Multiplayer tab. It works once, for five minutes. By BustaCarl - CrossCrease.
- 🧩 **Mods tab: Music Manager is now part of NHL 27 Manager,** by mayorgergich, so its own card is gone. NHL 27 Manager takes over
  your settings the first time you open its Music mode.

## v0.73.0

With work by BustaCarl - CrossCrease, mayorgergich and Bobic1983.

- 👥 **Friends panel (F3): a new version.** Invite friends to your World of CHEL party, look for a match, turn on
  Do not disturb, and chat with players who are not your friends. Two buttons that could close the game are fixed.
  By BustaCarl - CrossCrease.
- 🏒 **World of CHEL: computer players no longer stand in a T-pose** in the line-up before a match. Windows and NHL 27
  01.003.001 only. `KYTY_NHL_CHEL_INTRO_PATCH=0` turns it off. By BustaCarl - CrossCrease.
- 💇 **Hair no longer breaks into blocks in close-ups,** for example in the Be a Pro draft interview. The limit of the hair
  shader (`KYTY_HAIR_LOOP_LIMIT`) is now 8192, before 1024. Found and measured by Bobic1983. In the rare scene changes where the
  game sends bad hair data, a frame can now take longer than in v0.72.1.
- 💬 **Discord shows NHL 27** with its cover, a community badge and the time played (Windows, when Discord runs). It sends no
  names, scores or file paths. Faceoff has a switch for it on the Play tab. By BustaCarl - CrossCrease.
- 🎵 **Two new tools on the Mods tab, both by mayorgergich:** **Music Manager** (your own music in the menus, at whistles and for
  goals) and **NHL 27 Manager** (Franchise, Be a Pro and rosters). One click gets them from their creator's own GitHub page. They
  are new, and their creator could not test them on a real Windows PC. Puck Peak does not check them.
- 🙋 **Joining the friends network is now on the Play tab:** one name gives you the online ID too. Playing offline needs no name,
  as before. The Multiplayer tab shows your ID and lets you sign in on a second PC.
- 🧩 **More than one `--game-patch` file at the same time,** for example online play and a music mod. Two files that change the same
  bytes are refused, with both names. By mayorgergich.
- 🐧 **Linux and macOS: online play from the start script** (`./play-nhl27.sh --online`, experimental). By mayorgergich. A full
  online match between Linux and Windows is not tested yet.

Crash fixes by BustaCarl - CrossCrease:

- 📂 **No crash reports any more when the game's files are missing.** The check of v0.72.1 did not run when
  `sce_sys/param.json` was missing too, as in most unfinished copies, and it took a folder with `layout.toc` only in
  `Patch` for complete. Now both end with the message that names the missing files. A damaged `param.json` gets a clear
  message too. And if a game still runs into missing main files, no report is sent: a Windows notification says what is
  missing. 22 of the last 88 crash reports came from such folders.
- 🔵 **Intel Arc cards: a crash at every full minute of play should be gone.** Every 60 seconds the emulator saves the
  driver's shader cache, and Intel's driver crashed while it handed that over (nine reports from an A580 and a B580). On
  Intel cards it is now saved only when you close the game. We could not test it on an Intel card.
  `KYTY_PIPELINE_CACHE_SAVE=1` brings the old way back.
- 🧩 **"unknown shader register" with register 0** no longer ends the game: that command lost its number, and it is left
  out (one report, at a change of scene). A short picture error is possible there.
- 🔎 **Crash reports say more.** Some crashes came without any place (`0xc0000409`, ten of the last 88 reports). The report
  now takes it from the emulator or from the Windows event log.
- 🧠 **A hint when the game reads damaged data.** The game checks its data while it loads and stops when it is broken. One PC
  sent 24 such reports, with another broken file almost every time. The notification now says what to do: copy the game again, and if that
  does not help, test the memory and update the BIOS, above all with a 13th or 14th gen Intel processor.

## v0.72.1

All fixes in this version are from BustaCarl - CrossCrease.

- 🚪 **The game no longer closes by itself a few seconds after the start, without any message.** On BustaCarl's PC it
  happened in 3 of 25 starts of v0.72.
  The emulator prepared the stack memory of its main thread in a way that left gaps, and Windows ended the game when
  another thread wrote into one. If something like this happens again, the crash report now names the place.
- 📂 **A clear message when the game folder is not complete.** If one of the game's main files is missing, the emulator now
  names it and tells you to copy the game folder again. Before, the game crashed or closed a few seconds after the start.
  More than 35 crash reports came from this. `KYTY_GAME_FILE_CHECK=0` turns the check off.
- 🔴 **AMD cards: another crash in the graphics driver should be gone.** One large shader crashed the driver of an
  RX 6750 XT again and again, and of an RX 6900 XT. It is now built without optimizations, as another one already was.
  Found through crash reports; we could not test it on those cards.
- 🟠 **When the graphics driver refuses a shader, the emulator tries again** in two other ways before it gives up, and then
  it says what happened instead of "Not implemented". An RX 580 refused one shader each time play started. We do not know
  yet why, so we cannot promise that the game now runs on that card.
- 🧩 **Two crashes in the middle of a game should be gone:** "unknown op", when a part of the game's graphics commands
  was empty, and one when the game had no room left for its commands. The emulator now leaves out those commands and goes
  on. Found through eight crash reports, five of them with v0.72. We do not know yet why it happens, so a short picture error is possible there.

## v0.72

- 🧱 **New button: "Prepare shaders"** (Play page, in the shader cache card). It builds the game's shaders before you play, so
  you do not have to play the game to build them. It takes about 1 minute on our PC (Ryzen 7 9800X3D, RTX 5080), and longer on
  slower ones. In the first 10-minute game of a new player we counted 10 stops of more than 0.05 seconds with the button and 45
  without it, and the longest stop went from 10 seconds to 0.3 (one game each). Arenas and modes that are not in our list can
  still build some shaders while you play. On AMD and Intel cards the button prepares only a part, and we could not test it there.
- 🖼️ **The start no longer hangs without a picture.** The emulator could set up its picture output twice at the start, and then
  the game waited for ever. In our tests 5 of 27 starts stopped that way; with the fix, 0 of 34.
- 🧷 **An old fault in the memory copies is fixed.** While the emulator copied memory for the graphics card, a change that the
  game made in the same moment could get lost.
- 💾 **Your shaders stay.** When you come from v0.71, nothing is built again.
- The speed in play is the same as in v0.71, and so are the short stops at scene changes. We tried three more speed changes, and
  took them out again because they brought nothing in real games.

## v0.71

- 🏎️ **A little faster.** On our PC (Ryzen 7 9800X3D, RTX 5080) the same scripted CPU game runs at 102 to 103 fps in play,
  against 94 to 99 fps with v0.70.3 (3 to 8 % more, two comparisons). Short stops at scene changes are not better yet.
- 🖥️ **Ultrawide screens.** Settings, Aspect ratio, "Ultrawide": on 21:9 and 32:9 screens the game draws a wider view and you
  see more of the ice. Nothing is stretched, and the menus keep their 16:9 shape in the middle.
- 🐧 **Linux and macOS packages (experimental).** They hold the emulator and a start script, without the Faceoff app
  and without online play. On Linux, mayorgergich played more than two hours on their own build of v0.70.3; their fixes are in
  this version, with **DLSS on Linux** (you add NVIDIA's file yourself, see the readme in the package). We have not played
  these packages ourselves, and nobody has tried a Mac yet. Please tell us what happens.
- ⚫ **The small black dots on faces in cut scenes are gone.** The game painted hair and beards sharp on top of faces that were
  out of focus.
- 🎬 **The rough first frame after a scene change is no longer shown.** `KYTY_NHL_CUT_HOLD=0` turns this off.
- 💾 **Graphics cards with little video memory:** important game buffers stay on the card when it is full, and cards up to
  7 GB use smaller memory blocks.
- ⏱️ **Fewer stops for new shaders:** more of them are built before they are needed.
- 🚀 **A crash 3 seconds after pressing Play, on a PC where NVIDIA's DLSS code fails at start, should be gone.** The
  emulator asked DLSS what it needs, and a crash inside that NVIDIA code ended the start every time. The game now starts
  with DLSS off for that session and the log says so. Found through crash reports from one PC; we could not test it on
  that PC.
- 🧩 **Another rare crash in the middle of a game ("unsupported queueEndOfPipeAction packet") should be gone.** The game
  asked to change a graphics command that was not there (empty memory), and the emulator ended the game. It now refuses
  that one request, as it already did for similar ones, and writes it to the log. Found through a crash report; we do
  not know yet why the command was empty, and whether the game runs on cleanly after it.
- 📁 **A clear message when the emulator cannot create its own folders.** The start ended with "Not implemented". It now
  says which folder could not be created, the usual reasons (write-protected folder, full disk, security software) and
  what to do. Found through a crash report.
- 🧩 **A rare crash in the middle of play ("Not implemented", seen in the Be A Pro Creation Zone) should be gone.** The
  game asked the graphics chip to wait for one of its registers, which the emulator does not have, and the emulator
  ended the game. It now skips that wait and writes it to the log. Found through a crash report; we could not make it
  happen ourselves, so the test used a made-up wait.
- 🧊 **Fewer long freezes the first time an area loads.** New compute shaders of one kind were all built one after
  another on the drawing thread, about a second each on some PCs, while the other processor cores did nothing. The picture
  stood still for 20 seconds and more, and the game's own watchdog then reported a hang. The compile workers now build
  them side by side. Found through crash reports. Shorter stops while shaders build can still happen.
- ⏳ **The window no longer says "Not responding" while the game starts.** Preparing the game's code and the shaders
  takes 15 to 80 seconds on some PCs, longer on a first start. The window did not answer Windows in that time, so Windows
  offered to close the game, and starts ended that way. The window now stays responsive, its title says what the start
  is doing and for how long, and closing it during the start ends the game at once. Found through crash reports.
- 🛑 **A slowdown to a few fps that ended with the game closing should be gone.** When one list of shader settings stayed
  damaged, the emulator waited for it in every frame and stopped the game after 256 times. It now waits once and skips the
  damaged entries from then on. What is drawn with them can look wrong. Found through a crash report. We do not know yet
  what damages the list.
- 📨 **Crash reports say more** about two crashes whose cause is still open: the damaged list above, and a missing entry in a
  list of the game's graphics code.

## v0.70.3

- 🛑 **AMD: a crash at the end of a match should be gone.** On RX 5000 and 6000 cards, AMD's shader compiler could crash on
  some very large shaders, and the game closed. An RX 6950 XT player found the cause and a fix, and we built it in. We have
  no AMD card, so we did not test it. Please tell us if it works. `KYTY_AMD_LARGE_PS_NO_OPT=0` turns it off.
- ✨ **Fewer white sparks, and a clean NHL crest** (by Bobic1983). `KYTY_MED3_NAN=0` turns this off.
- 🏒 **Team names on the leader boards** beside the rink are back for both teams (by Bobic1983).
  `KYTY_NHL_BOARD_TEAM_NAMES=0` turns this off.
- 👕 **The jersey in the main menu no longer shakes** (by CebbyS). One small point on the back can still jump.
  `KYTY_NHL_JERSEY_PADDING=0` turns this off.
- 📨 **Crash reports, only if you say yes** (by wololo-wololo). Faceoff asks once. If you say yes, a crash is reported to the
  team that runs the online server, and you do not have to send a log. **Send crash reports** on the Play tab changes your
  answer at any time. [What a report has in it](docs/crash-reports.md).
- 🔄 **The update check works on more PCs.** On some PCs it failed although the internet was fine. Faceoff now tries again
  with Windows' own certificate check. If your Faceoff could not update itself, download this version by hand once.
- ⚡ **A Depth Merge switch** (Graphics, Advanced, off by default). ENT3R-CZ measured about 10% more fps with it on an
  RTX 5090. Other PCs can gain less.
- 🧠 **Video memory taken by another program:** the emulator now keeps less in video memory when Windows gives the game less
  room, for fewer long drops (reported by trigz514). We did not test this on a card that is short of memory.
- 🚀 **A rare crash in the first seconds should be gone.** Something else, such as the graphics driver, could take memory that
  the emulator needs at the start, and the game closed. The emulator now tries again.
- The first start after this update takes longer, because the shaders are built again once.

## v0.70.2

- 🔤 **Missing letters in menus: one likely cause is fixed.** The game draws its letters into small sheets that exist
  only on the graphics card. When the video memory was full, the emulator threw some of these sheets away, and their
  letters were gone. The sheets now stay. In our test program, 40 of 120 sheets lost their letters before the fix, and
  none after it. We never saw the missing letters in the game on our own PC, so please tell us if you still see them.
  `KYTY_GC_KEEP_SMALL=0` turns this off.
- 🛑 **A crash in Franchise Mode and at the end of a match should be gone** (by wololo-wololo). The game stopped with
  `slotVector.h` in the log. A second stop, `depth target requires rediscovery`, is fixed too. Thanks to Bobic1983 for
  the report and the test.
- ⚡ **More frames in scenes with a large crowd.** The heaviest crowd scenes ran at 52 fps instead of 43 in our tests
  (RTX 5080, two games each). `KYTY_NATIVE_FP16=0` turns this off.
- 🐢 **Slow scenes at 5 fps are fixed.** After a scene change, the hair of the players could slow the game to 5 fps for up
  to 10 seconds. The same scene now runs at 22-46 fps.
- 🎞 **MFG Unlocker for RTX 40 cards too.** The Graphics tab now offers this free community tool by dashdogy on RTX 40
  cards, for 3x and 4x frame generation. We have no RTX 40 card, so please tell us if it works.
- 🧊 **Simple ice, for more fps.** A new switch on the Graphics tab (off by default). It turns off the reflections and the
  player shadows on the ice. trigz514 measured about 18% more fps in heavy moments with it, on an RX 9070 and an
  i5-10400F. Other PCs can gain less.
- 🧩 **Savegame Editor on the Mods tab** (by Bobic1983). It edits players, contracts, coaches, rookies and teams in your
  Franchise saves. It writes a new save folder and leaves your own save as it is. Keep a copy of your saves.
- 🧪 **For testers:** `KYTY_DEPTH_MERGE=1` joins some drawing steps to save time on the graphics card (by ENT3R-CZ). It is
  off by default.
- The first start after this update takes longer, because the shaders are built again once.

## v0.70.1

- 📋 **The lists on the Play tab open again.** With RivaTuner Statistics Server (MSI Afterburner) running, v0.70.0 opened
  the **Emulator build** list and the **game language** list without showing them. A click could then pick an old build or
  another language by accident. Faceoff now draws both lists inside its own window. The update selects the newest build
  again. Please check the game language once.
- The emulator is the same as in v0.70.0.

## v0.70.0

- 🖥 **A fix for the black Faceoff window.** On some PCs the Faceoff window stayed black and closed again and again. In
  the crash reports that we have, an overlay program (RivaTuner Statistics Server, which comes with MSI Afterburner)
  stopped the window's browser part. Faceoff can now draw its window in a second way that avoids this: in our test the
  old way stopped 2 times in 20 starts, the new way 0 times in 20. When a window does not draw, each new try uses
  another way, and Faceoff remembers the one that works. If nothing works, Faceoff offers to start NHL 27 without the
  window, and `update_log.txt` names the part that failed.
- ⚡ **More frames on small processors** (up to 8 threads). Parts of the emulator now wait for each other in a way that
  leaves more processor time for the game. In our test with 3 cores and 6 threads, a match ran at 60 fps instead of 48.
  Larger processors run as before. Thanks to Jetsku for the lead.
- 🎞 **Frame generation stays available.** After a cut or a goal scene it could turn itself off until the next start of the
  game. This happened in 7 of our 17 test games with frame generation. Now it goes on, or comes back by itself.
- 🖼 **A fix for DLSS, XeSS and frame generation dropping out for a whole scene.** In about 4 of 10 of our test games the
  upscaler and frame generation went off in some scenes, for up to 55 seconds. The emulator did not accept one of the
  game's pictures. We found one cause and fixed it. It did not happen in four 10-minute games after that. Please tell us if
  you still see it.
- 🧮 **One click for the paging file.** When Windows cannot give NHL 27 enough memory, **Fix it** (Graphics tab, Memory)
  lets Windows manage the paging file. Windows asks for permission, and then you restart the PC. **Put it back** brings
  your old setting back.
- 🔋 **Tips for this PC.** Faceoff now says when Windows saves power, when a laptop runs on its battery, and when the RAM
  runs well under its own speed.
- 🎞 **Frame generation on RTX 20 and 30, as a test.** The Graphics tab has a button for **MFG Unlocker**, a free
  community tool by dashdogy. Faceoff downloads it from the creator's GitHub page, checks the file, and uses it only in games
  with frame generation. One click removes it. We have no RTX 20 or 30 card, so we do not know if it works with NHL 27.
  Please tell us.
- 🧠 **Choose your own DLSS 5 file.** Until now Faceoff used only the file from our server and ignored every other one. On
  the Graphics tab, **Choose file…** now takes your own `nvngx_dlssnr.dll`, so you can use DLSS 5 when our server cannot
  be reached. One click goes back to Faceoff's file, and updates keep both. A file that you put next to the emulator is
  found too. We test only the file from our server. If your version does not start, **Last run** says why.
- ▶ **Start the game right away.** A new setting on the Play tab (off by default): Faceoff checks everything, looks for
  updates and then starts NHL 27 by itself. Hold Shift while Faceoff starts to open the window, or set
  `"auto_start"` to `false` under `settings` in `faceoff.json`.
- 🛑 **A rare crash in replays and cut-ins should be gone** (by Luke-F-Harris). The game sometimes asked for a picture
  size it did not have and stopped (`address=0x0000000000000007` in `play_log.txt`). It now gets another picture for that
  moment. The crash is rare, so more test games are needed to be sure: please tell us if you still see it.
  `KYTY_NHL_POOL_LOOKUP_FALLBACK=0` turns this off.
- 🔤 **A likely fix for broken letters in menus.** Some players see missing or wrong letters, for example in Franchise
  Overview. The emulator could miss a change at the edge of a letter sheet. We never saw the broken letters on our PC,
  but in our test matches the new check caught such a missed change twice, in other pictures. Please tell us if you still
  see broken letters. `KYTY_IMAGE_EDGE_HASH=0` turns this off.
- 🧩 **A Mods tab** with two community tools: **Roster Editor** by hilals and **Live Editor** by Friskky1. One click gets
  a tool from its creator's own GitHub page, updates it and starts it. The tools are not part of Faceoff and Puck Peak
  does not check them.
- 🖱 **Mouse buttons as keys.** On the Controls tab you can now set left, middle, right, back and forward.
- ☕ **Support the online servers.** The Multiplayer tab has a new button for tips. They go to the people who run the
  online servers. The button under the tabs is still for Faceoff.
- 📊 **What limits your frame rate.** After a game, **Last run** says what held the frame rate back: the graphics card, the
  processor, other programs or the frame rate setting. The overlay in the game (F2) shows it too.
- ↩ **Undo** for **Use recommended settings** and **Reset graphics**: one click brings your old graphics settings back.
- 🏒 **The app buttons at the top name the game:** NHL Legacy PC, NHL 19 PC and NHL 27 PC. Small windows show the names too.
- 🧊 **Stops do not come back after an interrupted start.** When the game was closed while it built its shaders, the next
  start threw the whole list away, and every scene had to build again during play. It now keeps the list and leaves out
  only what it was building at that moment.
- 🎨 **AMD cards:** two changes for graphics glitches. On RX 5000 and RX 6000 cards, the shaders now avoid a memory step
  that AMD's Windows driver can get wrong (by Nawid3333, KytyPS5), and one shader no longer uses another step of that
  kind. We have no AMD card, so we do not know if they change the glowing helmets and the broken trails. Please tell
  us. `KYTY_AMD_FENCES=0` turns the first one off.
- 📤 **Roster Sharing can upload your roster** (by wololo-wololo). The emulator sent only the first 16 KB of a roster. It
  needs an online server that supports it. Tested by the author, not by us.

Your shader cache stays, but the first start takes longer: this build makes the shaders of v0.60.1 again, once.

Thanks to Luke-F-Harris, wololo-wololo, Jetsku, Nawid3333, hilals, Friskky1 and dashdogy.

## v0.60.1

- 🚀 **The game starts faster.** From the start of the emulator to the game's first picture: about 17 s before, about
  8 s now (our test PC, 8 cores and 16 threads; a PC with fewer cores gains less). Three changes:
  - The shader cache is made ready while the game loads. Before, the game loaded after the shaders. The game still
    starts only when the shaders are ready.
  - The emulator's check of the game's code (620 000 functions) uses all CPU threads. Before, it used one thread and
    took 9-11 s; now it takes about 2.5 s alone and about 5 s beside the shader work.
  - Spare CPU threads help with the shaders during the start.

  If a start fails, these switches bring the old way back, one by one: `KYTY_SHADER_STARTUP_ASYNC=0`,
  `KYTY_PATCH_THREADS=1`, `KYTY_STARTUP_HELPERS=0`. The code check was compared with the one-thread result for all
  functions (`KYTY_DBG_PATCH_VERIFY=1`): no difference. Tested on an AMD CPU only.
- ✨ **A fix for white sparkles in cutscenes** (by hilals). Some players see small white dots that flicker in
  cutscenes. One lighting shader read shared memory before all its threads had written it; the emulator now makes
  the threads wait there (only in that one shader). We could not reproduce the dots on our PC, with the fix on or
  off, so we cannot confirm the result here. The fix costs no speed in our tests. `KYTY_DBG_LDS_BARRIER=0` turns it
  off.
- 📦 **Packed game folders work.** If your game folder has packed files (`ampr_zstd.index` and
  `ampr_zstd-000.pak`, `-001.pak` and so on), the emulator now reads them as they are: you do not have to unpack
  them. Files that are on the disk come first; the packed files are only read, never changed. `KYTY_PAK_OVERLAY=0`
  turns this off. Not tested on our PC (we have no packed folder).
- The first start after the update takes a little longer (about 1 s on our PC, more after a graphics driver
  update): the emulator has a new shader store, and it compiles the shaders of your last build at start.
- New log lines for start problems: `NHL27STARTTIME` (the time of each start step), `NHL27PATCH`, `NHL27WARMUPJOBS`.

Thanks to hilals for the sparkle fix and the packed folders.

## v0.60.0

- 🎮 **Frame generation: no lost card when it switches on.** On one player's PC the graphics card was lost (the game
  closed) when frame generation switched on at the first match. Frame generation no longer rebuilds the window's
  frame chain when it switches on or off: the chain gets the frame generation mode from the start. On the test PC:
  21 switch-ons at 4x, no error. The cause on that PC is not proven; please report it if it happens again.
- 🚀 **Faster start.** The shader warm-up at start-up now runs on several threads: about 5 s at a normal start, before
  about 12.5 s (test PC). After a graphics driver update, with frame generation: 19 s, before 87 s.
- ⚡ **Faster matches.** When the game reads data the graphics card has already finished, it no longer waits behind
  all the other card work: fewer short stops, most of all in replays and intros. Only on cards with more than 8 GB:
  on an imitation of an 8 GB card it gave no clear gain, so smaller cards keep the v0.55 way.
- 🧊 **Cards with 8 GB or less: fewer long waits.** When the card is full, the emulator copies images the card drew
  back to game memory before it frees them. That copy held the card for 0.2-0.5 s each time; now it runs in card
  memory. At a replay start, the copy-back of a big game buffer took 0.25-0.33 s; now 0.10-0.14 s. Tests with an
  imitation of a 6 GB and an 8 GB card: waits of 100 ms or more went from 17-43 a lap to 3-8 in most laps (18-25 in
  laps where the game used more card memory than the budget). Not tested on a real small card. A full 6 GB card can still stop at a replay start (a replay needs about 1.3 GB more card memory).
- 🔊 **Game volume.** Play tab → **Game volume**, 50-300 %. The game was very quiet on 2-channel devices (most
  headsets and speakers): the emulator now makes its own stereo mix of the game's 8 channels, about 13 dB louder than
  before, with a soft limit in place of hard clipping.
- 🌐 **Game language.** Play tab → **Game language**. **Auto** uses the Windows display language when the game has
  it (Czech, English, Finnish, French, German, Swedish), else US English. The menu text changes with it.
- 🖼️ **No stop at a big image read.** The emulator stopped with "failed to map reusable download buffer" when the
  game read back an image bigger than the 64 MiB download buffer. Such an image now gets a buffer of its own.
- 📡 **Live rinks work again, also while you play.** The website changed how it sends live games, and Faceoff follows
  it now. The live rinks and numbers on the Multiplayer tab no longer stop while the game runs (your own online match
  included). While the game runs, the rinks draw at about 30 frames a second.
- 🪟 **A blank window starts Faceoff again.** When Faceoff opens to a blank dark window (seen with RivaTuner
  Statistics Server, the MSI Afterburner overlay), it now closes and opens again by itself, up to 3 times. If it
  still fails, it tells you what to change in RTSS.
- 👥 **Friends panel (F3), ALPHA.** A slim panel on the right of the game: find players, friend requests, what your
  friends are doing, private chat with unread counts, and the match or party chat. In a chat, your messages sit on the
  right under "You" and theirs on the left under their name. Mouse and keyboard work; while it is open, the game gets
  no input. Notices for new messages, requests and challenges in the top right corner. Online play only.
- 🌐 **One friends list across NHL games, ALPHA.** The panel is the same one the online server's NHL 17 and NHL 20 games
  use. Join its friends network right in the panel (one click: a name, no password; or a sign-in code from another PC,
  or Discord in your web browser). Then friends who play NHL 17 or NHL 20 show up too, with the game they play, and you
  can chat with them. **NHL 27 players** at the top lists every NHL 27 player on the network, with **Add**. See
  [online](docs/online.md#friends-and-challenges).
- 📍 **Where your friends are.** Friends see that you are in Online Versus, World of CHEL, or an online match with the
  score, period and clock.
- ⚔️ **Challenge a friend to Online Versus, ALPHA.** VS on a friend sends a Casual or Competitive challenge. When you
  click Accept on a friend's challenge, Faceoff takes you from the main menu straight to Online Versus team selection (a
  key or pad press stops it); the friend who sent it gets a notice to go there. Pick a team, search that mode, and you
  are matched only with each other. VS shows only for friends in NHL 27 on the same game version.
- 🔤 **Sharper overlay text.** The overlays (the friends panel, notices, the performance overlay) now draw text with
  FreeType and light hinting, so small text stays crisp.
- 🔎 **Build info for the online server.** When online is on, Faceoff tells the online server which build it is
  (build name, release or commit, game version, Windows version, Wine version on Wine/Proton), after sign-in and then
  hourly, so problems can be matched to the build a player runs. See [online](docs/online.md#build-info).

## v0.55.1

- 📡 **Live games play smoothly, with the puck.** The live rinks on the Multiplayer tab used to move for a few seconds,
  then stop, then move again, and the puck was missing (Faceoff read the puck data in the wrong order). Now Faceoff
  asks for new positions twice a second and stays a little behind the live game, about 1.6 s on the test PC, so the
  players and the puck move without stops. In a 2-minute test on a real online game the rink stood still only when
  the game itself stood still.
- 🔍 **Game view.** Click a live rink to open a big view: the rink with a short puck trail, the score, period and
  clock, the goals with the time, and 8 team stats side by side (shots, hits, blocked shots, passing, faceoffs won,
  time on attack, penalty minutes, power plays). When the online server sends no stats yet, it says so. It fits the
  smallest Faceoff window.
- Same emulator build as v0.55.0: only Faceoff.exe and the texts change.

## v0.55.0

- 🎚️ **Frame rate setting.** Graphics tab → **Frame rate**: 60 (as before), 120, 144 or Unlimited, and **Menus at 60**
  (menus at 60 fps, before 30). The game keeps its own clock, so more frames do not make it run faster: the score clock
  counts the same game seconds per minute at 60 fps and unlocked. Without frame generation, Unlimited gave about
  80 fps in play on the test PC (RTX 5080, 16 threads; 50-120 by scene). On a 60 Hz screen the extra frames are dropped,
  not queued. Needs this build (older builds grey the choice out).
- 🧊 **No shader rebuild in play after an update.** Each new build used to compile its shaders again during the first
  match: about 1050 pipelines in play on the test PC, with stops. Now the first start copies the shader cache of the
  build before it and compiles it while the game loads: 0 pipelines built in play, no frame over 50 ms in that test.
  The first start takes about 6 s longer.
- ⚡ **Weaker PCs: steadier frames.** Test PC limited to 6 cores and an imitation of an 8 GB card, 60 fps cap, 2 runs
  each: the slowest 1 % of frames came 10 % faster and frames over 50 ms went from 9 to 0 (v0.55 source against the
  v0.50 source, built the same way). The thread that shows the frames now runs at a higher priority (an idea from
  HajDEO's NHL 24 PC port): on 6 cores the slowest 1 % of frames held 56-57 fps, before 50-53. Not tested on a real
  weak PC.
- ⚙️ **Less draw-thread work:** 6-13 % less CPU time a frame (four speed-ups from pengui07's fork; a memo that never
  hit is off). On the test PC this frees CPU time but does not raise the frame rate: the game's own threads set it there.
- 🏒 **Live rink for online matches (NHL 27 1.003.001).** In an online match Faceoff reads the puck, the skaters, the
  clock, goals and the team stats (score, shots, hits, blocked shots, passes, faceoffs, time on attack, penalty
  minutes, power plays) from the game and sends them to the online server twice a second, so the match can be watched
  live on the server's Matches page. Only game state is sent; nothing in offline play. (Pull request by wololo-wololo.)
- 📡 **Currently online on the Multiplayer tab.** Players online now, players so far, games and goals, and up to two
  live games on a moving rink seen from above (players, puck, clock, score, goals). Faceoff reads them from the online
  server's public page, only while the tab shows and no game runs; nothing about you is sent. The rink is tested with
  made-up positions only: no live game was on the server yet.

## v0.50.0

- 📁 **"The game closes after 15 seconds" has a name now.** On the test PC, a game folder with missing or cut-off files
  gives the same end as the reports from players. Faceoff checks the folder before you play and names each missing or
  wrong-size file. A folder with packed game files (`ampr_zstd.index`) gets a clear text too. Play stays possible. When
  the game ends itself, the log says so and lists the last files that it could not open. When you pick the folder
  around the game folder, Faceoff names the folder in it to pick.
- ⚡ **Weaker PCs.**
  - **Graphics tab → Use recommended settings:** settings for your card and its video memory, for example 1080p,
    DLSS or FSR Performance and frame generation off on an 8 GB card. Cards with more memory get them too when the last
    run in play was under 50 frames a second. Nothing changes until you press it.
  - **Output for 1080p screens:** the game draws its HUD and its last steps at 1080p, not at 4K. About 300 MB less
    video memory.
  - **Less data to the card:** memory pages that did not change are not sent again. In the test match 6 MB a frame go
    to the card for this, before 15 MB.
  - **Fewer full stops of the card:** about 200 small status values a frame no longer stop it. In the test match the
    card works about 10 % less for the same picture and the draw thread about 8 % less.
  - **Less video memory on every card:** a fixed table takes 64 MB now, before 768 MB. It grows when needed.
  - **Cards with 8 GB or less:** the emulator takes video memory in smaller pieces and keeps less of it in reserve, and
    there are fewer slow frames. Tested with an imitation of an 8 GB card on an RTX 5080, not on a real 8 GB card.
- 🎞️ **Smoother.**
  - **Rows of 50 ms frames on a busy PC:** the draw thread was tied to one logical processor. When another program used it,
    the game waited. The thread can use both logical processors of its core now. Shown on the test PC with a program that
    holds that processor; not yet checked on the PCs of the players who reported it. On a CPU with one thread per core
    (no SMT or Hyper-Threading) this changes nothing.
  - **A late frame is shown at once,** not one screen step later.
  - **Scene cuts:** old pictures and buffers are freed beside the draw thread (up to 15 ms a time).
  - **No more hitch every 5 minutes.** The GPU driver cache is saved in the background.
- ☀️ **NHL Ones is not white any more.** The outdoor rinks were far too bright: the game measures the brightness of the
  picture on the card, and the emulator never gave the result back to the game. Now it does.
- 🏒 **The full-screen player card after a goal** was black with colour blocks in some matches: an old clear value hid the
  picture. Fixed (thanks to the player who found the value).
- 🥅 **Crash while choosing equipment** (goalie equipment, Create Be A Pro, editing players) when you go through the items
  fast: the game let go of an item between two frames and stopped. Now the emulator waits for the next frame, and the game goes on. Tested with
  the game's own code outside the game; a test in the menus is still open.
- 🎛️ **Frame generation turns on again** (after a menu or a cutscene): the swapchain (the pictures that go to the screen) is
  not rebuilt any more. The rebuilds that stay (the first turn-on, a new window size) now wait for frame generation's
  own work too; before, they did not. One player lost the graphics card at such a moment (the cause is not proven). Tested
  in the game on an RTX 5080: about 50 turn-ons in a match, with and without a rebuild, and the card was not lost. Not
  tested on the player's card.
- 🧾 **When the graphics card is lost** (`ErrorDeviceLost`), the log now lists the last work of the card. Before, this part of
  the log was empty. Not seen on the test PC. If it happens to you, press **Make a report** and send the zip.
- 🧰 **"Make a report"** in the Log window: one zip with the logs, the settings, the PC data, the last Windows errors and
  the folder check. Names and paths are removed. Faceoff uploads nothing: you send the zip yourself.
- 📦 **Set up from archive:** pick a zip, 7z or rar of your own game folder (split parts too). Faceoff unpacks it, checks the
  size of every file and sets the game folder. A plain zip works without other programs; 7z and rar need 7-Zip. Console
  packages (.pkg) are encrypted: Faceoff cannot unpack them and says so.
- 🗜️ **Shrink game files:** Windows' own compression for the game folder (Fast or Smallest), with undo. The game reads the
  files as before, with a little more processor work. In a sample of the game files: about 65 % smaller (Fast). Each file
  is checked before and after. Needs an NTFS drive.
- 🖥️ **This PC card:** graphics driver, video memory and memory sticks, with a hint when the driver is old, when the PC has
  16 GB of RAM or less, when only one memory stick is in use, or when DLSS 5 is on with 8 GB of video memory or 16 GB of
  RAM.
- 🌐 **Multiplayer tab (ALPHA).** Online is back as a test through a community server. Sign-in with an existing ID is tested; making a new ID and full online matches are not.
  Make your online ID on that page, or take the ID file of an older folder with you: an old name works only with its own file.
  EA's servers are never contacted: if the online settings are missing or broken, the emulator refuses each name.
  Online needs NHL 27 01.003.001; with another version Play starts offline and says why. Guide: `docs/online.md` in the source.
  Thanks to wololo-wololo (pull request 4) for the online work and the guide.
- 🔄 **Updater:** a download that is cut off goes on by itself, and a first check that fails is repeated after a minute, not
  after half an hour. When a check fails, Faceoff shows it at the lower right and writes the reason into `update_log.txt`. The
  restart waits for "Set up from archive" and "Shrink game files". Two Faceoff windows do not disturb each other's update, a
  readme that is open in an editor does not stop it, and when Windows or antivirus refuses the new Faceoff, the old one stays.
- **Other fixes:** `Play-NHL27.cmd` reported a failure after every normal close (pull request 4); two open Faceoff windows no
  longer lose each other's settings; file and folder names that Windows cannot show in its code page (for example Cyrillic
  user names) no longer stop the game; the stop `unknown sh reg at 002bb: 0x0` is gone; a wrong mip level and a wrong layer
  in some textures are fixed, and some copies that were thrown away are done now (from upstream KytyPS5 and duy64's builds);
  a new speed profile (PGO).
- **Known:**
  - Frame generation adds little when the game itself runs under about 50 fps. Get the game to 60 first. It makes no extra
    frames while another window is in front of the game.
  - A new window size, minimizing or an HDR change still rebuilds the swapchain while frame generation is on. VSync is off from
    the first turn-on of frame generation until you close the game (before: only while it was on).
  - Short heavy moments at a few points of a match, for example some goal replays: 1-6 s of slower frames.
  - With 8 GB of video memory or less, the game can slow to 10-20 fps for 2-5 s after a scene change, with single
    stops of up to about 2 s. **Use recommended settings** helps: in three test matches the stops added up to 12-14 s
    and none was longer than 0.8 s. With the default settings: 22 s, the longest 1.3 s (32 s with 16 GB of RAM).
    Tested with an imitation of an 8 GB card, with FSR 2 and with DLSS.
  - A scene or a close-up that this PC shows for the first time can stop the game for some seconds while the driver builds
    its shaders. The next time it is smooth.
  - A dark second at some scene cuts (old). The broken intro picture of v0.40 was not seen in 97 test runs.
  - Faceoff can open to a blank dark window while RivaTuner Statistics Server runs (old).
- **Updating:** Faceoff 0.20.2, 0.30.0 and 0.40.0 update themselves to 0.50.0 and select v0.50.0. Saves stay. The first start of
  v0.50.0 builds the shaders again: the first arena load stutters for 30 s or longer, once.

## v0.40.0

- 🛠️ **The full-match GPU hang is fixed.** The emulator dropped some GPU work as a "depth metadata clear" when the
  game reused that memory for other data, for example the light data. That gave the dark "lights off" picture and,
  later, the GPU hang. Now it drops only a proven clear. On the test PC, 9 of 9 full matches played to the end
  (before the fix, 6 of 9 stopped).
- ✨ **DLSS 5 (experimental, off by default).** Graphics tab → **DLSS 5** → On: NVIDIA's neural rendering on the
  finished picture, with a strength slider. It runs on any NVIDIA GeForce RTX card. Faceoff downloads NVIDIA's
  DLSS 5 file (276 MB) the first time you turn it on; it is not in the zip. On an RTX 5080 at 1440p it costs about
  3 ms a frame and about 1.3 GB more RAM.
- 🎞️ **Frame generation 2x, 3x or 4x.** A new **Generated frames** row under Frame generation: 2x adds one
  generated frame per game frame, 4x adds three. 3x and 4x need an RTX 50 series card; RTX 40 cards get 2x. More
  generated frames add a little input lag. DLSS 5 and frame generation can now be on together.
- ⚡ **Fewer long stalls.** The emulator stops waiting for a GPU read that does not come back, a guard catches bad
  GPU work counts, and the game no longer resets your resolution scale at scene cuts, so DLSS does not rebuild
  there.
- 🧠 **Less memory.** About 5 GB less committed memory in a match. Graphics memory can now go to system RAM when
  the card is full, so a card with less video memory runs slower instead of failing (not tested on a real 6 or
  8 GB card).
- 🧊 **Freeze reports.** If the game freezes, the emulator writes a small report (`freeze_*.dmp`, a few MB) next
  to the play log. Leave a frozen game for about a minute before you close it, then send both files on Discord.
  The log also says when Windows ran out of memory.
- **Other fixes:** minimizing the game window no longer risks a crash (the picture pauses until you restore it)
  and a depth-image fix (both from upstream KytyPS5); Windows does not power-throttle the emulator; Intel CPUs: an
  AMD-only instruction (INSERTQ) the game uses is now emulated (tested on an AMD PC with the Intel path forced
  on); a new speed profile (PGO).
- **Faceoff 0.40.0:** a memory check (a **This PC** card, and a note on Play when Windows has too little memory
  room for a match; it does not block Play); the **Last run** line says what really ran, for example "frame
  generation on (4x)"; updater fixes.
- **What you need:** 16 GB of RAM is the minimum (tight, not tested here); 32 GB is recommended. About 8-9 GB of
  video memory at 1440p. Keep the paging file "System managed": a match needs about 28 GB of commit room (RAM
  plus paging file).
- **First start:** the new build compiles its shaders again once, so the first arena load stutters for 30 s or
  longer. Saves and the shader cache stay.
- **Known:**
  - Short heavy moments at a few fixed points of a match: 1-3 s of slower frames (about 20 fps).
  - A short hitch every 5 minutes when the emulator saves the GPU driver cache (as in v0.30.0; the fix comes in
    v0.41).
  - 3x and 4x frame generation, and DLSS 5 together with frame generation, are new and had little testing. If one
    misbehaves, turn it off and send the play log.
  - Now and then a broken intro picture (old).
  - Faceoff can open to a blank dark window while RivaTuner Statistics Server runs (old). Close it and start it
    again.
- **Updating:** Faceoff 0.30.0 and 0.20.2 update themselves to 0.40.0 and select v0.40.0. On v0.20.1 or older,
  click **Update** once.

## v0.30.0

- 🎞️ **DLSS frame generation (experimental).** On an NVIDIA GeForce RTX 40 or 50 series card, pick DLSS on the
  Graphics tab and turn on **Frame generation**. NVIDIA DLSS Frame Generation adds a generated frame between each
  two the game draws, so about twice as many frames reach the screen. It is off by default.
  - Input lag goes up a little and the HUD can smear in fast moves.
  - VSync can't be used while it is on (a Vulkan limit): the emulator presents in mailbox mode, or immediate.
  - It needs Hardware-accelerated GPU scheduling on in Windows (Settings → Display → Graphics) and a current
    NVIDIA driver.
  - To place the generated frames, the emulator reads the game's camera from its shader data. That costs a little
    CPU and runs only while frame generation is on.
  - If the files are missing or your card or driver can't run it, the game runs without it and the play log says
    why (`NHL27FG` lines). If the game won't start with it on, turn it off.
  - The NVIDIA Streamline files it needs ship in the build folder (`sl.*.dll`, `nvngx_dlssg.dll`).
- ⚡ **Less stutter while shaders compile** (the first start, or after a driver update).
  - A shader the frame on screen is waiting for is compiled before the backlog of stored ones.
  - Compute pipelines are built on the compile threads instead of in the middle of a frame.
  - Graphics pipelines the start-up prebuild had no time for are built in the background, and a draw takes the
    finished one.
  - CPUs with more than 8 cores use more compile threads (cores minus 2, up to 10). On 8 cores or fewer it stays 6.
- 🧵 **Thread pinning follows your CPU.** The GPU threads go on real cores that Windows reports, and E-cores are
  skipped. On an 8-core / 16-thread CPU nothing changes; 6-core CPUs, Intel hybrid (P+E) CPUs and CPUs without
  SMT get a better layout.
- 🔽 **The build picker is a dropdown.** It lists the newest build and the builds on your PC, newest first. A
  build you don't have shows a **Download** button. Every Faceoff update selects the new build; the old build
  folders stay, so you can switch back.
- 💛 **Buy me a coffee and Discord** now sit under the tabs, on every tab.
- **First start:** a new build compiles its shaders again once, so the first arena load stutters for 30 s or
  longer. Saves and the shader cache stay.
- **Known:**
  - This build was not given a fresh speed profile (PGO), so some frames may run a little slower than v0.20.1.
    If play feels slower after the update, pick v0.20.1 in the dropdown (it stays there when you updated from
    v0.20.x) and tell us on Discord.
  - Frame generation is new. If it misbehaves, turn it off and send the play log.
- **Updating:** Faceoff 0.20.2 updates itself to 0.30.0 and selects v0.30.0. On v0.20.1 or older, click
  **Update** once.

## v0.20.2

- 🔄 **Faceoff updates itself.** When a new release is on GitHub, Faceoff downloads it, installs the new emulator
  build, selects it and restarts, with no click. It checks at every start and every 30 minutes while it's open.
  - While the game is running it waits, and finishes after you close the game.
  - If Faceoff is in the background, it restarts when you click back into it, so no window pops up over something
    else.
  - A release that only changes Faceoff downloads just Faceoff.exe (about 20 MB), not the whole zip.
  - **Later** puts the update off until the next start. If an update fails 3 times, Faceoff stops trying on its own
    and shows the error with an **Update** button.
  - Saves and the shader cache are kept. Click the version number at the bottom right to check now.
- **Coming from v0.20.1 or older:** the old Faceoff shows this update when you start it (it asks GitHub at most
  every 6 hours, so restart it later if it doesn't show yet). Click **Update** once. Every update after this one is
  automatic.
- The emulator build is the same as v0.20.1.

## v0.20.1

- 🛠️ **DLSS no longer closes the game at start on some RTX cards.** Before the game reserved its memory, the DLSS
  start-up step let the NVIDIA driver place its own memory over an address the game needs, and the game closed right
  after the splash screen. The emulator now reserves the game's low memory first, so the driver goes elsewhere. If
  DLSS still closes the game on your card, please send the play log.
- 🖥️ **Ultrawide and 4:3 screens: no more stretching.** The game's 16:9 picture is now centred with black bars on a
  screen of another shape (21:9, 32:9, 4:3, 16:10). A window within about 9 % of 16:9 (a 1440p window that lost its
  title bar and taskbar height) is still filled edge to edge. Faceoff → Graphics → **Aspect ratio**: Keep 16:9 (the
  new default) or Stretch (the old look). Mouse and touch-pad positions follow the picture. This applies in windowed
  mode too: the window opens maximized, so on a 21:9 monitor it is 21:9 as well. Works with sharpening and with
  DLSS. `KYTY_PRESENT_STRETCH=1` brings the stretch back without Faceoff.
- 🎚️ **Resolution now changes what the game renders.**
  - Quality presets are a share of the resolution you pick. 1440p is unchanged. 1080p Quality now renders 1280×720
    (before, it rendered the same as 1440p), so lower resolutions really run lighter.
  - **4K Quality is now a real 4K Quality:** it renders 2560×1440 and the game upscales to 3840×2160. That's heavier
    than before (it rendered 1708×960), so expect lower fps and more video memory at 4K. In our test on an RTX 5080
    the GPU ran near its limit, play held about 59 fps, and the card's memory use peaked at about 11.4 GB (desktop
    included; measured in a 1440p window). If your card struggles, pick Balanced or Performance.
  - **Off** means "render at your resolution". The most the game renders is 2560×1440, and the caption says so.
  - The render-scale slider (Advanced) is now "% of your resolution". A custom scale you saved before converts once
    to the same render size.
  - The caption under Quality shows the real chain, e.g. "Renders 1280×720 · game upscales to 1920×1080 · shown at
    1920×1080".
- **Known:**
  - Some players see RC3 run faster than v0.20.0 with the same settings (about 60 against 48 fps at faceoffs). On
    our test PC the gap is under 1 fps at the default settings and up to 3 fps with the GPU at its limit, so the
    cause isn't found yet and v0.20.1 doesn't claim to fix it. If you see it, please send a play log from RC3 and one from v0.20.1 (Faceoff →
    Log), plus the Last session line.
  - Sharpening above 0 % costs more on v0.20.x than on RC3-RC7: below a 4K window the newer builds downscale the
    game's 4K picture and then sharpen it, where the older ones skipped sharpening. On a GPU that is already at its
    limit, set sharpening to 0 % to compare.
  - Rarely, play drops to a few fps for 10-30 s and then recovers. It is not new (v0.20.0 has it too). If you hit
    it, the play log helps.
- **Updating:** Faceoff updates itself to 0.20.1 and offers the new build (v0.20.1). Saves and the shader cache stay.

## v0.20.0

- ⚡ **Faster draw path.** The emulator's speed profile (PGO) had gone stale: v0.10.x threw it away on 41 of its
  hottest functions, which is most of why RC5 felt quicker. v0.20.0 is built with a fresh profile from a match and
  an Edit Player session.
- ⚡ **Lazy shared writes are back, at every frame rate** (`KYTY_LAZY_SHARED_WRITES=1`,
  `KYTY_LAZY_SHARED_WRITES_RATES=all` in `builds/rc8/cfgGlobal.json`). v0.10.1 turned them off for the Edit Player
  crash. The crash path is fixed now: a page the merge can't back is skipped instead of closing the emulator, and a
  GPU-written page goes to the CPU in one step. Tested for 18 minutes in Edit Player's equipment grid with no crash.
  In menus and editors it keeps about two CPU threads busy. If your PC struggles there, set
  `"KYTY_LAZY_SHARED_WRITES_RATES": "60"` (play only) or `"KYTY_LAZY_SHARED_WRITES": "0"` (the v0.10.1 behaviour).
- 🎬 **Fewer hitches after the puck drops.** The emulator now remembers which pipelines a session built and builds
  them at start-up next time. In our test matches this cut pipeline work after play start from 0.9-2.2 s to under
  0.1 s. The first session after updating builds the list, so it stutters as before; later sessions don't.
- 🖼️ **Graphics tab in Faceoff:** upscaler (Off, FSR 2, XeSS, DLSS), quality presets, a sharpening slider and an
  Advanced section.
  - **DLSS** (`nvngx_dlss.dll` is included) needs a GeForce RTX card and a recent driver. It upscales from the same
    render size as FSR 2 at the same preset, so expect a cleaner picture rather than more fps: in a 20-minute test
    match it ran every frame with no failures at about the same fps as FSR 2. With DLSS picked, start-up takes about
    0.2 s longer. If DLSS can't start, the game keeps its own FSR 2 and Faceoff's status line says so.
  - **XeSS** (`libxess.dll` is included) runs on most DX12 GPUs. Its quality label can read one step higher in the
    log than in Faceoff ("UltraQuality" for "Quality"), because the game's output target is smaller than the
    window. The image is right.
  - Sharpening below a 4K window now downscales first, then sharpens (RCAS).
- 📊 **Last session card in Faceoff** (Log view): average fps, 1% low, frames over 50 ms and play time from your last
  session, with a Copy button for Discord.
- 🎮 **Controls tab in Faceoff:** rebind the keyboard and the controller. Click a box, then press the key or the
  button; Escape cancels and × clears it. A key that is already taken swaps places, and the keys the emulator keeps
  for itself (Escape, F1, F2, F7, F8, F11) are refused. Reset puts the built-in layout back. Until you change
  something, Faceoff starts the game exactly as before.
- 🧭 **Faceoff's Play tab redone:** builds as tiles, larger settings, and the window scales up on big screens.
- **Fixes from KytyPS5**, each with its original author:
  - Read-only binds over CPU-clean pages skip the region lock (nmzik).
  - The detile scratch buffer is no longer zero-filled (nmzik).
  - `V_PERM_B32` is translated (nmzik).
  - Null textures reuse their lookups, image barriers stay inline, back-to-back barrier operations are dropped, and
    page protection changes run outside the tracking locks (petrmolek).
  - Upstream PRs 2193, 2224 and 2225 plus 22c02672 and 4f9d51dd: formatted reads cover the whole GPU-written image,
    shader buffers bind after the draw inputs that can join them, CP copies reach every image they overlap, the
    render area is bounded to the real image, and pages without images skip texture invalidation.
- **Stability:** an overlap the texture cache can't resolve now recreates the image instead of closing the emulator
  (the nhl24pc pattern).
- **Logs:** the `NHL27ENV` start-up line lists every switch in effect, so a log shows exactly what ran. Slow frames
  print `NHL27HITCHWHY`, which says where the time went.
- **Measured** (CPU vs CPU, first period of a match, same PC and same day, one run of v0.10.1 against two of v0.20.0): play 1% low 40.6 →
  48-50 fps, frames over 50 ms 2 → 7-9. Smoother on average, with a few more single long frames. Our test PC got
  slower after a restart halfway through testing; before it, v0.20 held a 1% low of 56 over 20-minute matches with
  0-2 frames over 50 ms.
- **Known:**
  - A few of our long test runs froze for good at a cutscene cut (a wait that never finished), on older v0.20 test
    builds as well. If it happens to you, send `play_log.txt`.
  - GPU hangs and stalls in our last test session. Of its nine test matches, three closed with a GPU hang
    (`masterSemaphore.cpp:159`): two with FSR 2, 20 s and 105 s into play, and one with DLSS, 55 s into play. Two
    more FSR 2 matches froze for 25-30 s and then carried on. The matches before that session were clean with
    FSR 2, DLSS and XeSS. The cause is not found. Our test PC was at its memory limit during these runs, which may
    be related: the emulator commits about 14 GB at start-up and 10-15 GB more in a match (RAM plus pagefile), so
    close other large apps before you play. If it happens to you, send `play_log.txt`.
  - Some GPU-written data can still reach the CPU late; it shows as rare wrong materials in a few scenes.
  - Faceoff can open with an empty window. On our test PC, RivaTuner Statistics Server (the overlay that comes
    with MSI Afterburner) crashed the window's browser part (WebView2) at start-up, about one start in six. Close
    Faceoff and start it again. Earlier Faceoff versions do the same.
- **Updating:**
  - From v0.10.x, Faceoff updates itself and the build.
  - From RC5, take `Faceoff.exe` out of the release zip once and put it over the old one.
  - Saves stay. The shader cache rebuilds once (the shader translation changed).

## v0.10.1

- 🩹 **Edit / Create Player no longer crashes** when you scroll through equipment. Thanks to the player who found it.
  The cause was `KYTY_LAZY_SHARED_WRITES`, a speed-up from duy64's tree that every build since RC3 had on: a CPU write
  next to memory the GPU had just written didn't wait for the GPU. It is now `"0"` in `builds/rc7/cfgGlobal.json`.
  (Removing the line is not enough: the emulator turns it on when the line is missing.)
- Same emulator as v0.10.0 otherwise. Faceoff 0.10.1 picks the new build and now checks the renamed repository
  for updates.
- **From v0.10.0:** Faceoff updates itself and the build. **From RC5:** Faceoff offers the new build; take
  `Faceoff.exe` from the release once by hand. Saves and shader cache stay.
- On an older build, set `"KYTY_LAZY_SHARED_WRITES": "0"` in that build's `cfgGlobal.json` to get the same fix.

## v0.10.0

The project is now called **Faceoff**, and releases are numbered from v0.10.0 (this one is the former RC6).

- **Smoother play.** Memory faults are handled in larger batches, unmapped GPU-written memory is dropped instead of
  copied back, and the page-tracking locks give up the CPU instead of spinning. Played with a controller before
  release; not yet measured against RC5 on the same match.
- **Fixes from KytyPS5**, each with its original author: texture views past the last mip end cleanly instead of
  closing the emulator, a depth image keeps its own stencil record, and freed memory is unmapped from the GPU one run
  at a time (nmzik); a depth target keeps its HTile clear state (TheCruZ).
- **Settings on by default** (in `builds/rc6/cfgGlobal.json`, remove a line to turn one off): `KYTY_FAULT_COALESCE_PAGES`,
  `KYTY_UNMAP_DISCARD`, `KYTY_STENCIL_OWN_PLANE`, `KYTY_HTILE_OWNER`, `KYTY_SPIN_YIELD`.
- **Diagnostics**, only with `KYTY_PERF_STATS=1`: draw-preparation timing (`NHL27DRAWPROF`, duy64), read-fault
  breakdown (`NHL27RDSPLIT`).
- **New Faceoff look**, shared with the other Puck Peak apps: app dock at the top left, Play at the top right, check
  marks for game, emulator and shader cache, and a status bar with download progress.
- **Updating from RC5:** the auto-update installs the new emulator build and keeps your saves and shader cache. The
  launcher itself is now numbered 0.10.0, which RC5's launcher reads as older, so take `Faceoff.exe` from the zip once
  by hand.

Known: shadows can look blocky in places (seen in earlier builds too), and a cut from one cutscene to the next can
stutter.

## RC5

- **Built on RC3 again.** Testers found RC4 slower than RC3, with the overlay's texture transfers far higher. Two of
  RC4's on-ice fixes re-upload whole textures much more often than needed. RC5 starts from RC3 and leaves them out.
  RC4 stays available in Faceoff for anyone who prefers its glitch fixes.
- **Newer fixes from KytyPS5 and duy64**, each with its original author:
  - four texture fixes by nmzik (cube textures, views past the last mip, storage-texture LOD, depth textures with
    metadata);
  - a faster internal lock (Artyom Zabroda) and fewer repeated GPU interrupts (superkeka);
  - a shader math fix by duy64 (clamped reciprocal), for stability.
- **Long-session crash fix.** When the GPU runs out of dedicated buffer allocations the game keeps running and the log
  says `Buffer: dedicated allocations exhausted`.
- **Better crash reports.** `play_log.txt` now names your GPU and driver, the shader being compiled, and the window
  setup steps.
- **Faceoff 1.2.0:**
  - **Pick your build:** RC3, RC4 or RC5 on the Play tab. A build you don't have is downloaded from GitHub when you
    pick it, and checked against its known SHA-256.
  - **Auto-update:** Faceoff looks for a new release when it starts and offers to update. Saves, shader cache and
    settings stay where they are.
  - All builds share one set of saves (`_SaveData`, `_DownloadData`, `_Trophies`) and one shader cache folder.
  - The trophy pop-up setting now works.
  - After the game closes or crashes, **Open log folder** shows `play_log.txt` in Explorer for your bug report.
  - 1440p is the default resolution.
- The RC5 speed-ups were played at 1440p before release; the multi-draw change and the out-of-video-memory recovery
  have only passed build checks: see `TESTING.md`.

## RC3

- **Be a Pro crash fixed.** Opening Weekly Growth or Traits crashed the game (`DEVICE_LOST`). 5 of 5 opens crashed
  before the fix, 0 of 13 after it. Cause: a depth target reused at the same address with a wider width kept the
  old, narrower image. It was not an NVIDIA driver bug.
- **Be a Pro images fixed.** The hub headline picture and the player, agent, coach and GM portraits came out as
  coloured noise. The game reads those pictures from memory right after the GPU draws them, and the emulator now
  copies them back in time.

## RC2: changes since duy64 a917829

- Pacing: the game's own flip rate at a 60 Hz vblank is the default, so menus and cut-scenes run at 30 fps and play at
  60 fps. `KYTY_FORCE_FLIP_RATE=0` with `KYTY_MENU_VBLANK_HZ=240` / `KYTY_PLAY_VBLANK_HZ=240` brings back the old
  behaviour.
- At the 30 Hz flip rate, a frame that misses its vblank shows on the next vblank (50 ms) instead of the next even one
  (66 ms). `KYTY_LATE_FLIP=0` restores the old behaviour.
- Built with PGO and AVX2 (clang-cl 19.1.5 from VS 2022 Build Tools). Build line: `tools/pgo/README.md`.
- Frame-pacing log lines: `NHL27FRAMETIME` every 5 s, `NHL27HITCH` for each frame from 40 ms.
- `cfgGlobal.json`: `KYTY_PERF_STATS` is `0`. `KYTY_READBACK_STILLS=0` turns the Be a Pro image fix off.
- Text and overlay keys in the scripted input file, used for automated tests.
- `tools/nhl27`: the start script and settings shipped in this folder.

### Measured on RC2

Ryzen 7 9800X3D, RTX 5080, scripted 15-minute CPU vs CPU Play Now match.

| | a917829 defaults (1 run) | pacing fix (2 runs) | pacing fix + PGO/AVX2 (3 runs) |
|---|---|---|---|
| Play fps (median / p10) | 67 / 54 (uncapped) | 60 / 59-60 | 60 / 60 |
| Play mean 1% low (fps) | - | 44.9-46.9 | 48.7-49.8 |
| Play 5 s windows with no missed frame | - | 58-71% | 75-87% |
| Play frames over 50 ms (15 min) | - | 28-31 | 9-23 |
| Menus / 30 Hz scenes fps (median / p10) | 40 / - (uncapped) | 30 / 29 | 30 / 28 |

These numbers are from RC2. The RC3 fixes were not measured separately. On the RC3 code, a 55-minute Be a Pro run (two
games) had no crash, with play at a median of 60 fps and a 1% low of 52.

