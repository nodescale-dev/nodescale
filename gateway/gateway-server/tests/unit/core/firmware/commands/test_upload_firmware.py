# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Unit tests for upload_firmware command."""

from __future__ import annotations

import pytest

from src.core.firmware.constants import GBL_HEADER_MAGIC
from src.core.firmware.use_cases.commands.upload_firmware import (
    FirmwareStorageError,
    FirmwareUploadError,
    parse_firmware_filename,
    upload_firmware,
)

pytestmark = pytest.mark.unit


def _make_valid_chunk(size: int = 64) -> bytes:
    """Return a byte chunk with a valid GBL header magic followed by padding."""
    return GBL_HEADER_MAGIC + b"\x00" * (size - len(GBL_HEADER_MAGIC))


class _FakeUploadFile:
    """Minimal async UploadFile stub."""

    def __init__(self, filename: str, chunks: list[bytes]) -> None:
        self.filename = filename
        self._chunks = iter(chunks)

    async def read(self, _size: int = -1) -> bytes:
        try:
            return next(self._chunks)
        except StopIteration:
            return b""


class TestParseFilename:
    def test_valid_filename_returns_processor_and_version(self):
        result = parse_firmware_filename("main-v1_2.gbl")
        assert result == ("main", "1.2")

    def test_invalid_filename_returns_none(self):
        assert parse_firmware_filename("random_file.bin") is None


class TestUploadFirmwareCommand:
    @pytest.mark.asyncio
    async def test_missing_filename_raises_upload_error(self, tmp_path):
        """upload_firmware raises FirmwareUploadError when filename is empty."""
        file = _FakeUploadFile(filename="", chunks=[])
        with pytest.raises(FirmwareUploadError, match="Filename is required"):
            await upload_firmware(
                file=file,
                overwrite=False,
                content_length_header=None,
                tftp_root_str=str(tmp_path),
                max_size_mb=10,
                min_disk_margin_mb=50,
                max_stored_per_processor=5,
            )

    @pytest.mark.asyncio
    async def test_invalid_gbl_header_raises_upload_error(self, tmp_path):
        """upload_firmware raises FirmwareUploadError when GBL header magic is wrong."""
        bad_chunk = b"\x00" * 128  # no magic
        # Use a large fake chunk so size check passes
        large_bad_chunk = bad_chunk * 400  # 51 200 bytes > FIRMWARE_MIN_FILE_SIZE_BYTES
        file = _FakeUploadFile(filename="main-v1_2.gbl", chunks=[large_bad_chunk, b""])
        with pytest.raises(FirmwareUploadError, match="valid GBL"):
            await upload_firmware(
                file=file,
                overwrite=False,
                content_length_header=None,
                tftp_root_str=str(tmp_path),
                max_size_mb=10,
                min_disk_margin_mb=0,
                max_stored_per_processor=5,
            )

    @pytest.mark.asyncio
    async def test_valid_upload_returns_success_response(self, tmp_path):
        """A well-formed GBL upload with a valid header returns filename + processor."""
        chunk = _make_valid_chunk(64) * 1024  # 64 KB — above min size (32 B)
        file = _FakeUploadFile(filename="main-v2_0.gbl", chunks=[chunk, b""])

        result = await upload_firmware(
            file=file,
            overwrite=False,
            content_length_header=None,
            tftp_root_str=str(tmp_path),
            max_size_mb=10,
            min_disk_margin_mb=0,
            max_stored_per_processor=10,
        )

        assert result.filename == "main-v2_0.gbl"
        assert result.processor == "main"
        assert result.version == "2.0"
        assert result.size_bytes == len(chunk)
        assert len(result.checksum) == 64  # SHA-256 hex


async def _upload_bundle(tmp_path, filename: str, blob: bytes, *, max_stored: int = 10):
    from src.core.firmware.use_cases.commands.upload_firmware import upload_firmware as run

    return await run(
        file=_FakeUploadFile(filename=filename, chunks=[blob, b""]),
        overwrite=False,
        content_length_header=None,
        tftp_root_str=str(tmp_path),
        max_size_mb=10,
        min_disk_margin_mb=0,
        max_stored_per_processor=max_stored,
    )


