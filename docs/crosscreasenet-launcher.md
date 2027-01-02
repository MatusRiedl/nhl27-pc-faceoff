# CrossCreaseNet in the Faceoff launcher

CrossCreaseNet is the friends network of the CrossCrease games. A player has one **CrossCrease ID** for all of them. The F3
panel in the game already uses it. This page says what `Faceoff.exe` has to do so that the launcher uses it too.

The launcher code is not in this repository, so this pull request cannot change it. Everything it needs is in one file,
[`tools/nhl27/crosscreasenet.py`](../tools/nhl27/crosscreasenet.py): Python standard library only, Python 3.8 or newer.

## How it fits together

- **The ID file** is `%APPDATA%\CrossCrease\crosscrease-id.json`. Faceoff, the F3 panel, the CrossCrease launcher and the
  other games share this one file. Who signs in anywhere is signed in everywhere on that PC.
- **Linking needs no code in the launcher.** At the next online start, the F3 panel finds the ID file and links the NHL 27
  account on its own.
- **`crosscrease-identity.json` stays as it is.** It proves the NHL 27 online ID. The CrossCrease ID is a second, separate
  thing, and the two names may differ. Nothing changes in the session file or in how Faceoff starts the game.
- The launcher talks only to `https://net.crosscrease.com/v1`. It needs no server key.

## Step 1: join and sign in (needed)

### Sign-up: every new player joins CrossCreaseNet

Many new players do not know that they need an online name. They press **Play**, the game starts offline, and they think the
servers are down. So the first thing Faceoff asks for is a CrossCreaseNet sign-up. It gives the player the name for the game and
keeps them connected to their friends in every CrossCrease game.

1. **On the Play tab**, the first tab a player sees: a large box at the top, above the game folder, until the player has joined.
   - Title: **"Join CrossCreaseNet to play online"**. Below it: "One name for all CrossCrease games. See your friends, chat and
     get invites. No password needed."
   - A name field and the main button **Join**. Next to it **Continue with Discord**.
   - Smaller: **I already have a CrossCrease ID** (code, or name and password) and **I have an ID file** (an older NHL 27 name).
2. **When the player presses Play without an online ID**, show the same sign-up once more before the game starts, with a small
   **Play offline**. Also with "Start the game right away" switched on. Offline play must always stay possible.
3. **Always show the state next to the Play button**: "Online as *name*" or, in a warning color, "Offline: join to play online".
   A click on it opens the sign-up.

**One sign-up makes both IDs.** The game itself still needs the NHL 27 online ID (`crosscrease-identity.json`); a CrossCrease ID
alone does not let it go online. The player should not have to know that:

| On this PC | What Faceoff does |
|---|---|
| Neither ID | `join(name)` first (or Discord, or sign in). Then make the NHL 27 online ID as today, with `account.name`. Every CrossCrease name is also a valid online ID |
| CrossCrease ID only, for example from another game | No sign-up needed: offer **Play online as** `account.name`, one click, and make the online ID |
| Online ID only: everyone who plays online today | The box says **"Join CrossCreaseNet to stay connected"**, with the online ID filled in, so it is one click. **Not now** hides the box until the next Faceoff start. They can play online meanwhile |
| Both | No box |

- The CrossCrease name is taken: show the text of the error and ask for another name in the same field. An online ID that the
  player already has stays as it is; the two names may differ.
- The new online ID belongs to someone else in NHL 27: ask for another online name. The CrossCrease ID stays.
- CrossCreaseNet cannot be reached: make only the online ID, so that the player can play, and show the box again next time.

### The CrossCreaseNet card

Put `crosscreasenet.py` into the launcher and add a CrossCreaseNet card to the Multiplayer tab, at the top. It has the same
sign-up, and everything about the ID afterwards.

