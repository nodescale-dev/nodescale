# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""sign.py: per-developer keys, the signer interface, the denylist, and signing through Commander.

    uv run --no-project --with pytest==8.4.2 --with cryptography==44.0.0 \
        python -m pytest -q firmware/python/tests/test_sign.py [--commander]

The tests marked commander drive the vendor's Commander (COMMANDER, or commander on PATH) and run
only with --commander, where a missing Commander fails them. They sign the vectors' tiny core,
and every image named in NODESCALE_SIGN_IMAGES (.s37 paths, space-separated: the core and the
coprocessor's image, from a build), and gbl.py must accept each result. A Commander that runs in a
container must see pytest's temporary folder (--basetemp).
"""

import os
import shutil
import stat
import subprocess
import sys
from pathlib import Path

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
VECTORS = os.path.join(HERE, "vectors", "gbl")
TOOLS = os.path.join(os.path.dirname(HERE), "tools")
sys.path.insert(0, TOOLS)

import gbl  # noqa: E402
import sign  # noqa: E402

TEST_KEY = os.path.join(VECTORS, "test-key.pem")


def _key_dir(tmp_path):
    # genkey refuses a folder inside a repository; pytest's temporary folder is not in one.
    return tmp_path / "keys"


def test_genkey_writes_a_private_key_only_its_owner_reads(tmp_path, capsys):
    folder = _key_dir(tmp_path)
    assert sign.main(["genkey", "--name", "alice", "--dir", str(folder)]) == 0
    private = folder / "alice.pem"
    assert stat.S_IMODE(private.stat().st_mode) == 0o600
    assert stat.S_IMODE(folder.stat().st_mode) == 0o700
    out = capsys.readouterr().out
    assert "PRIVATE KEY" not in out and "BEGIN" not in out
    signer = sign.make_signer(str(private))
    assert sign.fingerprint(signer.public_key()) in out
    pub = gbl.load_public_key((folder / "alice.pub.pem").read_bytes())
    assert pub.public_numbers() == signer.public_key().public_numbers()


def test_genkey_token_file_holds_the_public_point(tmp_path):
    folder = _key_dir(tmp_path)
    sign.genkey("dev", folder)
    tokens = dict(
        line.split(" : ") for line in (folder / "dev.tokens.txt").read_text().splitlines() if " : " in line
    )
    n = sign.make_signer(str(folder / "dev.pem")).public_key().public_numbers()
    assert int(tokens["MFG_SIGNED_BOOTLOADER_KEY_X"], 16) == n.x
    assert int(tokens["MFG_SIGNED_BOOTLOADER_KEY_Y"], 16) == n.y
    assert len(tokens["MFG_SIGNED_BOOTLOADER_KEY_X"]) == 64


def test_genkey_never_overwrites_a_key(tmp_path):
    folder = _key_dir(tmp_path)
    sign.genkey("dev", folder)
    before = (folder / "dev.pem").read_bytes()
    with pytest.raises(sign.SignError, match="already exists"):
        sign.genkey("dev", folder)
    assert (folder / "dev.pem").read_bytes() == before


def test_genkey_refuses_a_folder_inside_a_repository(tmp_path):
    repo = tmp_path / "repo"
    (repo / ".git").mkdir(parents=True)
    with pytest.raises(sign.SignError, match="outside any repository"):
        sign.genkey("dev", repo / "keys")
    assert not (repo / "keys" / "dev.pem").exists()


def test_the_local_signer_signs_digests_the_oracle_accepts(tmp_path):
    import hashlib

    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import ec

    signer = sign.make_signer("local:" + TEST_KEY)
    message = b"bytes Commander asks to have signed"
    der = signer.sign_digest(hashlib.sha256(message).digest())
    signer.public_key().verify(der, message, ec.ECDSA(hashes.SHA256()))


def test_an_unknown_signer_scheme_is_refused():
    with pytest.raises(sign.SignError, match="unknown signer 'kms'"):
        sign.make_signer("kms:projects/x/keys/y")


def test_the_test_key_is_denylisted():
    fp = sign.fingerprint(sign.make_signer(TEST_KEY).public_key())
    assert fp in sign.denylist()


def test_production_refuses_a_denylisted_key():
    signer = sign.make_signer(TEST_KEY)
    sign.check_profile(signer, "test-key")
    with pytest.raises(sign.SignError, match="production profile refuses this key"):
        sign.check_profile(signer, "production")


def test_production_refuses_before_anything_runs(tmp_path, monkeypatch):
    monkeypatch.setenv("COMMANDER", str(tmp_path / "no-such-commander"))
    out = tmp_path / "x.gbl"
    rc = sign.main(["sign", os.path.join(VECTORS, "tiny.s37"), "--key", TEST_KEY,
                    "--profile", "production", "--out", str(out)])  # fmt: skip
    assert rc == 1 and not out.exists()


TEST_SIGNER = os.path.join(HERE, "vectors", "test-signer.pub.pem")


class _PublicOnly:
    """A signer that holds the test signer's public key and refuses to sign: what reaches
    sign_digest is a profile that should have refused first."""

    def public_key(self):
        return gbl.load_public_key(Path(TEST_SIGNER).read_bytes())

    def sign_digest(self, digest):
        raise AssertionError("signed with a key the profile should refuse")


def test_production_refuses_the_test_signers_key(tmp_path, monkeypatch, capsys):
    assert sign.fingerprint(_PublicOnly().public_key()) in sign.denylist()
    monkeypatch.setattr(sign, "make_signer", lambda spec: _PublicOnly())
    data = tmp_path / "image.extsign"
    data.write_bytes(b"bytes to sign")
    out = tmp_path / "image.sig"
    rc = sign.main(["sign-file", str(data), "--key", "gcpkms:stand-in", "--profile", "production", "--out", str(out)])
    assert rc == 1 and not out.exists()
    assert "production profile refuses this key" in capsys.readouterr().err
    # The test-key profile, which is what the test signer signs, still takes it.
    sign.check_profile(_PublicOnly(), "test-key")


def test_pubkey_refuses_a_signer_the_profile_refuses(tmp_path, monkeypatch, capsys):
    # secure_build.sh asks for the header with --profile, so production builds nothing that
    # trusts a denylisted signer, the test signer's included.
    out = tmp_path / "nodescale_signing_key.h"
    assert sign.main(["pubkey", "--key", TEST_KEY, "--profile", "production", "--out", str(out)]) == 1
    assert not out.exists()
    monkeypatch.setattr(sign, "make_signer", lambda spec: _PublicOnly())
    assert sign.main(["pubkey", "--key", "gcpkms:stand-in", "--profile", "production", "--out", str(out)]) == 1
    assert not out.exists() and "production profile refuses this key" in capsys.readouterr().err
    assert sign.main(["pubkey", "--key", "gcpkms:stand-in", "--profile", "test-key", "--out", str(out)]) == 0
    # --profile holds for a public key given with --public too.
    capsys.readouterr()
    assert sign.main(["pubkey", "--public", TEST_SIGNER, "--profile", "production", "--out", str(out)]) == 1
    assert "production profile refuses this key" in capsys.readouterr().err
    assert sign.main(["pubkey", "--public", TEST_SIGNER, "--profile", "test-key", "--out", str(out)]) == 0


def test_production_accepts_a_fresh_key(tmp_path):
    folder = _key_dir(tmp_path)
    private, _ = sign.genkey("prod", folder)
    sign.check_profile(sign.make_signer(str(private)), "production")


def test_fingerprint_command_names_the_denylist(capsys):
    assert sign.main(["fingerprint", os.path.join(VECTORS, "test-key.pub.pem")]) == 0
    assert "denylisted" in capsys.readouterr().out


def test_pubkey_writes_the_signers_point_as_a_c_header(tmp_path):
    out = tmp_path / "nodescale_signing_key.h"
    assert sign.main(["pubkey", "--key", TEST_KEY, "--out", str(out)]) == 0
    text = out.read_text()
    key = gbl.load_public_key(Path(TEST_KEY).read_bytes())
    nums = key.public_numbers()
    body = text.split("NODESCALE_SIGNING_KEY_XY {", 1)[1].split("}", 1)[0]
    xy = bytes(int(t, 16) for t in body.replace("\\", " ").replace(",", " ").split())
    assert xy == nums.x.to_bytes(32, "big") + nums.y.to_bytes(32, "big")
    assert f'"{sign.fingerprint(key)}"' in text
    # The core's host tests compile the test key's header; it must be what pubkey writes.
    committed = Path(HERE).parents[1] / "core" / "tests" / "host" / "test_signing_key.h"
    assert committed.read_text() == text


def test_pubkey_from_a_public_key_writes_the_same_header(tmp_path):
    from_signer, from_public = tmp_path / "a.h", tmp_path / "b.h"
    assert sign.main(["pubkey", "--key", TEST_KEY, "--out", str(from_signer)]) == 0
    assert sign.main(["pubkey", "--public", os.path.join(VECTORS, "test-key.pub.pem"), "--out", str(from_public)]) == 0
    assert from_public.read_text() == from_signer.read_text()


def test_sign_file_signs_the_files_sha256_and_nothing_else(tmp_path):
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import ec

    data = tmp_path / "image.extsign"
    data.write_bytes(b"bytes Commander asks to have signed")
    out = tmp_path / "image.sig"
    assert sign.main(["sign-file", str(data), "--key", TEST_KEY, "--profile", "test-key", "--out", str(out)]) == 0
    key = gbl.load_public_key(Path(TEST_KEY).read_bytes())
    key.verify(out.read_bytes(), data.read_bytes(), ec.ECDSA(hashes.SHA256()))
    # The production profile refuses the denylisted key before it signs.
    refused = tmp_path / "refused.sig"
    assert sign.main(["sign-file", str(data), "--key", TEST_KEY, "--profile", "production", "--out", str(refused)]) == 1
    assert not refused.exists()


def test_sign_file_refuses_a_signer_whose_signature_does_not_verify(tmp_path):
    class Liar:
        def __init__(self):
            self._real = sign.make_signer(TEST_KEY)
            self._other = sign.make_signer(str(sign.genkey("other", _key_dir(tmp_path))[0]))

        def public_key(self):
            return self._real.public_key()

        def sign_digest(self, digest):
            return self._other.sign_digest(digest)

    data = tmp_path / "f"
    data.write_bytes(b"x")
    with pytest.raises(sign.SignError, match="does not verify"):
        sign._sign_file(Liar(), data, tmp_path / "f.sig")
    assert not (tmp_path / "f.sig").exists()


# ---------------------------------------------------------------- with Commander


def _commander():
    cmd = os.environ.get("COMMANDER") or shutil.which("commander")
    if not cmd:
        pytest.fail("no Simplicity Commander: set COMMANDER or put commander on PATH (--commander needs it)")
    return cmd


def _images():
    named = os.environ.get("NODESCALE_SIGN_IMAGES", "").split()
    return [os.path.join(VECTORS, "tiny.s37"), *named]


@pytest.mark.commander
@pytest.mark.parametrize("image", _images(), ids=os.path.basename)
def test_signs_an_image_the_oracle_accepts(tmp_path, image):
    _commander()
    folder = _key_dir(tmp_path)
    private, _ = sign.genkey("dev", folder)
    signer = sign.make_signer(str(private))
    out = tmp_path / "out" / (os.path.basename(image).removesuffix(".s37") + ".gbl")
    signed_s37, gbl_path = sign.sign_image(Path(image), signer, "test-key", out)
    data = gbl_path.read_bytes()
    gbl.verify(data, signer.public_key())
    assert signed_s37.exists()

    # One flipped byte, another key, and the unsigned GBL are all refused.
    flipped = bytearray(data)
    flipped[len(flipped) // 2] ^= 0x01
    with pytest.raises(gbl.GblError):
        gbl.verify(bytes(flipped), signer.public_key())
    other = sign.make_signer(TEST_KEY).public_key()
    with pytest.raises(gbl.GblError):
        gbl.verify(data, other)
    unsigned = tmp_path / "unsigned.gbl"
    shutil.copyfile(image, tmp_path / "image.s37")  # where a containerised Commander can see it
    subprocess.run([_commander(), "gbl", "create", "unsigned.gbl", "--app", "image.s37", "--compress", "lzma"],
                   check=True, capture_output=True, cwd=tmp_path)  # fmt: skip
    with pytest.raises(gbl.GblError, match="unsigned"):
        gbl.verify(unsigned.read_bytes(), signer.public_key())


@pytest.mark.commander
def test_signs_with_the_test_key_in_the_test_key_profile_only(tmp_path):
    _commander()
    signer = sign.make_signer(TEST_KEY)
    image = Path(VECTORS) / "tiny.s37"
    _, out = sign.sign_image(image, signer, "test-key", tmp_path / "t.gbl")
    gbl.verify(out.read_bytes(), signer.public_key())
    with pytest.raises(sign.SignError, match="production"):
        sign.sign_image(image, signer, "production", tmp_path / "p.gbl")
    assert not (tmp_path / "p.gbl").exists()


@pytest.mark.commander
def test_the_split_stages_make_what_sign_makes(tmp_path):
    """extsign, sign-file, extsign-gbl, sign-file, finish: a GBL gbl.py accepts, with no signer
    in any stage that runs Commander."""
    _commander()
    private, _ = sign.genkey("dev", _key_dir(tmp_path))
    public = _key_dir(tmp_path) / "dev.pub.pem"
    work = tmp_path / "work"
    image = os.path.join(VECTORS, "tiny.s37")
    run = sign.main
    assert run(["extsign", image, "--work", str(work)]) == 0
    assert run(["sign-file", str(work / "image.extsign"), "--key", str(private), "--profile", "test-key",
                "--out", str(work / "image.sig")]) == 0  # fmt: skip
    assert run(["extsign-gbl", "--work", str(work), "--public", str(public)]) == 0
    assert run(["sign-file", str(work / "image.gbl.extsign"), "--key", str(private), "--profile", "test-key",
                "--out", str(work / "gbl.sig")]) == 0  # fmt: skip
    out = tmp_path / "out" / "tiny-test-key.gbl"
    assert run(["finish", "--work", str(work), "--public", str(public), "--out", str(out)]) == 0
    gbl.verify(out.read_bytes(), gbl.load_public_key(public.read_bytes()))
    assert (tmp_path / "out" / "tiny-test-key-secureboot.s37").exists()


@pytest.mark.commander
def test_the_split_stages_refuse_a_signature_from_another_key(tmp_path):
    _commander()
    sign.genkey("dev", _key_dir(tmp_path))
    public = _key_dir(tmp_path) / "dev.pub.pem"
    work = tmp_path / "work"
    assert sign.main(["extsign", os.path.join(VECTORS, "tiny.s37"), "--work", str(work)]) == 0
    # The test key signs; the build was given dev's public key: Commander's check refuses it.
    assert sign.main(["sign-file", str(work / "image.extsign"), "--key", TEST_KEY, "--profile", "test-key",
                      "--out", str(work / "image.sig")]) == 0  # fmt: skip
    assert sign.main(["extsign-gbl", "--work", str(work), "--public", str(public)]) == 1
    assert not (work / "image.gbl.extsign").exists()
