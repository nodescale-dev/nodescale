#!/usr/bin/env python3
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""sign.py: sign firmware images for secure boot and signed upgrade, through a swappable signer.

    sign.py genkey [--name dev] [--dir ~/.config/nodescale/keys]
    sign.py sign <image.s37> --key <signer> --profile <test-key|production> --out <file.gbl>
    sign.py fingerprint <key.pem>
    sign.py pubkey (--key <signer> | --public <public.pem>) [--profile <profile>] --out <header.h>

    sign.py extsign <image.s37> --work <dir>
    sign.py sign-file <file> --key <signer> --profile <test-key|production> --out <file.sig>
    sign.py extsign-gbl --work <dir> --public <public.pem>
    sign.py finish --work <dir> --public <public.pem> --out <file.gbl>

genkey makes an ECDSA P-256 signing key for one developer, outside any repository: the private
key (mode 0600, in a folder of mode 0700), its public key, and the token file that the vendor's
Commander writes to a test board's top flash page so its bootloader trusts the key
(`commander flash --tokengroup znet --tokenfile <name>.tokens.txt`). It prints the paths and
the key's fingerprint, never the key.

sign signs a core or radio image (the `.s37` a build writes) twice, the way a secure-boot
bootloader checks it: the image itself, which the bootloader checks every time it starts it, and
the GBL upgrade file that carries it. Both go through Commander's external-signing flow, so the
key never reaches Commander, only the signer:

1. `commander convert <image> --secureboot --extsign` writes the bytes to sign;
2. the signer signs them; `commander convert <image> --secureboot --signature <sig> --verify`
   writes the signed image (`<out stem>-secureboot.s37`, for flashing over SWD);
3. `commander gbl create --app <signed image> --compress lzma --extsign` writes the GBL's bytes
   to sign;
4. the signer signs them; `commander gbl sign --signature <sig> --verify` writes the GBL.

The result is then checked by `gbl.py`, which shares no code with this tool. The production
profile refuses a key whose fingerprint is on `signing-denylist.txt`: the repository's test key,
any other key that has been public, and the test signer's key, which signs test-key images only.

The last four split `sign` so that whatever holds the signer runs no other tool: extsign,
extsign-gbl and finish drive Commander in a work folder and need only the public key; sign-file
signs one file's SHA-256 and runs nothing else. The order is extsign, sign-file
(image.extsign to image.sig), extsign-gbl, sign-file (image.gbl.extsign to gbl.sig), finish;
`sign` runs the same stages in one process.

A signer is anything with `public_key()` and `sign_digest(sha256_digest) -> DER signature`
(the `Signer` protocol below). `--key` names one:

- a path, or `local:<path>`: a PEM private key on this machine;
- `gcpkms:projects/<p>/locations/<l>/keyRings/<r>/cryptoKeys/<k>/cryptoKeyVersions/<v>`: a key
  version in Google Cloud KMS (EC_SIGN_P256_SHA256), which never leaves KMS. It needs the
  packages pinned in deploy/release/requirements-kms.txt
  (`pip install --require-hashes -r deploy/release/requirements-kms.txt`) and Application
  Default Credentials: `gcloud auth application-default login` on a workstation, the workload
  identity file google-github-actions/auth writes in GitHub Actions.

A signer for another KMS or an HSM implements the same two methods and adds its scheme to
`make_signer`; nothing else changes.

Commander comes from the COMMANDER variable, else `commander` on PATH. Every file Commander
reads or writes sits in a work folder beside --out, so a Commander that runs in a container
needs only that folder mounted.

Exits 0 on success, 1 on a failure (the reason on stderr), 2 on a usage error.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any, Protocol

from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec, utils

sys.path.insert(0, str(Path(__file__).resolve().parent))
import gbl  # noqa: E402

TOOLS = Path(__file__).resolve().parent
DENYLIST = TOOLS / "signing-denylist.txt"
DEFAULT_KEY_DIR = Path("~/.config/nodescale/keys")
PROFILES = ("test-key", "production")
KMS_REQUIREMENTS = "deploy/release/requirements-kms.txt"


class SignError(Exception):
    pass


# ---------------------------------------------------------------- signers


