# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Tests of artifact_digests.py, the check a workflow job makes on what the job before handed it."""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(HERE))

import artifact_digests  # noqa: E402
from artifact_digests import DigestError, check, digests  # noqa: E402


class ArtifactDigests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self.folder = self.root / "artifact"
        self.write("wp2_fg25_app/image.extsign", b"bytes to sign")
        self.write("wp2_mg24_app/image.extsign", b"other bytes")
        self.write("test-key.pub.pem", b"a public key")

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def write(self, rel: str, data: bytes) -> Path:
        path = self.folder / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        return path

    def listed(self) -> str:
        return json.dumps(digests(self.folder))

    def test_the_folder_it_listed_passes(self) -> None:
        self.assertEqual(check(self.folder, self.listed()), 3)

    def test_a_changed_file_fails(self) -> None:
        text = self.listed()
        self.write("wp2_fg25_app/image.extsign", b"bytes to sign!")
        with self.assertRaisesRegex(DigestError, "changed 'wp2_fg25_app/image.extsign'"):
            check(self.folder, text)

    def test_an_extra_file_fails(self) -> None:
        text = self.listed()
        self.write("wp2_fg25_app/extra", b"")
        with self.assertRaisesRegex(DigestError, "not reported 'wp2_fg25_app/extra'"):
            check(self.folder, text)

    def test_a_missing_file_fails(self) -> None:
        text = self.listed()
        (self.folder / "wp2_mg24_app" / "image.extsign").unlink()
        with self.assertRaisesRegex(DigestError, "missing 'wp2_mg24_app/image.extsign'"):
            check(self.folder, text)

    def test_an_empty_list_fails(self) -> None:
        for text in ("", "{}"):
            with self.subTest(text=text), self.assertRaises(DigestError):
                check(self.folder, text)

    def test_an_empty_list_fails_even_for_an_empty_folder(self) -> None:
        empty = self.root / "empty"
        empty.mkdir()
        self.assertEqual(json.loads(json.dumps(digests(empty))), {})
        with self.assertRaisesRegex(DigestError, "reported nothing"):
            check(empty, "{}")

    def test_a_list_that_is_not_this_tools_fails(self) -> None:
        for text in ("abc  ./x", "[]", '{"x": "not a digest"}', '{"x": 1}'):
            with self.subTest(text=text), self.assertRaises(DigestError):
                check(self.folder, text)

    def test_odd_file_names_are_compared_as_they_are(self) -> None:
        odd = ["a b/c  d.sig", "new\nline", "-n", "back\\slash", "ünïcode", "*"]
        for name in odd:
            self.write(name, name.encode())
        text = self.listed()
        self.assertEqual(check(self.folder, text), 3 + len(odd))
        self.write("new\nline", b"changed")
        with self.assertRaisesRegex(DigestError, "changed 'new\\\\nline'"):
            check(self.folder, text)

    def test_a_link_in_the_folder_fails(self) -> None:
        text = self.listed()
        os.symlink(self.folder / "test-key.pub.pem", self.folder / "link")
        with self.assertRaisesRegex(DigestError, "neither a file nor a folder"):
            check(self.folder, text)

    def test_the_command_line_takes_the_list_from_DIGESTS(self) -> None:
        tool = [sys.executable, "-I", str(HERE / "artifact_digests.py")]
        listed = subprocess.run([*tool, "list", str(self.folder)], capture_output=True, text=True, check=True).stdout
        self.assertEqual(len(listed.strip().splitlines()), 1)
        env = {**os.environ, "DIGESTS": listed}
        ok = subprocess.run([*tool, "check", str(self.folder)], env=env, capture_output=True, text=True)
        self.assertEqual(ok.returncode, 0, ok.stderr)
        self.write("test-key.pub.pem", b"another key")
        bad = subprocess.run([*tool, "check", str(self.folder)], env=env, capture_output=True, text=True)
        self.assertEqual(bad.returncode, 1)
        self.assertIn("changed 'test-key.pub.pem'", bad.stderr)
        unset = {k: v for k, v in os.environ.items() if k != "DIGESTS"}
        none = subprocess.run([*tool, "check", str(self.folder)], env=unset, capture_output=True, text=True)
        self.assertEqual(none.returncode, 1)
        self.assertEqual(artifact_digests.main(["check", str(self.folder), "--digests", listed]), 1)


if __name__ == "__main__":
    unittest.main()
