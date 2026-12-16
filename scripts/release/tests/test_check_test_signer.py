# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Tests of check_test_signer.py, which ties the live test key to this tree's key and refused lists."""

from __future__ import annotations

import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(HERE))

import check_test_signer  # noqa: E402
from check_test_signer import LISTS, PUBLIC, ROOT, check  # noqa: E402

# The test signer's fingerprint, as docs/release-signing.md gives it.
SIGNER = "54fd3f0e526f557dc9e746672822cccc1cf98634ee73458db0f58d579ebb63a7"
OTHER = "0" * 64


class CheckTestSigner(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.root = self.tree("tree")

    def tree(self, name: str) -> Path:
        """A copy of this tree's public key and refused lists."""
        root = Path(self._tmp.name) / name
        for rel in (PUBLIC, *LISTS):
            (root / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / rel, root / rel)
        return root

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def drop(self, root: Path, rel: str, fingerprint: str, keep_as_comment: bool = False) -> None:
        path = root / rel
        lines = path.read_text().splitlines()
        kept = [("# " + ln if keep_as_comment else None) if ln.split()[:1] == [fingerprint] else ln for ln in lines]
        path.write_text("".join(ln + "\n" for ln in kept if ln is not None))

    def test_this_tree_names_the_test_signer_everywhere(self) -> None:
        self.assertEqual(check(SIGNER, ROOT), [])
        self.assertEqual(check_test_signer.main([SIGNER]), 0)

    def test_another_key_fails_on_all_three(self) -> None:
        problems = check(OTHER, self.root)
        self.assertEqual(len(problems), 3)
        self.assertIn(PUBLIC, problems[0])

    def test_each_list_must_hold_it(self) -> None:
        for i, rel in enumerate(LISTS):
            with self.subTest(rel=rel):
                root = self.tree(f"without-{i}")
                self.drop(root, rel, SIGNER)
                self.assertEqual(check(SIGNER, root), [f"{rel} does not hold {SIGNER}"])
                self.assertEqual(check_test_signer.main([SIGNER, "--root", str(root)]), 1)

    def test_a_comment_does_not_list_it(self) -> None:
        self.drop(self.root, LISTS[1], SIGNER, keep_as_comment=True)
        self.assertEqual(check(SIGNER, self.root), [f"{LISTS[1]} does not hold {SIGNER}"])

    def test_a_line_one_reader_would_miss_fails(self) -> None:
        # A tab after the fingerprint (sign.py would not read the fingerprint), and an upper-case
        # fingerprint or a leading space (one the gateway's held-list check rejects, one a reader
        # need not take the same way): the check refuses any line not in the one plain form.
        for i, bad in enumerate((f"{SIGNER}\tthe test signer", SIGNER.upper(), f" {SIGNER}")):
            with self.subTest(line=bad):
                root = self.tree(f"odd-{i}")
                for rel in LISTS:
                    self.drop(root, rel, SIGNER)
                    with open(root / rel, "a") as f:
                        f.write(bad + "\n")
                self.assertEqual(check_test_signer.main([SIGNER, "--root", str(root)]), 1)

    def test_carriage_returns_fail(self) -> None:
        rel = LISTS[1]
        path = self.root / rel
        path.write_bytes(path.read_bytes().replace(b"\n", b"\r\n"))
        self.assertEqual(check_test_signer.main([SIGNER, "--root", str(self.root)]), 1)

    def test_a_replaced_key_fails_until_the_public_key_is(self) -> None:
        # The new fingerprint on both lists, but the committed public key still the old one.
        for rel in LISTS:
            with open(self.root / rel, "a") as f:
                f.write(f"{OTHER} a new test signer\n")
        self.assertEqual(check(OTHER, self.root), [f"{PUBLIC} is the key {SIGNER}, not {OTHER}"])

    def test_a_public_key_that_is_not_one_fails(self) -> None:
        (self.root / PUBLIC).write_text("not a key\n")
        self.assertEqual(check_test_signer.main([SIGNER, "--root", str(self.root)]), 1)

    def test_a_malformed_fingerprint_is_a_usage_error(self) -> None:
        r = subprocess.run(
            [sys.executable, "-I", str(HERE / "check_test_signer.py"), SIGNER.upper()],
            capture_output=True,
            text=True,
        )
        self.assertEqual(r.returncode, 2)


class WorkflowReadsTheTreesKey(unittest.TestCase):
    """test-image.yml compiles the committed public key into the core, not one from a variable."""

    WORKFLOW = ROOT / ".github/workflows/test-image.yml"

    def setUp(self) -> None:
        self.text = self.WORKFLOW.read_text()

    def test_no_public_key_variable(self) -> None:
        # A second copy of the key in a variable could drift from the tree's; there is one source.
        self.assertNotIn("TEST_KEY_PUBLIC_PEM", self.text)

    def test_the_build_copies_the_committed_key_after_checking_it(self) -> None:
        checked = self.text.index("scripts/release/check_test_signer.py")
        copied = self.text.index(f"cp {PUBLIC} ")
        self.assertLess(checked, copied)

    def test_the_header_lists_every_variable_it_reads(self) -> None:
        read = set(re.findall(r"vars\.([A-Z_]+)", self.text))
        listed = set(re.findall(r"^#   ([A-Z_]+) ", self.text, re.M))
        self.assertEqual(read, listed)


if __name__ == "__main__":
    unittest.main()
