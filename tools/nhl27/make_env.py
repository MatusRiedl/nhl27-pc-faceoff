"""nhl27.env for play-nhl27.sh from cfgGlobal.json. make_env.py <cfgGlobal.json> <nhl27.env>"""
import json
import sys

# Not on Linux and macOS: FSR 3 needs a Windows file. The game's own anti-aliasing stays on, FSR 1 makes the picture larger.
PORTS = {"SCREEN": "1920x1080", "KYTY_FSR1": "1", "KYTY_FSR3_NHL27_SHADOW": "0", "KYTY_FSR3_NHL27_HISTORY": "0",
         "KYTY_FSR3_NHL27_PRESENT": "0", "KYTY_FSR3_HDR": "0"}
with open(sys.argv[1], encoding="utf-8-sig") as f:
    env = {k: str(v) for k, v in json.load(f)["emu"]["env"].items() if str(v) != ""}
env.update(PORTS)
with open(sys.argv[2], "w", encoding="utf-8", newline="\n") as f:
    f.write("".join(f"{k}={v}\n" for k, v in env.items()))