class TestUploadBundle:
    """A .fpk upload is an application bundle: library processor "app", version "<app>@<version>"."""

    @pytest.mark.asyncio
    async def test_valid_bundle_is_stored_under_its_name(self, tmp_path):
        from src.testing.bundles import make_bundle

        blob = make_bundle("envsensor", "0.3.0")
        result = await _upload_bundle(tmp_path, "envsensor-0.3.0.fpk", blob)
        assert result.processor == "app"
        assert result.version == "envsensor@0.3.0"
        assert result.filename == "envsensor-0.3.0.fpk"
        assert (tmp_path / "envsensor-0.3.0.fpk").read_bytes() == blob

    @pytest.mark.asyncio
    async def test_bad_magic_is_refused(self, tmp_path):
        from src.testing.bundles import make_bundle

        with pytest.raises(FirmwareUploadError, match="FPK1"):
            await _upload_bundle(tmp_path, "envsensor-0.3.0.fpk", b"NOPE" + make_bundle()[4:])
        assert list(tmp_path.iterdir()) == []

    @pytest.mark.asyncio
    async def test_bad_hash_is_refused(self, tmp_path):
        from src.testing.bundles import make_bundle

        blob = bytearray(make_bundle())
        blob[-33] ^= 0x01
        with pytest.raises(FirmwareUploadError, match="SHA-256"):
            await _upload_bundle(tmp_path, "envsensor-0.3.0.fpk", bytes(blob))
        assert list(tmp_path.iterdir()) == []

    @pytest.mark.asyncio
    async def test_name_must_match_the_header(self, tmp_path):
        from src.testing.bundles import make_bundle

        with pytest.raises(FirmwareUploadError, match="does not match its header") as excinfo:
            await _upload_bundle(tmp_path, "envsensor-0.4.0.fpk", make_bundle("envsensor", "0.3.0"))
        assert excinfo.value.http_status == 400
        assert "envsensor-0.3.0.fpk" in excinfo.value.detail
        assert list(tmp_path.iterdir()) == []

    @pytest.mark.asyncio
    async def test_bad_bundle_filename(self, tmp_path):
        from src.testing.bundles import make_bundle

        with pytest.raises(FirmwareUploadError, match="Invalid bundle filename"):
            await _upload_bundle(tmp_path, "env-sensor-0.3.0.fpk.fpk", make_bundle())

    @pytest.mark.asyncio
    async def test_bundles_count_against_their_own_limit(self, tmp_path):
        from src.testing.bundles import make_bundle

        (tmp_path / "main-v1_0.gbl").write_bytes(b"x")
        await _upload_bundle(tmp_path, "envsensor-0.3.0.fpk", make_bundle("envsensor", "0.3.0"), max_stored=1)
        with pytest.raises(FirmwareUploadError, match="'app' reached"):
            await _upload_bundle(tmp_path, "envsensor-0.4.0.fpk", make_bundle("envsensor", "0.4.0"), max_stored=1)


