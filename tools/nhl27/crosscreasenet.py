# SPDX-FileCopyrightText: 2027 CrossCrease
# SPDX-License-Identifier: GPL-2.0-or-later
"""CrossCreaseNet for a launcher: the player's CrossCrease ID on this PC, and signed requests to the ID service.

Python standard library only. How a launcher uses it: docs/crosscreasenet-launcher.md.

The ID file is shared with the F3 friends panel in the game, the CrossCrease launcher and every other CrossCrease
game. Whoever signs in first signs in the PC; the panel then links the NHL 27 account on its own.

Every function that talks to the service blocks for up to 15 seconds: call it on a worker thread. Names, passwords, codes
and the secret belong in this process only. Do not pass the secret to a web page, and do not write requests to a log.
"""
import hashlib
import hmac
import json
import math
import os
import re
import secrets
import tempfile
import time
import urllib.error
import urllib.request

SERVICE = "https://net.crosscrease.com/v1"
TIMEOUT = 15
MAX_REPLY = 4 * 1024 * 1024
ID, SECRET = re.compile(r"[0-9a-f]{32}"), re.compile(r"[0-9a-f]{64}")
LOCAL = re.compile(r"http://(127\.0\.0\.1|localhost|\[::1\])(:[0-9]{1,5})?(/[A-Za-z0-9/_.-]*)?")


class NetError(Exception):
    """str(error) is a text for the player. status: HTTP status, 0 when the service was not reached."""

    def __init__(self, text, status=0, answer=None):
        super().__init__(text)
        self.status, self.answer = status, answer or {}

    @property
    def signed_out(self):
        """This PC is no longer signed in (the ID file is already gone): show Join / Sign in again."""
        return self.status == 401 and self.answer.get("signedOut") is True


# --- the ID file ----------------------------------------------------------------------------------

def id_file():
    override = os.environ.get("CROSSCREASE_ID_FILE")  # tests
    if override:
        return override
    if os.name == "nt":
        base = os.environ.get("APPDATA") or os.path.join(os.path.expanduser("~"), "AppData", "Roaming")
    else:
        base = os.environ.get("XDG_CONFIG_HOME") or os.path.join(os.path.expanduser("~"), ".config")
    return os.path.join(base, "CrossCrease", "crosscrease-id.json")


def load():
    """The Account this PC is signed in to, or None. Cheap: read it again whenever the window comes to the front."""
    try:
        with open(id_file(), encoding="utf-8-sig") as file:
            doc = json.load(file)
        account = Account(doc["id"], doc["name"], doc["secret"])
        if ID.fullmatch(account.id) and SECRET.fullmatch(account.secret) and isinstance(account.name, str) and account.name:
            return account
    except (OSError, ValueError, KeyError, TypeError):
        pass
    return None


def _save(account):
    path = id_file()
    folder = os.path.dirname(os.path.abspath(path))
    temporary = None
    try:
        os.makedirs(folder, exist_ok=True)
        handle, temporary = tempfile.mkstemp(dir=folder, prefix="crosscrease-id.", suffix=".tmp")
        with os.fdopen(handle, "w", encoding="utf-8", newline="\n") as file:
            json.dump({"schema": 1, "id": account.id, "name": account.name, "secret": account.secret}, file, indent=2)
            file.write("\n")
        for attempt in range(20):
            try:
                os.replace(temporary, path)
                return
            except PermissionError:  # Windows: a game is reading the file right now
                if attempt == 19:
                    raise
                time.sleep(0.05)
    except OSError as error:
        try:
            if temporary:
                os.unlink(temporary)
        except OSError:
            pass
        raise NetError(f"Your CrossCrease ID could not be saved on this PC: {error.strerror}") from None


def _forget(secret):
    """Removes the ID file, unless somebody signed this PC in again in the meantime."""
    current = load()
    if current is not None and current.secret == secret:
        try:
            os.unlink(id_file())
        except OSError:
            pass


# --- requests -------------------------------------------------------------------------------------

def _service():
    override = os.environ.get("CROSSCREASE_ID_URL", "")  # tests, this PC only: nothing else may redirect passwords
    return override if LOCAL.fullmatch(override) else SERVICE


class _NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, *args):
        return None


_opener = urllib.request.build_opener(_NoRedirect)


def _post(body):
    request = urllib.request.Request(_service(), data=json.dumps(body).encode(), method="POST",
                                     headers={"Content-Type": "application/json", "User-Agent": "Faceoff"})
    try:
        try:
            with _opener.open(request, timeout=TIMEOUT) as response:
                status, raw = response.status, response.read(MAX_REPLY + 1)
        except urllib.error.HTTPError as error:
            with error:
                status, raw = error.code, error.read(MAX_REPLY + 1)
    except OSError:  # URLError and timeouts too
        raise NetError("CrossCreaseNet cannot be reached. Check your internet connection and try again.") from None
    try:
        answer = json.loads(raw) if len(raw) <= MAX_REPLY else None
    except ValueError:
        answer = None
    if status == 200 and isinstance(answer, dict):
        return answer
    answer = answer if isinstance(answer, dict) else {}
    text = answer.get("error")
    raise NetError(text if isinstance(text, str) and text else f"That did not work ({status}).", status, answer)


