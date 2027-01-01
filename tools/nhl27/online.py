#!/usr/bin/env python3
"""Online play for play-nhl27.sh (Linux and macOS): makes the online ID and writes the file for one online start.

  online.py id NAME                 make an online ID (3 to 16 letters, digits, - or _). The first sign-in claims the name
  online.py id --file FILE          use an ID file that you already have, for example from Faceoff on Windows
  online.py id                      show the ID that is set
  online.py start OUT GAME TRUST    for play-nhl27.sh: writes the start file OUT and prints the online ID

The ID file is ~/.config/faceoff/crosscrease-identity.json (FACEOFF_IDENTITY names another one). It has the same form as the one of
Faceoff on Windows and proves that the name is yours: keep a copy, never share it. Nothing here signs in; the game does that.
"""
import hashlib
import json
import os
import re
import secrets
import socket
import sys
import tempfile

SERVER, GATEWAY_PORT, PORT_MAP = "nhl27.crosscrease.com", 31328, {"443": 10443}
HOSTS = ("*.ea.com", "*.easports.com", "*.tnt-ea.com")          # go to the server; the emulator refuses every other name
NAME, SECRET = re.compile(r"[A-Za-z0-9_-]{3,16}"), re.compile(r"[A-Za-z0-9_-]{16,128}")


class Problem(Exception):
    """Said to the player as it is."""


def identity_path():
    base = os.environ.get("XDG_CONFIG_HOME") or os.path.join(os.path.expanduser("~"), ".config")
    return os.environ.get("FACEOFF_IDENTITY") or os.path.join(base, "faceoff", "crosscrease-identity.json")


def write_private(path, data):
    """Only the player can read it. Written beside the old file first, so a full disk cannot leave half a file."""
    folder = os.path.dirname(os.path.abspath(path))
    os.makedirs(folder, mode=0o700, exist_ok=True)
    handle, name = tempfile.mkstemp(dir=folder)                  # mkstemp: mode 600
    try:
        with os.fdopen(handle, "w", encoding="ascii") as f:
            json.dump(data, f, indent=1)
        os.replace(name, path)
    except BaseException:
        os.unlink(name)
        raise


def read_identity(path):
    try:
        with open(path, encoding="utf-8-sig") as f:
            data = json.load(f)
        name, secret = data["online_id"], data["secret"]
        good = NAME.fullmatch(name) and SECRET.fullmatch(secret)
    except FileNotFoundError:
        raise Problem("no online ID yet. Make one with: python3 online.py id NAME") from None
    except (OSError, ValueError, KeyError, TypeError):
        good = False
    if not good:
        raise Problem(f"the ID file {path} cannot be used")
    return name, secret


def set_identity(name=None, file=None):
    path = identity_path()
    if os.path.lexists(path):                                    # without its file a name is lost for good
        raise Problem(f"there is an online ID already, in {path}. Move that file away first if you want another one")
    if file:
        name, secret = read_identity(file)
    else:
        if not NAME.fullmatch(name):
            raise Problem("an online ID has 3 to 16 letters, digits, - or _")
        secret = secrets.token_urlsafe(24)
    write_private(path, {"online_id": name, "secret": secret})
    return name, path


def check_version(game, trust):
    """The trust file fits one version of the game."""
    try:
        with open(trust, encoding="utf-8") as f:
            want = json.load(f)["version"]
    except (OSError, ValueError, KeyError, TypeError):
        raise Problem("this package has no file for online play (nhl27-crosscrease-trust.json)") from None
    try:
        with open(os.path.join(game, "sce_sys", "param.json"), encoding="utf-8-sig") as f:
            have = json.load(f)["contentVersion"]
    except (OSError, ValueError, KeyError, TypeError):
        raise Problem("the version of the game cannot be read") from None
    if have != want:
        raise Problem(f"online play needs NHL 27 {want}, this is {have}")


def server_address():
    try:
        address = socket.getaddrinfo(SERVER, None, socket.AF_INET, socket.SOCK_STREAM)[0][4][0]
        socket.create_connection((address, GATEWAY_PORT), 5).close()
    except (OSError, IndexError):
        raise Problem("the online server cannot be reached") from None
    return address


def start_file(out, game, trust):
    name, secret = read_identity(identity_path())
    check_version(game, trust)
    address = server_address()
    number = int.from_bytes(hashlib.sha256(name.lower().encode("ascii")).digest()[:4], "big")
    write_private(out, {
        "schema": 1, "game": "nhl27", "server": SERVER, "hosts": {h: address for h in HOSTS}, "block_unlisted_hosts": True,
        "http_gateway": f"{address}:{GATEWAY_PORT}", "port_map": PORT_MAP, "trace_file": os.path.abspath("crosscrease-online.log"), "trace_call_limit": 0,
        "online_id": name, "account_id": 2000000000 + number, "auth_code": f"{name}:{secret}"})
    return name


def main(args):
    try:
        if args[:1] == ["start"] and len(args) == 4:
            print(start_file(*args[1:]))
        elif args == ["id"]:
            print(f"Online ID: {read_identity(identity_path())[0]}  ({identity_path()})")
        elif args[:2] == ["id", "--file"] and len(args) == 3:
            print("Online ID: {}  ({})".format(*set_identity(file=args[2])))
        elif args[:1] == ["id"] and len(args) == 2 and not args[1].startswith("--"):
            print("Online ID: {}\nIts file: {}\nKeep a copy of this file and never share it: without it nobody can use the name again.".format(*set_identity(args[1])))
        else:
            print(__doc__.strip())
            return 2
    except (Problem, OSError) as e:
        print(e, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
