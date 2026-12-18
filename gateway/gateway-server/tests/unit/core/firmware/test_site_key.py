# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The gateway's site key: a P-256 key in its own key store, signing bundles in the node's form."""

from __future__ import annotations

import hashlib
import stat
from pathlib import Path

import pytest
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec

from src.core import signing
from src.core.firmware.rules.bundle_rules import parse_bundle, sign_bundle
from src.core.firmware.site_key import (
    DENYLISTED_SITE_KEYS,
    KEY_ALGORITHMS,
    SITE_KEY_PURPOSE,
    PublicSiteKeyError,
    site_public,
    site_signer,
)
from src.infrastructure.auth.key_store import KeyStore

pytestmark = pytest.mark.unit

_ROOT = Path(__file__).resolve().parents[6]  # the framework root
_VECTORS = _ROOT / "shared" / "bundle" / "vectors"
_DENYLIST = _ROOT / "firmware" / "python" / "tools" / "signing-denylist.txt"
_TEST_SIGNER = _ROOT / "firmware" / "python" / "tests" / "vectors" / "test-signer.pub.pem"


def _store(folder: Path) -> KeyStore:
    return KeyStore(folder, "gw", algorithms=KEY_ALGORITHMS)


def test_the_site_key_is_p256_made_once_and_kept_private(tmp_path: Path) -> None:
    folder = tmp_path / "keys"
    sign = site_signer(_store(folder))
    assert not (folder / f"{SITE_KEY_PURPOSE}.key").exists()  # made when first asked to sign, not before
    digest = hashlib.sha256(b"a bundle").digest()
    signature = sign(digest)
    path = folder / f"{SITE_KEY_PURPOSE}.key"
    assert stat.S_IMODE(path.stat().st_mode) == 0o600
    point = _store(folder).signing_key(SITE_KEY_PURPOSE).public_bytes()[1:]  # a restart reads the same key
    assert signing.verify_digest(point, digest, signature)
    assert signing.verify_digest(point, digest, site_signer(_store(folder))(digest))


def _store_holding(folder: Path, label: bytes) -> KeyStore:
    """A key store whose site key is the one the vectors derive from ``label``."""
    scalar = int.from_bytes(hashlib.sha256(label).digest(), "big")
    folder.mkdir(mode=0o700)
    key_file = folder / f"{SITE_KEY_PURPOSE}.key"
    key_file.write_bytes(signing.private_key_pem(ec.derive_private_key(scalar, ec.SECP256R1())))
    key_file.chmod(0o600)
    return _store(folder)


def test_a_bundle_the_site_key_signs_verifies_as_the_node_checks_it(tmp_path: Path) -> None:
    """The vectors' site key, put in the store, signs the unsigned vector into one the node accepts."""
    store = _store_holding(tmp_path / "keys", b"nodescale bundle vectors: site key")
    point = store.signing_key(SITE_KEY_PURPOSE).public_bytes()[1:]
    assert point.hex() == (_VECTORS / "site-key.hex").read_text().strip()

    # The vectors' own signed bundle verifies against the key the store holds ...
    reference = parse_bundle((_VECTORS / "signed.fpk").read_bytes())
    assert signing.verify_digest(point, bytes.fromhex(reference.sha256), reference.signature)
    # ... and so does the gateway's signed form of the unsigned one: the same files, under the same key.
    blob = sign_bundle((_VECTORS / "unsigned.fpk").read_bytes(), site_signer(store, allow_public_key=True))
    signed = parse_bundle(blob)
    assert signed.sig == reference.sig == 1
    assert (signed.bundle_id, signed.files) == (reference.bundle_id, reference.files)
    assert signing.verify_digest(point, bytes.fromhex(signed.sha256), signed.signature)


@pytest.mark.parametrize("label", [b"nodescale bundle vectors: site key", b"nodescale bundle vectors: another key"])
def test_a_site_key_whose_private_half_is_public_is_refused(tmp_path: Path, label: bytes) -> None:
    """The vectors' keys are derived from text in the repository, so a gateway never signs or shares one."""
    store = _store_holding(tmp_path / "keys", label)
    with pytest.raises(PublicSiteKeyError, match="private half is public"):
        site_signer(store)(hashlib.sha256(b"a bundle").digest())
    with pytest.raises(PublicSiteKeyError):
        site_public(store)


def test_the_refused_keys_are_the_signing_tools_denylist() -> None:
    """All but the test signer's key, whose private half is not public but never leaves its KMS."""
    listed = {
        line.split(" ", 1)[0].lower()
        for line in _DENYLIST.read_text().splitlines()
        if line.strip() and not line.startswith("#")
    }
    test_signer = signing.fingerprint(serialization.load_pem_public_key(_TEST_SIGNER.read_bytes()))
    assert test_signer in listed
    assert set(DENYLISTED_SITE_KEYS) == listed - {test_signer}