def _keep(answer):
    account = Account(answer["id"], answer["name"], answer["secret"])
    _save(account)
    return account


# --- join and sign in: each returns the Account and signs in the whole PC -------------------------

def join(name):
    """A new ID with only a name."""
    return _keep(_post({"op": "register", "name": name}))


def sign_in_code(code):
    """With a one-time code from a PC that is signed in."""
    return _keep(_post({"op": "signin_code", "code": code}))


def sign_in(name, password):
    return _keep(_post({"op": "signin", "name": name, "password": password}))


class Discord:
    """Join or sign in with Discord; with an account: connect Discord to that ID.

    Open `url` in the player's web browser (webbrowser.open), not inside the launcher window. Then call poll() every
    2 seconds, for up to 10 minutes, until `done` or `need_name`."""

    def __init__(self, account=None):
        self._poll = secrets.token_hex(32)  # proves that this PC started the sign-in
        start = {"poll": hashlib.sha256(self._poll.encode()).hexdigest()}
        answer = account.call("discord_connect", **start) if account else _post({"op": "discord_start", **start})
        self.url, self._state = answer["url"], answer["state"]
        if not self.url.startswith("https://") and not LOCAL.match(self.url):
            raise NetError("Sign in with Discord did not start. Try again.")
        self.done, self.need_name, self.suggested, self.account = False, False, "", account

    def poll(self, name=None):
        """name: only after need_name (a new player picks a CrossCrease name; `suggested` is the Discord name).
        True when finished; then `account` is the signed-in Account."""
        answer = _post({"op": "discord_poll", "state": self._state, "poll": self._poll, **({"name": name} if name else {})})
        if "secret" in answer:
            self.account, self.done, self.need_name = _keep(answer), True, False
        elif "connected" in answer:
            self.done = True
        elif answer.get("needName"):
            self.need_name, self.suggested = True, answer.get("suggested") or ""
        return self.done


class WebsiteCode:
    """Short-lived display state for the Multiplayer card. Never store this in the ID file."""

    def __init__(self, answer):
        code, expires = answer.get("code"), answer.get("expires")
        if (not isinstance(code, str) or not re.fullmatch(r"WEB-[A-HJ-NP-Z2-9]{4}-[A-HJ-NP-Z2-9]{4}", code)
                or type(expires) is not int or expires <= time.time()):
            raise NetError("No valid website code received. Try again.")
        self._code = code
        self._until = time.monotonic() + min(300, expires - time.time())

    def hide(self):
        self._code = ""

    def display(self):
        """Call on each UI tick. Returns (code, seconds left), or ("", 0) when hidden or expired."""
        left = self._until - time.monotonic()
        if left <= 0 or not self._code:
            self.hide()
            return "", 0
        return self._code, math.ceil(left)


class Account:
    """The CrossCrease ID this PC is signed in to."""

    def __init__(self, id, name, secret):
        self.id, self.name, self.secret = id, name, secret

    def __repr__(self):
        return f"<CrossCrease ID {self.name}>"  # never the secret

    def call(self, op, **fields):
        """One signed request, for example call("request", peer=id). Raises NetError.

        All operations: https://github.com/CrossCrease/crosscrease-id/blob/main/docs/PROTOCOL.md"""
        stamp = int(time.time())
        payload = json.dumps({**fields, "op": op, "rid": secrets.token_hex(16)})
        proof = f"crosscrease-id-v1\n{stamp}\n{payload}".encode()
        signature = hmac.new(self.secret.encode(), proof, hashlib.sha256).hexdigest()
        try:
            return _post({"id": self.id, "time": stamp, "payload": payload, "signature": signature})
        except NetError as error:
            if error.signed_out:  # only this answer ends a sign-in, no other 401, 409 or failure
                _forget(self.secret)
            raise

    def state(self, **fields):
        """Friends, requests, chats, challenges, match posts and the player's settings."""
        return self.call("state", **fields)

    def open_in_launcher(self, nhl27_version="", offset=0, **fields):
        """Shows this player as "In the launcher" for 45 seconds and returns everyone on CrossCreaseNet.
        Every 15 seconds while the window is open. nhl27_version: contentVersion of the game, for example 01.003.001."""
        return self.call("players", launcher=True, offset=offset, games={"nhl27": nhl27_version}, **fields)

    def closed_launcher(self):
        self.call("players", launcher=False)

    def make_code(self):
        """A code for Sign in on another PC: works once, for 10 minutes."""
        return self.call("make_code")["code"]

    def make_web_code(self):
        """One-time crosscrease.com login. Run on a worker and keep the result on the current card only."""
        return WebsiteCode(self.call("make_web_code"))

    def set_password(self, new, old=""):
        """old is "" for the first password. A change signs out every other PC and gives this one a new secret."""
        secret = self.call("password", old=old, new=new)["secret"]
        if secret != self.secret:
            self.secret = secret
            _save(self)

    def sign_out(self):
        """Signs the whole PC out. Without a password, Discord or another signed-in PC the ID is lost: warn first."""
        secret = self.secret
        try:
            self.call("signout")
        finally:
            _forget(secret)
