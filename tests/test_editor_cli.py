# SPDX-License-Identifier: MIT
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import editor_cli as cli

COMMAND = [sys.executable, cli.__file__]
RENAME = {"op": "rename", "node": 0, "value": 'Hall "A"'}
MOVE = {"op": "translate", "node": 0, "value": [-1, 2.5, 0]}
SAVE = {"op": "save"}


def batch(*requests):
    return "".join(json.dumps(r) + "\n" for r in requests).encode()


class EditorTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.scene = Path(temp.name) / "room.tour"
        self.original = b"// untouched\r\n// no trailing newline"
        self.scene.write_bytes(self.original)

    def test_local(self):
        result = subprocess.run(COMMAND + ["local", str(self.scene), "--write"],
                                input=batch(RENAME, MOVE, {"op": "undo"}, {"op": "redo"},
                                            {"op": "line", "index": 2}, SAVE),
                                capture_output=True, check=True)
        replies = [json.loads(line) for line in result.stdout.splitlines()]
        self.assertEqual(replies[2]["pending"], 1)
        self.assertEqual(replies[4]["line"], r'rename -n 0 "Hall \"A\"";')
        self.assertEqual(replies[-1]["pending"], 0)
        self.assertEqual(self.scene.read_bytes(), self.original +
                         b'\nrename -n 0 "Hall \\"A\\"";\nsetAttr -n 0 -at translate -type "double3" -t -1 2.5 0;\n')

    def test_protect_scene(self):
        for req in (dict(RENAME, value="bad\nline"), dict(MOVE, node=True),
                    dict(MOVE, value=[1, 2, float("inf")]), {"op": "open"}, SAVE):
            sink = io.BytesIO()
            self.assertEqual(cli.process(cli.Session(self.scene), io.BytesIO(batch(RENAME, req)), sink), 1)
            self.assertFalse(json.loads(sink.getvalue().splitlines()[-1])["ok"])
        self.assertEqual(self.scene.read_bytes(), self.original)
        session = cli.Session(self.scene, True)
        session.run(MOVE)
        self.scene.write_bytes(b"external edit")
        with self.assertRaisesRegex(ValueError, "changed"):
            session.run(SAVE)
        self.assertEqual(self.scene.read_bytes(), b"external edit")

    def test_native(self):
        validator = os.getenv("EDITOR_VALIDATE_TEST")
        if not validator:
            self.skipTest("set EDITOR_VALIDATE_TEST to the EditorValidate executable")
        session = cli.Session(self.scene, True, validator)
        session.run(RENAME)
        session.run(MOVE)
        session.run(SAVE)
        self.scene.write_bytes(b'rename -n 0 "";\n')
        with self.assertRaisesRegex(ValueError, "validation failed"):
            cli.Session(self.scene, True, validator).run({"op": "validate"})

    @unittest.skipUnless(shutil.which("openssl"), "requires openssl")
    def test_tls(self):
        cert = str(self.scene.with_suffix(".crt"))
        key = str(self.scene.with_suffix(".key"))
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                        "-days", "1", "-subj", "/CN=localhost", "-addext",
                        "subjectAltName=IP:127.0.0.1", "-keyout", key, "-out", cert],
                       check=True, capture_output=True)
        env = dict(os.environ, **{cli.TOKEN: "a" * 64})
        server = subprocess.Popen(COMMAND + ["serve", str(self.scene), "--cert", cert,
                                             "--key", key, "--write"], env=env, stdout=subprocess.PIPE)
        try:
            address = json.loads(server.stdout.readline())
            client = COMMAND + ["connect", address["bind"], str(address["port"])]

            def call(*requests, secret="a" * 64, trust=True):
                return subprocess.run(client + (["--ca", cert] if trust else []),
                                      env=dict(env, **{cli.TOKEN: secret}), timeout=10,
                                      input=batch(*requests), capture_output=True)

            self.assertNotEqual(call(RENAME, SAVE, trust=False).returncode, 0)
            rejected = call(RENAME, SAVE, secret="b" * 64)
            self.assertIn(b"authentication", rejected.stderr)
            self.assertNotIn(b"b" * 64, rejected.stderr)
            self.assertEqual(call(RENAME).returncode, 0)
            self.assertEqual(self.scene.read_bytes(), self.original)
            result = call(MOVE, SAVE)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(len(result.stdout.splitlines()), 2)
            self.assertNotIn(b"rename", self.scene.read_bytes())
            self.assertIn(b"translate", self.scene.read_bytes())
        finally:
            server.terminate()
            server.wait(timeout=5)
            server.stdout.close()


if __name__ == "__main__":
    unittest.main()