class TestSignedForm:
    """With the site key's signer, every accepted bundle is also written signed, as ``.sfpk``."""

    @staticmethod
    def _key():
        from src.core import signing

        return signing.generate_private_key()

    @staticmethod
    async def _upload(tmp_path, blob, key, *, overwrite=False, filename="envsensor-0.3.0.fpk"):
        from functools import partial

        from src.core import signing

        return await upload_firmware(
            file=_FakeUploadFile(filename=filename, chunks=[blob, b""]),
            overwrite=overwrite,
            content_length_header=None,
            tftp_root_str=str(tmp_path),
            max_size_mb=10,
            min_disk_margin_mb=0,
            max_stored_per_processor=10,
            sign_digest=partial(signing.sign_digest, key) if key is not None else None,
        )

    @pytest.mark.asyncio
    async def test_the_signed_form_is_written_beside_the_original(self, tmp_path):
        from src.core import signing
        from src.core.firmware.rules.bundle_rules import parse_bundle
        from src.core.firmware.rules.bundle_schemas import bundle_files
        from src.testing.bundles import make_bundle

        key = self._key()
        blob = make_bundle("envsensor", "0.3.0")
        await self._upload(tmp_path, blob, key)
        assert (tmp_path / "envsensor-0.3.0.fpk").read_bytes() == blob  # the original, as uploaded
        signed = (tmp_path / "envsensor-0.3.0.sfpk").read_bytes()
        header = parse_bundle(signed)
        assert header.sig == 1
        assert header.bundle_id == "envsensor@0.3.0"
        assert signing.verify_digest(signing.public_point(key), bytes.fromhex(header.sha256), header.signature)
        assert bundle_files(signed, header) == bundle_files(blob, parse_bundle(blob))
        assert (tmp_path / "envsensor-0.3.0.sfpk").stat().st_mode & 0o777 == 0o644

    @pytest.mark.asyncio
    async def test_the_signed_form_is_not_a_library_entry(self, tmp_path):
        from src.infrastructure.providers.firmware.firmware_provider import FilesystemFirmwareProvider
        from src.testing.bundles import make_bundle

        await self._upload(tmp_path, make_bundle("envsensor", "0.3.0"), self._key())
        provider = FilesystemFirmwareProvider(tftp_root=tmp_path)
        assert provider.get_available_versions("app") == ["envsensor@0.3.0"]

    @pytest.mark.asyncio
    async def test_an_overwrite_re_signs_and_no_signer_removes_a_stale_form(self, tmp_path):
        from src.core.firmware.rules.bundle_rules import parse_bundle
        from src.testing.bundles import make_bundle

        key = self._key()
        await self._upload(tmp_path, make_bundle("envsensor", "0.3.0"), key)
        newer = make_bundle("envsensor", "0.3.0", files={"main.py": b"import nodescale\nnodescale.sys.ready()\n# 2\n"})
        await self._upload(tmp_path, newer, key, overwrite=True)
        signed = (tmp_path / "envsensor-0.3.0.sfpk").read_bytes()
        assert parse_bundle(signed).files == parse_bundle(newer).files
        # The same upload again, with no signer: the signed form of the older bytes must not stay.
        await self._upload(tmp_path, newer, None, overwrite=True)
        assert not (tmp_path / "envsensor-0.3.0.sfpk").exists()

    @pytest.mark.asyncio
    async def test_an_identical_upload_still_leaves_a_signed_form(self, tmp_path):
        from src.testing.bundles import make_bundle

        blob = make_bundle("envsensor", "0.3.0")
        await self._upload(tmp_path, blob, None)
        assert not (tmp_path / "envsensor-0.3.0.sfpk").exists()
        result = await self._upload(tmp_path, blob, self._key(), overwrite=True)
        assert "identical" in result.message
        assert (tmp_path / "envsensor-0.3.0.sfpk").is_file()

    @pytest.mark.asyncio
    async def test_a_signed_form_cannot_be_uploaded(self, tmp_path):
        from src.testing.bundles import make_bundle

        with pytest.raises(FirmwareUploadError, match="Invalid firmware filename"):
            await self._upload(tmp_path, make_bundle(), self._key(), filename="envsensor-0.3.0.sfpk")

    @pytest.mark.asyncio
    async def test_deleting_the_bundle_deletes_its_signed_form(self, tmp_path):
        from src.infrastructure.providers.firmware.firmware_provider import FilesystemFirmwareProvider
        from src.testing.bundles import make_bundle

        await self._upload(tmp_path, make_bundle("envsensor", "0.3.0"), self._key())
        provider = FilesystemFirmwareProvider(tftp_root=tmp_path)
        assert provider.delete_firmware("app", "envsensor@0.3.0")
        assert list(tmp_path.iterdir()) == []

    @pytest.mark.asyncio
    async def test_a_signer_that_fails_stops_the_upload_with_the_reason(self, tmp_path):
        from src.testing.bundles import make_bundle

        def broken(_digest: bytes) -> bytes:
            raise RuntimeError("site.key is readable by others")

        blob = make_bundle("envsensor", "0.3.0")
        with pytest.raises(FirmwareStorageError, match="stored but not signed.*readable by others"):
            await upload_firmware(
                file=_FakeUploadFile(filename="envsensor-0.3.0.fpk", chunks=[blob, b""]),
                overwrite=False,
                content_length_header=None,
                tftp_root_str=str(tmp_path),
                max_size_mb=10,
                min_disk_margin_mb=0,
                max_stored_per_processor=10,
                sign_digest=broken,
            )
        assert (tmp_path / "envsensor-0.3.0.fpk").read_bytes() == blob
        assert not (tmp_path / "envsensor-0.3.0.sfpk").exists()