class Signer(Protocol):
    """What signs: anything that holds a P-256 key. This tool has two: a local key file
    (LocalKeySigner) and a key version in Google Cloud KMS (GcpKmsSigner), whose private key
    never leaves KMS. A signer whose key stays in another KMS or an HSM implements the same two
    methods and adds its scheme to make_signer."""

    def public_key(self) -> ec.EllipticCurvePublicKey: ...

    def sign_digest(self, digest: bytes) -> bytes:
        """An ECDSA P-256 signature (DER) over a SHA-256 digest."""
        ...


class LocalKeySigner:
    """A PEM private key in a file on this machine."""

    def __init__(self, path: Path):
        try:
            key = serialization.load_pem_private_key(path.read_bytes(), password=None)
        except (OSError, ValueError, TypeError) as e:
            raise SignError(f"cannot read the private key {path}: {e}") from None
        if not isinstance(key, ec.EllipticCurvePrivateKey) or not isinstance(key.curve, ec.SECP256R1):
            raise SignError(f"{path} is not an ECDSA P-256 private key")
        self._key = key
        self.path = path

    def public_key(self) -> ec.EllipticCurvePublicKey:
        return self._key.public_key()

    def sign_digest(self, digest: bytes) -> bytes:
        return self._key.sign(digest, ec.ECDSA(utils.Prehashed(hashes.SHA256())))


# A Cloud KMS key version's resource name, as Cloud KMS documents each part: a project id
# (a domain-scoped one holds a dot and a colon), a location, and key ring and key ids of 1 to 63
# letters, digits, "_" or "-", and a version number.
KMS_KEY_VERSION = re.compile(
    r"projects/[a-z0-9][a-z0-9.:-]{0,62}/locations/[a-z0-9-]{1,63}/keyRings/[A-Za-z0-9_-]{1,63}"
    r"/cryptoKeys/[A-Za-z0-9_-]{1,63}/cryptoKeyVersions/[1-9][0-9]{0,18}"
)
KMS_ALGORITHM = "EC_SIGN_P256_SHA256"


def _crc32c_table() -> list[int]:
    table = []
    for n in range(256):
        c = n
        for _ in range(8):
            c = (c >> 1) ^ 0x82F63B78 if c & 1 else c >> 1
        table.append(c)
    return table


_CRC32C = _crc32c_table()


def crc32c(data: bytes) -> int:
    """CRC32C (Castagnoli) of `data`, as Cloud KMS computes it: google_crc32c's when that
    package is installed, else this table's (the inputs are a digest, a signature, a PEM)."""
    try:
        import google_crc32c
    except ImportError:
        c = 0xFFFFFFFF
        for b in data:
            c = _CRC32C[(c ^ b) & 0xFF] ^ (c >> 8)
        return c ^ 0xFFFFFFFF
    return int(google_crc32c.value(data))


