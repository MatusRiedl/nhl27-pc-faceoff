# SPDX-FileCopyrightText: 2027 CrossCrease
# SPDX-License-Identifier: GPL-2.0-or-later
"""python tools/nhl27/crosscreasenet_test.py: the ID file and the signed requests, without the network."""
import hashlib
import hmac
import json
import os
import tempfile
import unittest
from unittest import mock

import crosscreasenet as net

ID, SECRET = "ab" * 16, "cd" * 32


class CrossCreaseNetTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.file = os.path.join(folder.name, "CrossCrease", "crosscrease-id.json")
        env = mock.patch.dict(os.environ, {"CROSSCREASE_ID_FILE": self.file})
        env.start()
        self.addCleanup(env.stop)

    def answer(self, *answers):
        post = mock.patch.object(net, "_post", side_effect=list(answers))
        self.addCleanup(post.stop)
        return post.start()

    def test_join_writes_the_shared_file(self):
        post = self.answer({"id": ID, "name": "Puck", "secret": SECRET})
        net.join("Puck")
        self.assertEqual(post.call_args[0][0], {"op": "register", "name": "Puck"})
        with open(self.file, encoding="utf-8") as file:
            self.assertEqual(json.load(file), {"schema": 1, "id": ID, "name": "Puck", "secret": SECRET})
        self.assertEqual(os.listdir(os.path.dirname(self.file)), ["crosscrease-id.json"])
        self.assertEqual(net.load().name, "Puck")

    def test_a_damaged_file_is_no_sign_in(self):
        os.makedirs(os.path.dirname(self.file))
        for text in ("", "[]", "{}", json.dumps({"id": ID, "name": "Puck", "secret": "short"}),
                     json.dumps({"id": 1, "name": "Puck", "secret": SECRET})):
            with open(self.file, "w", encoding="utf-8") as file:
                file.write(text)
            self.assertIsNone(net.load(), text)

    def test_signature(self):
        post = self.answer({}, {})
        account = net.Account(ID, "Puck", SECRET)
        account.call("request", peer="x")
        account.call("request", peer="x")
        first, second = (call[0][0] for call in post.call_args_list)
        proof = f"crosscrease-id-v1\n{first['time']}\n{first['payload']}".encode()
        self.assertEqual(first["signature"], hmac.new(SECRET.encode(), proof, hashlib.sha256).hexdigest())
        self.assertNotEqual(json.loads(first["payload"])["rid"], json.loads(second["payload"])["rid"])
        self.assertNotIn(SECRET, json.dumps(first) + repr(account))

    def test_website_code_is_distinct_and_expires(self):
        account = net.Account(ID, "Puck", SECRET)
        net._save(account)
        code = "WEB-ABCD-2345"
        post = self.answer({"code": code, "expires": 1300}, {"code": "JKLM-6789"})
        with mock.patch.object(net.time, "time", return_value=1000), mock.patch.object(net.time, "monotonic") as clock:
            clock.return_value = 10
            grant = account.make_web_code()
            self.assertNotIn(code, repr(grant))
            self.assertEqual(grant.display(), (code, 300))
            self.assertEqual(account.make_code(), "JKLM-6789")
            clock.return_value = 309.5
            self.assertEqual(grant.display(), (code, 1))
            clock.return_value = 310
            self.assertEqual(grant.display(), ("", 0))
        requests = [json.loads(call.args[0]["payload"]) for call in post.call_args_list]
        self.assertEqual([q["op"] for q in requests], ["make_web_code", "make_code"])
        self.assertEqual(set(requests[0]), {"op", "rid"})
        with open(self.file, encoding="utf-8") as file:
            self.assertNotIn(code, file.read())

    def test_website_code_can_be_hidden_and_ignores_invalid_replies(self):
        with mock.patch.object(net.time, "time", return_value=1000):
            code = "WEB-ABCD-2345"
            grant = net.WebsiteCode({"code": code, "expires": 1330})
            self.assertLessEqual(grant.display()[1], 300)
            grant.hide()
            self.assertEqual(grant.display(), ("", 0))
            for bad in ({}, {"code": code, "expires": 999}, {"code": "ABCD-2345", "expires": 1300},
                        {"code": code, "expires": "1300"}, {"code": "WEB-0000-AAAA", "expires": 1300}):
                self.assertRaises(net.NetError, net.WebsiteCode, bad)

    def test_website_throttling_keeps_this_pc_signed_in(self):
        account = net.Account(ID, "Puck", SECRET)
        net._save(account)
        self.answer(net.NetError("Wait 15 minutes.", 429))
        with self.assertRaises(net.NetError) as raised:
            account.make_web_code()
        self.assertEqual(raised.exception.status, 429)
        self.assertEqual(net.load().id, ID)

    def test_only_signed_out_removes_the_file(self):
        account = net.Account(ID, "Puck", SECRET)
        net._save(account)
        for error in (net.NetError("no network"), net.NetError("clock", 401, {"clock": 1}), net.NetError("again", 409, {"repeat": True})):
            self.answer(error)
            self.assertRaises(net.NetError, account.state)
            self.assertIsNotNone(net.load())
        gone = net.NetError("signed out", 401, {"signedOut": True})
        self.answer(gone)
        self.assertRaises(net.NetError, net.Account(ID, "Puck", "ef" * 32).state)  # an older sign-in of this PC
        self.assertIsNotNone(net.load())
        self.answer(gone)
        self.assertRaises(net.NetError, account.state)
        self.assertIsNone(net.load())

    def test_only_this_pc_may_replace_the_service(self):
        for url, used in (("http://127.0.0.1:8718/v1", True), ("http://[::1]/v1", True), ("http://localhost.example/v1", False),
                          ("http://127.0.0.1@example.com/v1", False), ("https://example.com/v1", False)):
            with mock.patch.dict(os.environ, {"CROSSCREASE_ID_URL": url}):
                self.assertEqual(net._service(), url if used else net.SERVICE)


if __name__ == "__main__":
    unittest.main()