class TestUploadedAgain:
    """A bundle uploaded again over another build drops the files the gateway made from the old one."""

    @pytest.mark.asyncio
    async def test_the_old_builds_transit_file_goes(self, tmp_path):
        from src.testing.bundles import make_bundle

        await TestSignedForm._upload(tmp_path, make_bundle("envsensor", "0.3.0"), None)
        (tmp_path / "envsensor-0.3.0.fpz").write_bytes(b"made from the old build")
        newer = make_bundle("envsensor", "0.3.0", files={"main.py": b"import nodescale\nnodescale.sys.ready()\n# 2\n"})
        await TestSignedForm._upload(tmp_path, newer, None, overwrite=True)
        assert (tmp_path / "envsensor-0.3.0.fpk").read_bytes() == newer
        assert not (tmp_path / "envsensor-0.3.0.fpz").exists()

    @pytest.mark.asyncio
    async def test_the_deltas_to_the_old_build_go(self, tmp_path):
        from src.testing.bundles import make_bundle

        await TestSignedForm._upload(tmp_path, make_bundle("envsensor", "0.3.0"), None)
        (tmp_path / "envsensor-0.3.0.0123456789abcdef.fpd").write_bytes(b"to the old build")
        (tmp_path / "envsensor-0.4.0.0123456789abcdef.fpd").write_bytes(b"another version's")
        (tmp_path / "envsensor-0.3.0.1.0123456789abcdef.fpd").write_bytes(b"a version that begins with it")
        newer = make_bundle("envsensor", "0.3.0", files={"main.py": b"import nodescale\nnodescale.sys.ready()\n# 2\n"})
        await TestSignedForm._upload(tmp_path, newer, None, overwrite=True)
        assert not (tmp_path / "envsensor-0.3.0.0123456789abcdef.fpd").exists()
        assert (tmp_path / "envsensor-0.4.0.0123456789abcdef.fpd").exists()
        assert (tmp_path / "envsensor-0.3.0.1.0123456789abcdef.fpd").exists()

    @pytest.mark.asyncio
    async def test_the_old_builds_signed_form_is_gone_while_the_new_one_is_signed(self, tmp_path):
        from src.core import signing
        from src.core.firmware.rules.bundle_rules import parse_bundle
        from src.testing.bundles import make_bundle

        key = signing.generate_private_key()
        await TestSignedForm._upload(tmp_path, make_bundle("envsensor", "0.3.0"), key)
        signed = tmp_path / "envsensor-0.3.0.sfpk"
        assert signed.is_file()
        seen_while_signing: list[bool] = []

        def sign(digest: bytes) -> bytes:
            seen_while_signing.append(signed.exists())
            return signing.sign_digest(key, digest)

        newer = make_bundle("envsensor", "0.3.0", files={"main.py": b"import nodescale\nnodescale.sys.ready()\n# 2\n"})
        await upload_firmware(
            file=_FakeUploadFile(filename="envsensor-0.3.0.fpk", chunks=[newer, b""]),
            overwrite=True,
            content_length_header=None,
            tftp_root_str=str(tmp_path),
            max_size_mb=10,
            min_disk_margin_mb=0,
            max_stored_per_processor=10,
            sign_digest=sign,
        )
        # The new build is on disk while it is signed: no signed form of the old one is left to serve.
        assert seen_while_signing and not any(seen_while_signing)
        assert parse_bundle(signed.read_bytes()).files == parse_bundle(newer).files
        assert sorted(p.name for p in tmp_path.iterdir()) == ["envsensor-0.3.0.fpk", "envsensor-0.3.0.sfpk"]

    @pytest.mark.asyncio
    async def test_a_failed_replace_keeps_the_old_build_and_its_signed_form(self, tmp_path, monkeypatch):
        from pathlib import Path

        from src.testing.bundles import make_bundle

        key = TestSignedForm._key()
        old = make_bundle("envsensor", "0.3.0")
        await TestSignedForm._upload(tmp_path, old, key)
        old_signed = (tmp_path / "envsensor-0.3.0.sfpk").read_bytes()
        replace = Path.replace

        def failing(self, target):
            if self.name == ".envsensor-0.3.0.fpk.tmp":
                raise OSError(5, "Input/output error")
            return replace(self, target)

        monkeypatch.setattr(Path, "replace", failing)
        newer = make_bundle("envsensor", "0.3.0", files={"main.py": b"import nodescale\nnodescale.sys.ready()\n# 2\n"})
        with pytest.raises(FirmwareStorageError, match="Input/output error"):
            await TestSignedForm._upload(tmp_path, newer, key, overwrite=True)
        assert (tmp_path / "envsensor-0.3.0.fpk").read_bytes() == old
        assert (tmp_path / "envsensor-0.3.0.sfpk").read_bytes() == old_signed
        assert sorted(p.name for p in tmp_path.iterdir()) == ["envsensor-0.3.0.fpk", "envsensor-0.3.0.sfpk"]

    @pytest.mark.asyncio
    async def test_a_signed_form_that_cannot_be_moved_stops_the_upload(self, tmp_path, monkeypatch):
        from pathlib import Path

        from src.testing.bundles import make_bundle

        key = TestSignedForm._key()
        old = make_bundle("envsensor", "0.3.0")
        await TestSignedForm._upload(tmp_path, old, key)
        old_signed = (tmp_path / "envsensor-0.3.0.sfpk").read_bytes()
        replace = Path.replace

        def failing(self, target):
            if self.name == "envsensor-0.3.0.sfpk":
                raise PermissionError(13, "Permission denied")
            return replace(self, target)

        monkeypatch.setattr(Path, "replace", failing)
        newer = make_bundle("envsensor", "0.3.0", files={"main.py": b"import nodescale\nnodescale.sys.ready()\n# 2\n"})
        with pytest.raises(FirmwareStorageError, match="permission denied"):
            await TestSignedForm._upload(tmp_path, newer, key, overwrite=True)
        # The old build is not replaced, so it and its signed form still match.
        assert (tmp_path / "envsensor-0.3.0.fpk").read_bytes() == old
        assert (tmp_path / "envsensor-0.3.0.sfpk").read_bytes() == old_signed
        assert sorted(p.name for p in tmp_path.iterdir()) == ["envsensor-0.3.0.fpk", "envsensor-0.3.0.sfpk"]