class GcpKmsSigner:
    """An EC_SIGN_P256_SHA256 key version in Google Cloud KMS. The key never leaves KMS: this
    asks KMS for the public key and for each signature.

    Every exchange is checked the way Cloud KMS documents for asymmetric signing: the request
    carries the digest's CRC32C, the response must say KMS received it intact
    (verified_digest_crc32c), name the key version asked for, and carry the signature's CRC32C;
    the public key's PEM must match its pem_crc32c. Credentials are Application Default
    Credentials. `client` replaces the KMS client (tests pass a fake), so google.cloud.kms is
    imported only when none is given.
    """

    def __init__(self, name: str, client: Any = None):
        if not KMS_KEY_VERSION.fullmatch(name):
            raise SignError(
                f"'{name}' is not a Cloud KMS key version: use gcpkms:projects/<p>/locations/<l>"
                "/keyRings/<r>/cryptoKeys/<k>/cryptoKeyVersions/<v>"
            )
        self.name = name
        if client is None:
            try:
                from google.cloud import kms
            except ImportError:
                raise SignError(
                    "the gcpkms signer needs google-cloud-kms: "
                    f"pip install --require-hashes -r {KMS_REQUIREMENTS}"
                ) from None
            try:
                client = kms.KeyManagementServiceClient()
            except Exception as e:  # google.auth's DefaultCredentialsError, a bad environment
                raise SignError(f"cannot make a Cloud KMS client: {e}") from None
        self._client = client
        self._public: ec.EllipticCurvePublicKey | None = None

    def public_key(self) -> ec.EllipticCurvePublicKey:
        if self._public is not None:
            return self._public
        try:
            response = self._client.get_public_key(request={"name": self.name})
        except Exception as e:  # google.api_core's GoogleAPICallError and its kin
            raise SignError(f"Cloud KMS get_public_key for {self.name} failed: {e}") from None
        algorithm = getattr(response.algorithm, "name", response.algorithm)
        if algorithm != KMS_ALGORITHM:
            raise SignError(f"{self.name} is a {algorithm} key: the signer needs {KMS_ALGORITHM}")
        if response.name != self.name:
            raise SignError(f"Cloud KMS answered for {response.name or 'no key version'}, not {self.name}")
        pem = response.pem.encode() if isinstance(response.pem, str) else bytes(response.pem)
        if response.pem_crc32c is None or int(response.pem_crc32c) != crc32c(pem):
            raise SignError("the public key Cloud KMS returned fails its CRC32C check: try again")
        try:
            key = serialization.load_pem_public_key(pem)
        except ValueError as e:
            raise SignError(f"Cloud KMS returned a public key this tool cannot read: {e}") from None
        if not isinstance(key, ec.EllipticCurvePublicKey) or not isinstance(key.curve, ec.SECP256R1):
            raise SignError(f"{self.name}'s public key is not an ECDSA P-256 key")
        self._public = key
        return key

    def sign_digest(self, digest: bytes) -> bytes:
        if len(digest) != 32:
            raise SignError("the gcpkms signer signs a SHA-256 digest (32 bytes)")
        request = {"name": self.name, "digest": {"sha256": digest}, "digest_crc32c": crc32c(digest)}
        try:
            response = self._client.asymmetric_sign(request=request)
        except Exception as e:  # google.api_core's GoogleAPICallError and its kin
            raise SignError(f"Cloud KMS asymmetric_sign with {self.name} failed: {e}") from None
        if not response.verified_digest_crc32c:
            raise SignError("Cloud KMS did not confirm the digest arrived intact: try again")
        if response.name != self.name:
            raise SignError(f"Cloud KMS signed with {response.name}, not {self.name}")
        signature = bytes(response.signature)
        if response.signature_crc32c is None or int(response.signature_crc32c) != crc32c(signature):
            raise SignError("the signature Cloud KMS returned fails its CRC32C check: try again")
        return signature


def make_signer(spec: str) -> Signer:
    """The signer `spec` names: a path, `local:<path>`, or `gcpkms:<key version name>`."""
    scheme, sep, rest = spec.partition(":")
    if sep and scheme == "local":
        return LocalKeySigner(Path(rest).expanduser())
    if sep and scheme == "gcpkms":
        return GcpKmsSigner(rest)
    if sep and len(scheme) > 1 and not Path(spec).expanduser().exists():
        raise SignError(
            f"unknown signer '{scheme}': this tool has the local-key signer (a path, or local:<path>)"
            " and gcpkms:<Cloud KMS key version>"
        )
    return LocalKeySigner(Path(spec).expanduser())


# ---------------------------------------------------------------- keys


def public_der(key: ec.EllipticCurvePublicKey) -> bytes:
    return key.public_bytes(serialization.Encoding.DER, serialization.PublicFormat.SubjectPublicKeyInfo)


def fingerprint(key: ec.EllipticCurvePublicKey) -> str:
    """SHA-256 of the public key's DER SubjectPublicKeyInfo, as hex: what the denylist holds."""
    return hashlib.sha256(public_der(key)).hexdigest()


def denylist() -> dict[str, str]:
    """Fingerprint to reason, from signing-denylist.txt."""
    out = {}
    for line in DENYLIST.read_text().splitlines():
        line = line.strip()
        if line and not line.startswith("#"):
            fp, _, why = line.partition(" ")
            out[fp.lower()] = why.strip()
    return out


def token_file(key: ec.EllipticCurvePublicKey) -> str:
    """Commander's token file for the bootloader's top-page key (big-endian X and Y)."""
    n = key.public_numbers()
    return (
        "# The signing key's public half, for the bootloader's top flash page:\n"
        "#   commander flash --tokengroup znet --tokenfile <this file>\n"
        f"MFG_SIGNED_BOOTLOADER_KEY_X : {n.x:064X}\n"
        f"MFG_SIGNED_BOOTLOADER_KEY_Y : {n.y:064X}\n"
    )


