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

## CrossCrease Roster Sharing

On NHL 27 update 01.003.001, go to **More → Roster Sharing → Share Your Files**.
The description keyboard allows 1,024 characters. The game checks the confirmation text
against a shorter limit and a narrow set of punctuation. Faceoff shows a plain preview
there. Reopen the keyboard to review the full draft before uploading.

Publishing or saving an edit sends the full description to the updated CrossCrease server.
The server's word filter still applies. Some symbols, including emoji, can end the game's
text conversion early. A question mark takes their place so the following words survive.

Press **F4** or click **Full description** in the bottom row to open the reader. Click **Close** or press F4 again to return. Use
**Left** and **Right** to change files. The reader starts with the first long description
on the page. After editing, refresh the list to see the new sidebar preview.

### Development log, 2027-01-01

The clickable F4 key sits after More Options on Download Community Files.
The first position was above the controls. At 1280 × 720, the footer icon centre
measured 689 and the last label ended at 537. The button scales from these
coordinates. Checked alignment at 1286 × 737, mouse opening, F4 closing, Triangle
and Back returning from options, then Back hiding the button on the hub.
The controller hook infers menu transitions from button presses. The game sends
no ContentShare request on Back. Other languages and safe-area settings are untested.

The standard keyboard now uses a native-size system font with FreeType light hinting,
the friends panel palette and an editor that scrolls to the caret. Ctrl+V enters text
through the external input queue. On a muted local 01.003.001 client, checked the
keyboard in roster search and editing, including a zoomed capture at 1280 × 720.

Only the roster editor has a larger host limit. Guest writes still stop at 511.
A raw 1,024-character list description moved the file options off screen.
The server now sends a compact description and a separate XTXT field. The reader
and editor share that page until the next list request or disconnect.
Checked a 1,024-character upload, a fresh launch, editing the last character,
and F4 navigation between two files. No live server test.

### Development log, 2026-12-31

On v0.72.1 the keyboard allowed 511 but the form refused 511 plain characters with
a 250 warning. An en dash alone in a year range cleared the field. Neither attempt
sent a publish request. Changing generic creation or keyboard validators in a test
build did not fix that form. The fix leaves game code and files alone.

`src/libs/rosterDescription.h` keeps the draft after the creator list request.
The keyboard returns a preview for the form. On publish or edit, only a matching
ContentShare request on the same connection gets the full text. The menu caches
the preview after edit, so the editor remembers the original until the list refreshes.
The first attempt forgot it immediately after sending and reopened only 249 characters.

Checked on Windows with a muted client, a separate local profile and a local
CrossCrease server. The 511-character upload matched the original description,
including the final marker, accented letters, smart punctuation and all printable
ASCII punctuation. The roster matched the saved file's payload. Both immediate
repeat edits and a fresh list showed the updated ending. Run `ime_dialog_tests`
for cancel, preview, edit, partial write and unrelated request checks.

## Friends and challenges

Press **F3** in the game for the friends panel, a slim column on the right. While it is open, the mouse and keyboard go to
the panel and not to the game; **Esc** goes back, **F3** closes it.

- **+** finds a player by online ID and sends a friend request. Requests show at the top of the list (Accept or ×).
- Friends show what they are doing: online, in Online Versus, searching (Casual or Competitive), in a match, in World of
  CHEL. Hover a friend for **Chat** and **VS**; right-click for more (message, challenge, remove, block).
- Chat: click a friend, type, Enter sends. Unread messages show as a count. During a match or in a CHEL party, the panel
  also has the match or party chat.
- **Challenge a friend.** NHL 27 has no way to invite one player into Online Versus. So **VS** sends a challenge
  (Casual or Competitive). When you click **Accept** on a friend's challenge, Faceoff takes you from the main menu to
  Online Versus team selection (it presses the buttons for you, about 15 seconds). Faceoff presses buttons only after
  your own Accept click, never because of a server reply. The friend who sent the challenge gets a notice to go to
  Online Versus. A key or pad press of yours stops the presses at once. Pick your team, choose the same game type and
  search: the server keeps you two for each other and nobody else, for ten minutes. To find the selected main menu tab,
  Faceoff first presses R1 four times (once around the tabs). If it does not find the tabs, it stops there and a notice
  tells you to go to Online Versus yourself. A small bar at the top of the screen reminds you of the challenge.
- New messages, requests and challenges show as small notices in the top right corner, also while the panel is closed;
  their buttons can be clicked.

**Friends in other NHL games.** The panel is the same friends panel that the online server's NHL 17 and NHL 20 games
use. Join its friends network to have one friends list for all of them: friends who play NHL 17 or NHL 20 show with the
game and the name they use there, and you can chat with them. **VS** shows only for friends in NHL 27 on the same game
version. Friends see where you are: Online Versus, World of CHEL, or an online match with the score, period and clock.

- **Join** (at the top of the panel; your NHL 27 friends stay below it) takes one click: a name (your NHL 27 name is
  suggested), no password. This PC then keeps your network ID.
- **Sign in** takes a one-time code made on a PC that is signed in, or your name and password if your ID has one.
- **Join with Discord / Sign in with Discord** opens Discord in your web browser. After you choose Authorize there, the
  panel signs you in. Only your Discord user id and name are read.
- **Your ID** (the person icon at the top of the panel) makes sign-in codes for your other PCs, connects Discord and adds
  a password. Until you do one of these or sign in on a second PC, your ID lives only on this PC.
- **Make website code** under **Your ID** lets you comment on [community rosters](https://crosscrease.com/nhl27/rosters/).
  Choose **Sign in to comment** on the website. Enter your WEB code within five minutes. It works once.
  Keep the code private and use **Hide website code** before sharing your screen.
- **Invite friends to your World of CHEL party.** In World of CHEL, a badge under the top menu says **F3 Invite friends to your
  party**, and each friend who can come has an **Invite** button. After Accept, your friend opens World of CHEL and is in your
  party, also in your Drop-In room.
- **Looking for a match** tells the other NHL 27 players that you want to play Online Versus now. **Play** answers a post.
- **Your ID** also has **Do not disturb**: nobody can invite you, you get a red dot, and players who try are told why. You can
  also take invites or messages from friends only.
- **NHL 27 players** at the top of the list shows how many players are online and opens the list of every NHL 27 player
  on the network, with **Add** on each.
- Names, passwords and codes go straight to the network's ID service over HTTPS, never through the game server. Your PC
  keeps the ID in a file in your Windows app data folder, shared with the server's launcher and its other games. It
  holds a secret for this PC, not your password. Faceoff links your NHL 27 account to it with a one-time ticket that
  works only for that account; a PC that already has an ID links on its own. Joining carries your NHL 27 friends over.

The panel needs an online server with the friends service. On other servers it says that the server has no friends
list. Requests are signed with your ID file's secret, which never leaves your PC.

For the developer of the Faceoff window: [crosscreasenet-launcher.md](crosscreasenet-launcher.md) says how the launcher joins
the same friends network.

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
- The friends panel starts only with online play. It talks to the friends network's ID service over HTTPS
  only to link an ID that this PC already has, and when you join or sign in in the panel.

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

Crash reports are separate, and are sent only when you turned them on: [crash-reports.md](crash-reports.md).