def _board_image(size: int = 64) -> bytes:
    """An image of the probe kind: BRD1, then anything."""
    return b"BRD1" + bytes(size - 4)


@pytest.fixture
def board_kind():
    """A pack's library kind, ``board``, whose check wants BRD1 at the start."""
    from src.core.firmware.rules.library_kinds import LIBRARY_KINDS, LibraryKind

    LIBRARY_KINDS.install([LibraryKind(name="board", fault=lambda image: None if image[:4] == b"BRD1" else "no BRD1")])
    yield
    LIBRARY_KINDS.reset()


@pytest.mark.usefixtures("board_kind")
class TestUploadLibraryKind:
    """<kind>-v<major>_<minor>.bin is an image of a kind a pack registered, checked whole by the kind."""

    @pytest.mark.asyncio
    async def test_a_valid_image_is_stored_under_its_name(self, tmp_path):
        blob = _board_image(4096)
        result = await _upload_bundle(tmp_path, "board-v1_4.bin", blob)
        assert (result.processor, result.version, result.filename) == ("board", "1.4", "board-v1_4.bin")
        assert (tmp_path / "board-v1_4.bin").read_bytes() == blob

    @pytest.mark.asyncio
    async def test_an_image_its_kind_refuses_is_refused_and_nothing_is_kept(self, tmp_path):
        with pytest.raises(FirmwareUploadError, match="Invalid board image.*no BRD1") as excinfo:
            await _upload_bundle(tmp_path, "board-v1_4.bin", bytes(4096))
        assert excinfo.value.http_status == 400
        assert list(tmp_path.iterdir()) == []

    @pytest.mark.asyncio
    @pytest.mark.parametrize("name", ["board.bin", "other-v1_4.bin"])
    async def test_a_bin_that_names_no_registered_kind_is_refused(self, tmp_path, name):
        with pytest.raises(FirmwareUploadError, match="board"):
            await _upload_bundle(tmp_path, name, _board_image())
        assert list(tmp_path.iterdir()) == []

    @pytest.mark.asyncio
    async def test_a_kind_with_no_check_takes_any_file(self, tmp_path):
        from src.core.firmware.rules.library_kinds import LIBRARY_KINDS, LibraryKind

        LIBRARY_KINDS.install([LibraryKind(name="board")])
        result = await _upload_bundle(tmp_path, "board-v1_4.bin", bytes(4096))
        assert result.filename == "board-v1_4.bin"

    @pytest.mark.asyncio
    async def test_a_kind_s_images_count_against_their_own_limit(self, tmp_path):
        (tmp_path / "main-v1_0.gbl").write_bytes(b"x")
        await _upload_bundle(tmp_path, "board-v1_4.bin", _board_image(), max_stored=1)
        with pytest.raises(FirmwareUploadError, match="'board' reached"):
            await _upload_bundle(tmp_path, "board-v1_5.bin", _board_image(), max_stored=1)