def _inside_git_tree(path: Path) -> Path | None:
    for p in [path, *path.parents]:
        if (p / ".git").exists():
            return p
    return None


def genkey(name: str, folder: Path) -> tuple[Path, str]:
    folder = folder.expanduser().resolve()
    repo = _inside_git_tree(folder)
    if repo is not None:
        raise SignError(f"{folder} is inside the repository at {repo}: keep keys outside any repository")
    folder.mkdir(mode=0o700, parents=True, exist_ok=True)
    os.chmod(folder, 0o700)
    private = folder / f"{name}.pem"
    if private.exists():
        raise SignError(f"{private} already exists: choose another --name, or remove it yourself")
    key = ec.generate_private_key(ec.SECP256R1())
    pem = key.private_bytes(
        serialization.Encoding.PEM,
        serialization.PrivateFormat.TraditionalOpenSSL,
        serialization.NoEncryption(),
    )
    fd = os.open(private, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "wb") as f:
        f.write(pem)
    pub = key.public_key()
    (folder / f"{name}.pub.pem").write_bytes(
        pub.public_bytes(serialization.Encoding.PEM, serialization.PublicFormat.SubjectPublicKeyInfo)
    )
    (folder / f"{name}.tokens.txt").write_text(token_file(pub))
    return private, fingerprint(pub)


# ---------------------------------------------------------------- Commander


def commander() -> str:
    cmd = os.environ.get("COMMANDER") or shutil.which("commander")
    if not cmd:
        raise SignError("no Simplicity Commander: set COMMANDER, or put commander on PATH")
    return cmd


def _run(cmd: str, *args: str, cwd: Path) -> None:
    r = subprocess.run([cmd, *args], cwd=cwd, capture_output=True, text=True)
    out = (r.stdout + r.stderr).strip()
    if r.returncode != 0 or "ERROR" in out:
        last = "\n".join(out.splitlines()[-5:])
        raise SignError(f"commander {' '.join(args[:2])} failed:\n{last}")


def _sign_file(signer: Signer, path: Path, sig: Path) -> None:
    """Sign the SHA-256 of `path`'s bytes into `sig`, after checking the signature with the
    signer's public key, so a signer that answers wrongly fails here."""
    data = path.read_bytes()
    der = signer.sign_digest(hashlib.sha256(data).digest())
    try:
        signer.public_key().verify(der, data, ec.ECDSA(hashes.SHA256()))
    except InvalidSignature:
        raise SignError(f"the signer's signature over {path.name} does not verify with its own key") from None
    sig.write_bytes(der)


def _pem(key: ec.EllipticCurvePublicKey) -> bytes:
    return key.public_bytes(serialization.Encoding.PEM, serialization.PublicFormat.SubjectPublicKeyInfo)


# The stages of signing one image, each in a work folder that holds every file Commander reads
# or writes. The signer acts between them, on the file each stage leaves to sign:
#
#   stage_boot    image.s37                   -> image.extsign       (signed into image.sig)
#   stage_gbl     image.s37, image.sig        -> signed.s37, image.gbl.extsign (into gbl.sig)
#   stage_finish  image.gbl.extsign, gbl.sig  -> signed.gbl, checked by gbl.py
#
# sign_image runs all three with the signer in one process. A signer kept apart from Commander
# (a job that holds a signing credential and runs no other tool) runs them as the extsign,
# sign-file, extsign-gbl and finish commands.


def stage_boot(image: Path, work: Path) -> Path:
    """Copy the core image into `work`; return the bytes to sign for secure boot."""
    if not image.is_file():
        raise SignError(f"no image at {image}")
    work.mkdir(parents=True, exist_ok=True)
    (work / "image.s37").write_bytes(image.read_bytes())
    _run(commander(), "convert", "image.s37", "--secureboot", "--extsign", "-o", "image.extsign", cwd=work)
    return work / "image.extsign"


