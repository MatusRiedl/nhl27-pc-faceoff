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

### Ask for the online name where nobody can miss it

Many new players do not know that they need an online name. They press **Play**, the game starts offline, and they think the
servers are down. So do not leave this on the Multiplayer tab only:

1. **On the Play tab**, the first tab a player sees: as long as there is no NHL 27 online ID, show a large box at the top,
   above the game folder, with the name field in it. For example: **"Choose your online name to play online"**, a name field,
   the button **Go online**, and smaller **I have an ID file** and **Sign in to CrossCreaseNet**.
2. **When the player presses Play without an online ID**, ask once more before the game starts: **Choose a name** (the main
   button) or **Play offline**. Also with "Start the game right away" switched on. Offline play must always stay possible;
   a "Do not ask again" is fine, but the box on the Play tab stays.
3. **Always show the state next to the Play button**: "Online as *name*" or, in a warning color, "Offline: no online name".
   A click on it opens the name field.

One name field is enough for both IDs: make the NHL 27 online ID as today, then call `join(name)` with the same name if `load()`
is `None`. If only `join` fails, because that CrossCrease name is taken or does not start with a letter, keep the online ID, let the player go
online, and ask for another CrossCrease name.

**Check the two IDs separately.** Only the NHL 27 online ID (`crosscrease-identity.json`) lets the game go online. A player who
is signed in to CrossCreaseNet, for example from another game or with a code, can still have no online ID here. Keep showing the
box then, and suggest `account.name`.

### The CrossCreaseNet card

Put `crosscreasenet.py` into the launcher and add a CrossCreaseNet card to the Multiplayer tab, at the top.

| State | Show | Call |
|---|---|---|
| `load()` is `None` | **Join**: a name field, filled with the NHL 27 online ID. No password | `join(name)` |
| | **Sign in**: a code from another PC, or name and password | `sign_in_code(code)`, `sign_in(name, password)` |
| | **Continue with Discord** | `Discord()`, see below |
| `load()` is an `Account` | "Signed in as *name*" | `account.name` |
| | **Make a sign-in code** for another PC | `account.make_code()` |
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
6. **The CrossCrease ID is optional, the online ID is not.** Without a CrossCrease ID, or with the service down, the game starts and plays online as before.
7. Call it **CrossCreaseNet** and the ID **CrossCrease ID**, as the F3 panel does.

## Check it

1. No ID file: **Join** in Faceoff, press **Play**, press F3. The panel shows the friends list and no "Join CrossCreaseNet".
2. Sign out in Faceoff: after the next start F3 offers **Join**. Join there, go back to Faceoff: it shows the same name.
3. Make a code in Faceoff and sign in with it on a second PC.
4. Turn on **Do not disturb** in Faceoff: a friend sees a red dot, and **VS** is refused with the reason.
5. Pull the network cable: Faceoff still opens, and the player is still signed in afterwards.
6. A fresh Faceoff folder without an online ID: the Play tab asks for the name without a click, **Play** asks again, and **Play
   offline** still works. Do it once with and once without a CrossCrease ID on the PC.

For tests without the real service, `CROSSCREASE_ID_FILE` names another ID file, and `CROSSCREASE_ID_URL` another service on the
same PC (`http://127.0.0.1:8718/v1`). The service is open source: [CrossCrease/crosscrease-id](https://github.com/CrossCrease/crosscrease-id),
with every request in [docs/PROTOCOL.md](https://github.com/CrossCrease/crosscrease-id/blob/main/docs/PROTOCOL.md).

## Keeping the F3 panel current

All CrossCrease games move to a new panel version together. We open a pull request here each time that changes
`3rdparty/crosscreasenet`. Please take it as it is. A feature that NHL 27 does not have stays hidden in `crosscreaseSocial.cpp`.