class TestUploadKeepsTheLoopFree:
    """After the last chunk is read, the flush, the whole-file checks, the signing and the rename run in a thread."""

    @pytest.mark.asyncio
    async def test_checking_and_signing_a_bundle_leave_the_loop_running(self, tmp_path, monkeypatch):
        import os
        from functools import partial

        from src.core import signing
        from src.core.firmware.use_cases.commands import upload_firmware as command
        from src.testing.bundles import make_bundle
        from tests._off_loop import Held

        fsync = Held(os.fsync)
        monkeypatch.setattr(command.os, "fsync", fsync)
        check = Held(lambda _blob: None)
        sign = Held(partial(signing.sign_digest, signing.generate_private_key()))
        blob = make_bundle("envsensor", "0.3.0")
        result = await upload_firmware(
            file=_FakeUploadFile(filename="envsensor-0.3.0.fpk", chunks=[blob, b""]),
            overwrite=False,
            content_length_header=None,
            tftp_root_str=str(tmp_path),
            max_size_mb=10,
            min_disk_margin_mb=0,
            max_stored_per_processor=10,
            check_feature_sets=check,
            sign_digest=sign,
        )
        assert result.filename == "envsensor-0.3.0.fpk"
        assert (tmp_path / "envsensor-0.3.0.sfpk").is_file()
        assert fsync.on_loop == [False]
        assert check.on_loop == [False]
        assert sign.on_loop == [False]
        assert fsync.loop_ran == check.loop_ran == sign.loop_ran == [True]