def stage_gbl(work: Path, key: ec.EllipticCurvePublicKey) -> Path:
    """Put image.sig into the image (Commander checks it with `key`); return the GBL's bytes to sign."""
    cmd = commander()
    (work / "key.pub.pem").write_bytes(_pem(key))
    _run(cmd, "convert", "image.s37", "--secureboot", "--signature", "image.sig",
         "--verify", "key.pub.pem", "-o", "signed.s37", cwd=work)  # fmt: skip
    _run(cmd, "gbl", "create", "image.gbl", "--app", "signed.s37", "--compress", "lzma", "--extsign", cwd=work)
    return work / "image.gbl.extsign"


def stage_finish(work: Path, key: ec.EllipticCurvePublicKey, out: Path) -> tuple[Path, Path]:
    """Put gbl.sig into the GBL, check it with gbl.py, and move the results beside `out`."""
    (work / "key.pub.pem").write_bytes(_pem(key))
    _run(commander(), "gbl", "sign", "image.gbl.extsign", "--signature", "gbl.sig",
         "--verify", "key.pub.pem", "-o", "signed.gbl", cwd=work)  # fmt: skip
    try:
        gbl.verify((work / "signed.gbl").read_bytes(), key)
    except gbl.GblError as e:
        raise SignError(f"Commander's output fails the independent check: {e}") from None
    out = out.resolve()
    out.parent.mkdir(parents=True, exist_ok=True)
    signed_s37 = out.with_name(out.stem + "-secureboot.s37")
    shutil.move(work / "signed.s37", signed_s37)
    shutil.move(work / "signed.gbl", out)
    return signed_s37, out


def check_profile(signer: Signer, profile: str) -> None:
    check_profile_key(signer.public_key(), profile)


def check_profile_key(key: ec.EllipticCurvePublicKey, profile: str) -> None:
    """Refuse `key` under `profile`: the production profile refuses every key on the denylist."""
    if profile not in PROFILES:
        raise SignError(f"profile '{profile}': use {' or '.join(PROFILES)}")
    fp = fingerprint(key)
    why = denylist().get(fp)
    if why is not None and profile == "production":
        raise SignError(f"the production profile refuses this key ({fp[:16]}…): {why}")


def sign_image(image: Path, signer: Signer, profile: str, out: Path) -> tuple[Path, Path]:
    """Sign `image` for secure boot and as a GBL; returns the signed .s37 and the .gbl."""
    check_profile(signer, profile)
    if not image.is_file():
        raise SignError(f"no image at {image}")
    out = out.resolve()
    out.parent.mkdir(parents=True, exist_ok=True)
    key = signer.public_key()
    with tempfile.TemporaryDirectory(prefix=".sign-", dir=out.parent) as tmp:
        work = Path(tmp)
        _sign_file(signer, stage_boot(image, work), work / "image.sig")
        _sign_file(signer, stage_gbl(work, key), work / "gbl.sig")
        return stage_finish(work, key, out)


def c_header(key: ec.EllipticCurvePublicKey) -> str:
    """The public key as a C header: the point's X then Y, as crypto_port.h takes it.

    A secure core build compiles it in to check coprocessor images before it
    updates the coprocessor (core/ota/gbl_verify.h); secure_build.sh writes it from the signer
    the build will sign with, so the two cannot differ.
    """
    nums = key.public_numbers()
    xy = nums.x.to_bytes(32, "big") + nums.y.to_bytes(32, "big")
    rows = [", ".join(f"0x{b:02x}" for b in xy[i : i + 8]) for i in range(0, 64, 8)]
    body = ",  \\\n    ".join(rows)
    return (
        "/* Generated by python/tools/sign.py pubkey: the public key this build's images are\n"
        " * signed with, X then Y (crypto_port.h). */\n"
        "#ifndef NODESCALE_SIGNING_KEY_H\n"
        "#define NODESCALE_SIGNING_KEY_H\n"
        f'#define NODESCALE_SIGNING_KEY_FINGERPRINT "{fingerprint(key)}"\n'
        f"#define NODESCALE_SIGNING_KEY_XY {{ \\\n    {body} }}\n"
        "#endif\n"
    )