| State | Show | Call |
|---|---|---|
| `load()` is `None` | **Join**: a name field, filled with the NHL 27 online ID. No password | `join(name)` |
| | **Sign in**: a code from another PC, or name and password | `sign_in_code(code)`, `sign_in(name, password)` |
| | **Continue with Discord** | `Discord()`, see below |
| `load()` is an `Account` | "Signed in as *name*" | `account.name` |
| | **Make a sign-in code** for another PC | `account.make_code()` |
| | **Make website code** for crosscrease.com | `account.make_web_code()` |
| | **Add / change password**, **Connect Discord** | `account.set_password(new, old)`, `Discord(account)` |
| | **Sign out** | `account.sign_out()` |

```python
import crosscreasenet as net

account = net.load()                  # again each time the window comes to the front: a game may have signed in or out
try:
    account = net.join("PuckFan27")
except net.NetError as error:
    show(str(error))                  # already a text for the player, for example "That CrossCrease name is taken."
```

### Website sign-in on the Multiplayer tab

In the signed-in CrossCreaseNet card, put **Make website code** beside **Make a sign-in code**.
Label the existing action **Sign in on another PC** if there is room. The two codes are independent.
A player with only an NHL 27 online ID needs to join CrossCreaseNet first.

Use the same worker as the other account actions. Disable the website button until it finishes.
Call `grant = account.make_web_code()` once per click. Handle `NetError` on the card, including a
rate limit. Never retry automatically. On the UI thread, discard the result if the player left the
tab, signed out, or changed account while the request was running.

```python
# On completion and once a second while the code is visible
code, seconds = grant.display()
if code:
    minutes, seconds = divmod(seconds, 60)
    show_website_code(code, f"Expires in {minutes}:{seconds:02d}. Only enter this code on crosscrease.com.")
else:
    clear_website_code()  # clear the label, stop ticking and restore the button
```

The two display functions above are the launcher's UI hooks. Call `grant.hide()` and clear the label
on **Hide website code**, tab exit, sign-out or account change. Never log the code, save it, put it
in a URL or copy it automatically. Hiding only clears the display. The next website code replaces
the previous one. A code works once within five minutes.

