# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The gateway's site key: the P-256 key a secure node checks an app bundle against.

The gateway makes it the first time it signs a bundle, keeps it in its own key
store (one file per purpose, readable by the gateway alone) and never serves
its private half. This module names the key and turns the store into the
signer the upload command takes; it imports nothing beyond the standard
library and the pure signing module, so a router may take the signer without
reaching the rest of the firmware context.
"""

from __future__ import annotations

from typing import TYPE_CHECKING, Any, Literal, Protocol

from src.core import signing

if TYPE_CHECKING:
    from collections.abc import Callable, Mapping

#: The key store purpose of the gateway's site key.
SITE_KEY_PURPOSE = "site"

#: The key store's algorithm for each purpose that is not Ed25519.
KEY_ALGORITHMS: Mapping[str, Literal["ed25519", "p256"]] = {SITE_KEY_PURPOSE: "p256"}


#: Site keys the gateway refuses to sign with, because their private half is public: anyone
#: could sign a bundle a node that trusts one installs. The same fingerprints as the firmware
#: signing tools' denylist (``firmware/python/tools/signing-denylist.txt``), which a test holds
#: this to, but for the test signer's key: its private half never leaves its KMS, so it can
#: never be a gateway's site key. The gateway image does not carry the firmware tools.
DENYLISTED_SITE_KEYS: Mapping[str, str] = {
    "1a7056b7ab436f12a439ff81470608281493dc86ff208a0f4d130330cf4dc73c": "the GBL vectors' committed test key",
    "75046b048b694fb62dd491496151ced1907fdd2f6a7748c12cd96caa2f7b20fa": "the bundle vectors' earlier site key",
    "9ace50885fb473b9ba014b51695a9f9d959de3c868a77addba0b73bd8169616a": "the bundle vectors' earlier other key",
    "267fdcc940cd35d9b1309ccee0010ddfe51e93fc6ee1bba1edadff43bb56e54e": "the bundle vectors' site key",
    "083342506a8a580e632eaeabc637fd4bc23bc02412a376e96fd744e65746b719": "the bundle vectors' other key",
}


class PublicSiteKeyError(Exception):
    """The key store's site key is one whose private half is public."""


class _DigestSigner(Protocol):
    private_key: Any

    def sign_digest(self, digest: bytes) -> bytes: ...


class SiteKeyStore(Protocol):
    """The part of the gateway's key store that signing bundles uses."""

    def signing_key(self, purpose: str) -> _DigestSigner: ...


def _site_key(key_store: SiteKeyStore, *, allow_public_key: bool) -> _DigestSigner:
    """The store's site key, made on first use; refused when its private half is public."""
    key = key_store.signing_key(SITE_KEY_PURPOSE)
    why = DENYLISTED_SITE_KEYS.get(signing.fingerprint(key.private_key))
    if why is not None and not allow_public_key:
        raise PublicSiteKeyError(
            f"the site key is {why}, whose private half is public; remove the key store's "
            f"{SITE_KEY_PURPOSE}.key so the gateway makes a new one"
        )
    return key


def site_signer(key_store: SiteKeyStore, *, allow_public_key: bool = False) -> Callable[[bytes], bytes]:
    """Sign a SHA-256 digest with the gateway's site key (r then s), making the key on first use.

    A key on the denylist is refused when signing; ``allow_public_key`` is for tests that sign
    with a published test key on purpose.
    """

    def sign_digest(digest: bytes) -> bytes:
        return _site_key(key_store, allow_public_key=allow_public_key).sign_digest(digest)

    return sign_digest


def site_public(key_store: SiteKeyStore) -> tuple[bytes, str]:
    """The site key's public point (X then Y) and fingerprint, making the key on first use.

    A key on the denylist is refused, so no node is ever given one to trust.
    """
    private_key = _site_key(key_store, allow_public_key=False).private_key
    return signing.public_point(private_key), signing.fingerprint(private_key)


def join_line(point: bytes) -> str:
    """The line a secure node is given at its USB console so it trusts this site key."""
    return f"site key {point.hex()}"