# ---------------------------------------------------------------- command line


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Sign firmware images through a swappable signer.")
    sub = ap.add_subparsers(dest="cmd", required=True)
    g = sub.add_parser("genkey", help="make a per-developer signing key outside any repository")
    g.add_argument("--name", default="dev")
    g.add_argument("--dir", type=Path, default=DEFAULT_KEY_DIR)
    s = sub.add_parser("sign", help="sign an image for secure boot and as a GBL")
    s.add_argument("image", type=Path)
    s.add_argument("--key", required=True, help="the signer: a private key's path, local:<path>, or gcpkms:<Cloud KMS key version>")
    s.add_argument("--profile", required=True, choices=PROFILES)
    s.add_argument("--out", required=True, type=Path, help="the signed GBL to write")
    f = sub.add_parser("fingerprint", help="print a key's fingerprint and whether it is denylisted")
    f.add_argument("key", type=Path)
    p = sub.add_parser("pubkey", help="write a signer's public key as a C header")
    pk = p.add_mutually_exclusive_group(required=True)
    pk.add_argument("--key", help="the signer: a private key's path, local:<path>, or gcpkms:<Cloud KMS key version>")
    pk.add_argument("--public", type=Path, help="the signer's public key (PEM), for a build that does not sign")
    p.add_argument("--out", required=True, type=Path, help="the header to write")
    p.add_argument("--profile", choices=PROFILES, help="refuse a signer this profile refuses, before anything is built")
    e = sub.add_parser("extsign", help="stage 1 of a split signing: the bytes to sign for secure boot")
    e.add_argument("image", type=Path)
    e.add_argument("--work", required=True, type=Path, help="the work folder (image.extsign is written there)")
    f2 = sub.add_parser("sign-file", help="sign the SHA-256 of a file's bytes (DER), and nothing else")
    f2.add_argument("file", type=Path)
    f2.add_argument("--key", required=True, help="the signer: a private key's path, local:<path>, or gcpkms:<Cloud KMS key version>")
    f2.add_argument("--profile", required=True, choices=PROFILES)
    f2.add_argument("--out", required=True, type=Path, help="the signature to write")
    eg = sub.add_parser("extsign-gbl", help="stage 2: put image.sig in the image; the GBL's bytes to sign")
    eg.add_argument("--work", required=True, type=Path)
    eg.add_argument("--public", required=True, type=Path, help="the signer's public key (PEM)")
    fi = sub.add_parser("finish", help="stage 3: put gbl.sig in the GBL, check it, write --out and its -secureboot.s37")
    fi.add_argument("--work", required=True, type=Path)
    fi.add_argument("--public", required=True, type=Path, help="the signer's public key (PEM)")
    fi.add_argument("--out", required=True, type=Path, help="the signed GBL to write")
    args = ap.parse_args(argv)

    try:
        if args.cmd == "genkey":
            private, fp = genkey(args.name, args.dir)
            print(f"sign: key {private} (mode 0600), public key and token file beside it")
            print(f"sign: fingerprint {fp}")
        elif args.cmd == "sign":
            signer = make_signer(args.key)
            signed_s37, out = sign_image(args.image, signer, args.profile, args.out)
            print(f"sign: {out} and {signed_s37} ({args.profile}, key {fingerprint(signer.public_key())[:16]}…)")
        elif args.cmd == "pubkey":
            if args.public is not None:
                key = gbl.load_public_key(args.public.read_bytes())
            else:
                key = make_signer(args.key).public_key()
            if args.profile is not None:
                check_profile_key(key, args.profile)
            args.out.write_text(c_header(key))
            print(f"sign: public key {fingerprint(key)[:16]}… written to {args.out}")
        elif args.cmd == "extsign":
            print(f"sign: {stage_boot(args.image, args.work)} to sign")
        elif args.cmd == "sign-file":
            signer = make_signer(args.key)
            check_profile(signer, args.profile)
            _sign_file(signer, args.file, args.out)
            print(f"sign: {args.out} ({args.profile}, key {fingerprint(signer.public_key())[:16]}…)")
        elif args.cmd == "extsign-gbl":
            print(f"sign: {stage_gbl(args.work, gbl.load_public_key(args.public.read_bytes()))} to sign")
        elif args.cmd == "finish":
            signed_s37, out = stage_finish(args.work, gbl.load_public_key(args.public.read_bytes()), args.out)
            print(f"sign: {out} and {signed_s37}")
        else:
            key = gbl.load_public_key(args.key.read_bytes())
            fp = fingerprint(key)
            why = denylist().get(fp)
            print(fp + (f"  denylisted: {why}" if why else ""))
    except (SignError, gbl.GblError, OSError) as e:
        print(f"sign: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
