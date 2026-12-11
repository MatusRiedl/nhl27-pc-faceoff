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

## Friends and challenges

Press **F3** in the game for the friends panel, a slim column on the right. While it is open, the mouse and keyboard go to
the panel and not to the game; **Esc** goes back, **F3** closes it.

- **+** finds a player by online ID and sends a friend request. Requests show at the top of the list (Accept or ×).
- Friends show what they are doing: online, in Online Versus, searching (Casual or Competitive), in a match, in World of
  CHEL. Hover a friend for **Chat** and **VS**; right-click for more (message, challenge, remove, block).
- Chat: click a friend, type, Enter sends. Unread messages show as a count. During a match or in a CHEL party, the panel
  also has the match or party chat.
- **Challenge a friend.** NHL 27 has no way to invite one player into Online Versus. So **VS** sends a challenge
  (Casual or Competitive). When your friend accepts, Faceoff takes both of you from the main menu to Online Versus team
  selection (it presses the buttons for you, about 15 seconds; keep your hands off the controller meanwhile). Pick your
  team, choose the same game type and search: the server keeps you two for each other and nobody else, for ten minutes.
  If you are not in the main menu (or in another mode), Faceoff presses nothing and a notice tells you to go there
  yourself. A small bar at the top of the screen reminds you of the challenge.
- New messages, requests and challenges show as small notices in the top right corner, also while the panel is closed;
  their buttons can be clicked.

**Friends in other CrossCrease games: join CrossCreaseNet to chat across every CrossCrease NHL game.** With a
CrossCrease ID you chat with your friends whether they play NHL 27, NHL 17 or NHL 20, all from the same F3 panel. The
panel is CrossCreaseNet, the friends panel every CrossCrease game uses. Without a CrossCrease ID, the panel shows **Join CrossCreaseNet** at the top (your NHL 27
friends stay below it). **Join** takes one click: a CrossCrease name (your NHL 27 name is suggested), no password; this PC
then keeps your ID. **Sign in** takes a one-time code made on a PC that is signed in, or your name and password if your ID
has one. **Join with Discord / Sign in with Discord** opens Discord in your web browser; after you choose Authorize there, the
panel signs you in (a new Discord player chooses a CrossCrease name). CrossCrease only reads your Discord user id and name.
**Your ID** (the person icon at the top of the panel) makes sign-in codes for your other PCs, connects Discord and adds a
password; until you do one of these or sign in on a second PC, your ID lives only on this PC. Names, passwords and codes go straight to the CrossCrease ID
service over HTTPS, never through the game server. Your PC then keeps the ID in `%APPDATA%\CrossCrease\crosscrease-id.json`
(shared with the launcher and every CrossCrease game; it holds a secret for this PC, not your password), and Faceoff links
your NHL 27 account to it with a one-time ticket that works only for that account. A PC that already has an ID
links on its own. Joining carries your NHL 27 friends over: each one who has also joined becomes a CrossCreaseNet
friend. Then your friends list is the same in every game: friends playing NHL 17 or NHL 20 show with the game and the name they use there, and you can chat with them. VS
shows only for friends in NHL 27 on the same game version. Friends see where you are: Online Versus, World of CHEL, or
an online match with the score, period and clock.

The panel needs a CrossCrease server with the friends service. On other servers it says that the server has no friends
list. Requests are signed with your ID file's secret, which never leaves your PC.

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
