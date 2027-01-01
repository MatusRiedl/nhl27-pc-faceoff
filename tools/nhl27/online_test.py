"""Tests of online.py and of --online in play-nhl27.sh, without the game and without the network. python3 tools/nhl27/online_test.py"""
import contextlib
import io
import json
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import online  # noqa: E402


class Online(unittest.TestCase):
    def setUp(self):
        self.d = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.d)
        self.id = self.d / "id" / "crosscrease-identity.json"
        p = mock.patch.dict(os.environ, {"FACEOFF_IDENTITY": str(self.id)})
        p.start()
        self.addCleanup(p.stop)
        self.game, self.trust = self.d / "game", self.d / "trust.json"
        (self.game / "sce_sys").mkdir(parents=True)
        (self.game / "eboot.bin").touch()
        self.version("01.003.001")
        self.trust.write_text('{"version": "01.003.001"}')

    def version(self, v):
        (self.game / "sce_sys/param.json").write_text(json.dumps({"contentVersion": v}))

    def run_(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = online.main([str(a) for a in args])
        return code, out.getvalue(), err.getvalue()

    def test_make(self):
        code, out, _ = self.run_("id", "Some_Name-1")
        data = json.loads(self.id.read_text())
        self.assertEqual((code, data["online_id"], len(data["secret"])), (0, "Some_Name-1", 32))
        self.assertEqual(stat.S_IMODE(self.id.stat().st_mode), 0o600)
        self.assertNotIn(data["secret"], out)
        before = self.id.read_bytes()
        self.assertEqual(self.run_("id", "Other")[0], 1)                       # an ID that is there is never replaced
        self.assertEqual(self.id.read_bytes(), before)

    def test_names(self):
        for bad in ("ab", "x" * 17, "a b c", "né-e", "a\nbc"):
            self.assertEqual(self.run_("id", bad)[0], 1, bad)
        self.assertFalse(self.id.exists())

    def test_file_of_windows(self):
        f = self.d / "from-windows.json"
        f.write_bytes(b"\xef\xbb\xbf" + json.dumps({"online_id": "Player", "secret": "s" * 32}).encode())
        self.assertEqual(self.run_("id", "--file", f)[0], 0)
        self.assertEqual(json.loads(self.id.read_text()), {"online_id": "Player", "secret": "s" * 32})
        self.id.unlink()
        f.write_text("{}")
        self.assertEqual(self.run_("id", "--file", f)[0], 1)

    def test_start(self):
        out = self.d / "start.json"
        with mock.patch.object(online, "server_address", return_value="192.0.2.1"):
            self.assertIn("no online ID yet", self.run_("start", out, self.game, self.trust)[2])
            self.run_("id", "Player")
            self.assertEqual(self.run_("start", out, self.game, self.trust)[:2], (0, "Player\n"))
            self.version("01.002.000")
            self.assertIn("needs NHL 27 01.003.001", self.run_("start", out, self.game, self.trust)[2])
            self.assertIn("no file for online play", self.run_("start", out, self.game, self.d / "none")[2])
        d = json.loads(out.read_text())
        self.assertEqual(stat.S_IMODE(out.stat().st_mode), 0o600)
        self.assertEqual((d["http_gateway"], d["hosts"]["*.ea.com"], d["block_unlisted_hosts"]), ("192.0.2.1:31328", "192.0.2.1", True))
        self.assertEqual(d["auth_code"], "Player:" + json.loads(self.id.read_text())["secret"])
        self.assertTrue(2000000000 <= d["account_id"] < 2000000000 + 2 ** 32)

    def script(self, *args, answer=0, my_env=""):
        """play-nhl27.sh with a stand-in for the emulator and for online.py."""
        p = self.d / "package"
        p.mkdir(exist_ok=True)
        shutil.copy(HERE / "play-nhl27.sh", p)
        (p / "my.env").write_text(my_env)
        (p / "online.py").write_text(f"import sys\nopen(sys.argv[2], 'w').write('start')\nprint('Player' if not {answer} else '')\nsys.exit({answer})\n")
        (p / "kyty_emulator").write_text('#!/bin/sh\nprintf "%s\\n" "$@"\necho "config=${CROSSCREASE_ONLINE_CONFIG-none} $(cat "$CROSSCREASE_ONLINE_CONFIG" 2>/dev/null)"\n')
        (p / "kyty_emulator").chmod(0o755)
        tmp = self.d / "run"
        tmp.mkdir(exist_ok=True)
        r = subprocess.run(["bash", p / "play-nhl27.sh", *args, self.game], capture_output=True, text=True,
                           env={**os.environ, "XDG_RUNTIME_DIR": str(tmp), "CROSSCREASE_ONLINE_CONFIG": "/old"})
        self.assertEqual((r.returncode, r.stderr, list(tmp.iterdir())), (0, "", []))      # the start file is gone afterwards
        return r.stdout, (p / "play_log.txt").read_text()

    def test_script(self):
        said, log = self.script()
        self.assertTrue("config=none" in log and "--game-patch" not in log and "nline" not in said)
        for args, env in ((["--online"], ""), ([], "ONLINE=1\n")):
            said, log = self.script(*args, my_env=env)
            self.assertIn("Online as Player.", said)
            self.assertIn("--network-connected\n--user-name\nPlayer\n--game-patch\n", log)
            self.assertRegex(log, r"config=\S+faceoff-online-\S+ start")
        said, log = self.script("--online", answer=1)
        self.assertIn("Offline this time.", said)
        self.assertTrue("config=none" in log and "--network-connected" not in log)


if __name__ == "__main__":
    unittest.main()