To check the integration, open the [roster list](https://crosscrease.com/nhl27/rosters/), choose
**Sign in to comment** and enter the WEB code. Verify that the PC sign-in code still works on a
second test PC. In game, **F3 → person icon → Make website code** performs the same operation.
No game server change or separate CrossCrease launcher is needed.

Discord opens in the player's web browser:

```python
discord = net.Discord()               # net.Discord(account) connects Discord to the ID that is signed in
webbrowser.open(discord.url)
while not discord.poll():             # on a worker thread, for up to 10 minutes, with a Cancel button
    if discord.need_name:             # a new player: ask for a name, suggest discord.suggested
        discord.poll(name=ask_for_name(discord.suggested))
        break                         # on NetError (name taken): ask again
    time.sleep(2)
account = discord.account
```

Before **Sign out**, read `account.state()["self"]`. If `hasPassword` is false and `discord` is empty, warn the player: if no
other PC is signed in, the ID is lost.

## Step 2: friends in the launcher (our standard)

Two requests feed the whole friends list:

| Request | When | Gives |
|---|---|---|
| `account.state()` | Every 5 seconds while the list is visible, else every 15 | `friends`, `incoming`, `outgoing`, `others` (chats with players who are not friends), `challenges`, `looking`, `myPost`, `self` |
| `account.open_in_launcher("01.003.001")` | Every 15 seconds while Faceoff is open | Everyone else: `online`, `players`, the counts. It also shows this player to friends as "In the launcher" |
| `account.closed_launcher()` | When Faceoff closes | Ends "In the launcher" at once |

Give `open_in_launcher` the game's `contentVersion`. Leave it empty if there is no game folder yet.

What to show for a player:

- `status`: `offline` (with `lastSeen`), `launcher`, `online`, `versus`, `searching`, `match` or `chel`. While in a game also
  `game`, `gameName` (the name there), and `where.label` with score, period and clock.
- `dnd: true`: **a red dot and "Do not disturb"**, and no invite button. Otherwise the dot is green when online.
- `unread`: number of new messages.

Actions all go through `account.call(...)`:

| Action | Call |
|---|---|
| Find players | `call("search", query=text)` |
| Friend request, take back | `call("request", peer=id)`, `call("cancel_request", peer=id)` |
| Answer a request | `call("respond", peer=id, accept=True)` |
| Remove, block, unblock | `call("remove", peer=id)`, `call("block", peer=id)`, `call("unblock", peer=id)` |
| Open a chat | `state(peer=id, after=cursor)` every 2 seconds; start with `after=0`, then the `cursor` of the last answer |
| Show when a message was sent | `time` of each message (Unix seconds), in the local time zone: today only the time, then "Yesterday 21:40", then "28 Dec 21:40", as in the F3 panel |
| Send (240 characters) | `call("send", peer=id, text=text, nonce=secrets.token_hex(16))`; the same `nonce` when you try again |
| Look for a match | `call("look", game="nhl27", modes=[], version="01.003.001")`; `modes`: `casual`, `competitive`, empty for any. `call("look_stop")` |
| Play with someone who is looking | `call("answer", peer=id, mode="casual")` |
| Answer a challenge | `call("challenge_respond", id=challenge_id, accept=True)`, then tell the player to start the game and open Online Versus |
| Do not disturb | `call("invite_settings", dnd=True)` |
| Invites from players who are not friends | `call("invite_settings", open=False)` |
| Messages from players who are not friends | `call("chat_settings", open=False)` |

The current settings are in `state()["self"]`: `dnd`, `openInvites`, `openChat`. A **new** challenge can only be sent from
inside the game (F3).

Step 1 is enough for a first release. Step 2 can follow.

## Rules

1. **One ID file.** Do not keep a copy in the Faceoff folder or in `faceoff.json`. Use `load()` and the sign-in functions only.
2. **Delete the sign-in only on `error.signed_out`.** `crosscreasenet.py` then removes the file itself. Every other error
   (no Internet, a wrong PC clock, "try again later") keeps the player signed in. Just show the text.
3. **Keep the secret in Python.** Do not hand `account.secret` to the web page, and do not put requests, passwords or codes into
   a log. **Make a report** must never take `crosscrease-id.json` along.
4. **Names and messages are text from other players.** Show them with `textContent`, never with `innerHTML`.
5. **Call it on a worker thread.** A request can take 15 seconds.
6. **Ask everyone to join, but lock nobody out.** Joining is the normal way in. If a player says **Not now**, or the service is
   down, the game still starts, and a player with an online ID still plays online.
7. Call it **CrossCreaseNet** and the ID **CrossCrease ID**, as the F3 panel does.

## Check it

1. No ID file: **Join** in Faceoff, press **Play**, press F3. The panel shows the friends list and no "Join CrossCreaseNet".
2. Sign out in Faceoff: after the next start F3 offers **Join**. Join there, go back to Faceoff: it shows the same name.
3. Make a code in Faceoff and sign in with it on a second PC.
4. Turn on **Do not disturb** in Faceoff: a friend sees a red dot, and **VS** is refused with the reason.
5. Pull the network cable: Faceoff still opens, and the player is still signed in afterwards.
6. A fresh Faceoff folder and no CrossCrease ID: the Play tab shows the sign-up without a click. Type one name, **Join**, **Play**:
   the game is online, and F3 shows the friends list. **Play** without joining asks again, and **Play offline** works.
7. The same with only a CrossCrease ID on the PC, and with only an online ID: each needs one click.

For tests without the real service, `CROSSCREASE_ID_FILE` names another ID file, and `CROSSCREASE_ID_URL` another service on the
same PC (`http://127.0.0.1:8718/v1`). The service is open source: [CrossCrease/crosscrease-id](https://github.com/CrossCrease/crosscrease-id),
with every request in [docs/PROTOCOL.md](https://github.com/CrossCrease/crosscrease-id/blob/main/docs/PROTOCOL.md).

## Keeping the F3 panel current

All CrossCrease games move to a new panel version together. We open a pull request here each time that changes
`3rdparty/crosscreasenet`. Please take it as it is. A feature that NHL 27 does not have stays hidden in `crosscreaseSocial.cpp`.
