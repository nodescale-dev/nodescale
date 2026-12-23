# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Unit tests for firmware providers.

Tests for InMemoryFirmwareProvider and FilesystemFirmwareProvider.
"""

import os
from datetime import UTC, datetime, timedelta
from pathlib import Path

import pytest

import src.infrastructure.providers.firmware.firmware_provider as provider_module
from src.core.firmware.rules.bundle_delta import base_hash, expand_delta, make_delta
from src.core.firmware.rules.bundle_transit import expand_transit
from src.core.firmware.use_cases.firmware_provider import InMemoryFirmwareProvider
from src.infrastructure.providers.firmware.firmware_provider import FilesystemFirmwareProvider


@pytest.mark.unit
class TestInMemoryFirmwareProvider:
    """Unit tests for InMemoryFirmwareProvider."""

    def test_empty_provider_has_no_versions(self) -> None:
        """Should return empty list when no versions added."""
        provider = InMemoryFirmwareProvider()

        main_versions = provider.get_available_versions("main")
        coproc_versions = provider.get_available_versions("coproc")

        assert main_versions == []
        assert coproc_versions == []

    def test_add_version_makes_it_available(self) -> None:
        """Should return added version in available versions list."""
        provider = InMemoryFirmwareProvider()

        provider.add_version("main", "1.0")

        versions = provider.get_available_versions("main")
        assert "1.0" in versions

    def test_has_firmware_returns_true_for_added_version(self) -> None:
        """Should return True for version that was added."""
        provider = InMemoryFirmwareProvider()
        provider.add_version("main", "2.1")

        result = provider.has_firmware("main", "2.1")

        assert result is True

    def test_has_firmware_returns_false_for_unknown_processor(self) -> None:
        """Should return False for processor that was never configured."""
        provider = InMemoryFirmwareProvider()
        provider.add_version("main", "1.0")

        result = provider.has_firmware("unknown_processor", "1.0")

        assert result is False

    def test_has_firmware_returns_false_for_unknown_version(self) -> None:
        """Should return False for version that was not added."""
        provider = InMemoryFirmwareProvider()
        provider.add_version("main", "1.0")

        result = provider.has_firmware("main", "2.0")

        assert result is False

    def test_remove_version_makes_it_unavailable(self) -> None:
        """Should return False for version after it was removed."""
        provider = InMemoryFirmwareProvider()
        provider.add_version("main", "1.0")
        provider.add_version("main", "1.1")

        provider.remove_version("main", "1.0")

        assert provider.has_firmware("main", "1.0") is False
        assert provider.has_firmware("main", "1.1") is True
        assert "1.0" not in provider.get_available_versions("main")
        assert "1.1" in provider.get_available_versions("main")

    def test_get_firmware_path_returns_none_for_missing_version(self) -> None:
        """Should return None when the requested version does not exist."""
        provider = InMemoryFirmwareProvider()

        assert provider.get_firmware_path("main", "9.9") is None

    def test_get_firmware_path_returns_path_for_added_version(self) -> None:
        """Should write a temp file and return its path for an added version."""
        provider = InMemoryFirmwareProvider()
        provider.add_version("main", "1.0", size_bytes=128)

        path = provider.get_firmware_path("main", "1.0")

        assert path is not None
        assert path.exists()
        assert path.stat().st_size == 128

    def test_get_firmware_path_returns_same_path_on_repeated_calls(self) -> None:
        """Should return the same cached path on subsequent calls."""
        provider = InMemoryFirmwareProvider()
        provider.add_version("main", "1.0")

        path1 = provider.get_firmware_path("main", "1.0")
        path2 = provider.get_firmware_path("main", "1.0")

        assert path1 == path2

    def test_delete_firmware_removes_temp_file(self) -> None:
        """Should clean up the temporary file when deleting a version."""
        provider = InMemoryFirmwareProvider()
        provider.add_version("main", "1.0")
        path = provider.get_firmware_path("main", "1.0")
        assert path is not None
        assert path.exists()

        provider.delete_firmware("main", "1.0")

        assert not path.exists()

    def test_get_firmware_mtime_defaults_to_now(self) -> None:
        """Should default uploaded_at to datetime.now(UTC) when not provided."""
        provider = InMemoryFirmwareProvider()
        before = datetime.now(UTC)
        provider.add_version("main", "1.0")
        after = datetime.now(UTC)

        mtime = provider.get_firmware_mtime("main", "1.0")

        assert mtime is not None
        assert mtime.tzinfo is not None
        assert before <= mtime <= after

    def test_get_firmware_mtime_uses_explicit_value(self) -> None:
        """Should return the explicit uploaded_at when provided."""
        provider = InMemoryFirmwareProvider()
        explicit = datetime(2026, 5, 6, 12, 0, 0, tzinfo=UTC)
        provider.add_version("main", "1.0", uploaded_at=explicit)

        mtime = provider.get_firmware_mtime("main", "1.0")

        assert mtime == explicit

    def test_get_firmware_mtime_returns_none_for_missing_version(self) -> None:
        """Should return None when the version does not exist."""
        provider = InMemoryFirmwareProvider()

        assert provider.get_firmware_mtime("main", "9.9") is None

    def test_get_firmware_mtime_returns_none_for_unknown_processor(self) -> None:
        """Should return None for processor that was never configured."""
        provider = InMemoryFirmwareProvider()
        provider.add_version("main", "1.0")

        assert provider.get_firmware_mtime("unknown_processor", "1.0") is None

    def test_multiple_processors_independent(self) -> None:
        """Adding versions for one processor should not affect another."""
        provider = InMemoryFirmwareProvider()

        provider.add_version("main", "1.0")
        provider.add_version("main", "1.1")
        provider.add_version("coproc", "2.0")

        main_versions = provider.get_available_versions("main")
        coproc_versions = provider.get_available_versions("coproc")

        assert "1.0" in main_versions
        assert "1.1" in main_versions
        assert "2.0" not in main_versions

        assert "2.0" in coproc_versions
        assert "1.0" not in coproc_versions
        assert "1.1" not in coproc_versions


@pytest.mark.unit
class TestFilesystemFirmwareProvider:
    """Unit tests for FilesystemFirmwareProvider."""

    def test_empty_directory_has_no_versions(self, tmp_path: Path) -> None:
        """Should return empty list for empty directory."""
        provider = FilesystemFirmwareProvider(tftp_root=tmp_path)

        main_versions = provider.get_available_versions("main")
        coproc_versions = provider.get_available_versions("coproc")

        assert main_versions == []
        assert coproc_versions == []

    def test_parses_versions_from_filenames(self, tmp_path: Path) -> None:
        """Should correctly parse version from filename pattern."""
        (tmp_path / "main-v1_0.gbl").touch()
        (tmp_path / "main-v2_1.gbl").touch()
        (tmp_path / "coproc-v0_3.gbl").touch()

        provider = FilesystemFirmwareProvider(tftp_root=tmp_path)

        main_versions = provider.get_available_versions("main")
        coproc_versions = provider.get_available_versions("coproc")

        assert "1.0" in main_versions
        assert "2.1" in main_versions
        assert "0.3" in coproc_versions

    def test_has_firmware_checks_file_exists(self, tmp_path: Path) -> None:
        """Should return True only if file exists."""
        (tmp_path / "main-v1_0.gbl").touch()

        provider = FilesystemFirmwareProvider(tftp_root=tmp_path)

        assert provider.has_firmware("main", "1.0") is True
        assert provider.has_firmware("main", "2.0") is False
        assert provider.has_firmware("coproc", "1.0") is False

    def test_get_firmware_path_returns_correct_path(self, tmp_path: Path) -> None:
        """Should return correct path for existing firmware."""
        firmware_file = tmp_path / "main-v1_0.gbl"
        firmware_file.touch()

        provider = FilesystemFirmwareProvider(tftp_root=tmp_path)

        path = provider.get_firmware_path("main", "1.0")

        assert path is not None
        assert path == firmware_file

    def test_get_firmware_path_returns_none_for_missing(self, tmp_path: Path) -> None:
        """Should return None for non-existent firmware."""
        (tmp_path / "main-v1_0.gbl").touch()

        provider = FilesystemFirmwareProvider(tftp_root=tmp_path)

        assert provider.get_firmware_path("main", "2.0") is None
        assert provider.get_firmware_path("coproc", "1.0") is None
        assert provider.get_firmware_path("unknown", "1.0") is None

    def test_ignores_non_matching_files(self, tmp_path: Path) -> None:
        """Should ignore files that don't match the expected pattern."""
        (tmp_path / "main-v1_0.gbl").touch()
        (tmp_path / "readme.txt").touch()
        (tmp_path / "main.gbl").touch()
        (tmp_path / "main-1_0.gbl").touch()
        (tmp_path / "main-v1_0.bin").touch()
        (tmp_path / "MAIN-v2_0.gbl").touch()

        provider = FilesystemFirmwareProvider(tftp_root=tmp_path)

        main_versions = provider.get_available_versions("main")

        assert main_versions == ["1.0"]

    def test_lists_a_registered_kind_s_images_as_their_own_kind(self, tmp_path: Path) -> None:
        """<kind>-v<major>_<minor>.bin is an image of a kind a pack registered; any other .bin is not in the library."""
        from src.core.firmware.rules.library_kinds import LIBRARY_KINDS, LibraryKind

        LIBRARY_KINDS.install([LibraryKind(name="board", fault=lambda _image: None)])
        try:
            (tmp_path / "board-v1_4.bin").touch()
            (tmp_path / "board.bin").touch()
            (tmp_path / "other-v1_4.bin").touch()
            (tmp_path / "main-v1_0.bin").touch()

            provider = FilesystemFirmwareProvider(tftp_root=tmp_path)

            assert provider.get_available_versions("board") == ["1.4"]
            assert provider.get_available_versions("other") == []
            assert provider.get_available_versions("main") == []
            assert provider.get_firmware_path("board", "1.4") == tmp_path / "board-v1_4.bin"
            assert provider.delete_firmware("board", "1.4")
            assert not (tmp_path / "board-v1_4.bin").exists()
        finally:
            LIBRARY_KINDS.reset()

    def test_ignores_directories(self, tmp_path: Path) -> None:
        """Should ignore directories even if they match the pattern."""
        (tmp_path / "main-v1_0.gbl").mkdir()
        (tmp_path / "main-v2_0.gbl").touch()

        provider = FilesystemFirmwareProvider(tftp_root=tmp_path)

        main_versions = provider.get_available_versions("main")

        assert "1.0" not in main_versions
        assert "2.0" in main_versions

    def test_nonexistent_directory_returns_empty(self) -> None:
        """Should return empty list for non-existent directory."""
        provider = FilesystemFirmwareProvider(tftp_root=Path("/nonexistent/directory/path"))

        main_versions = provider.get_available_versions("main")

        assert main_versions == []

    def test_get_firmware_mtime_reflects_file_mtime(self, tmp_path: Path) -> None:
        """Should return a UTC datetime within seconds of when the file was written."""
        firmware_file = tmp_path / "main-v1_0.gbl"
        firmware_file.write_bytes(b"\x00" * 256)
        before = datetime.now(UTC) - timedelta(seconds=1)

        provider = FilesystemFirmwareProvider(tftp_root=tmp_path)
        mtime = provider.get_firmware_mtime("main", "1.0")
        after = datetime.now(UTC) + timedelta(seconds=1)

        assert mtime is not None
        assert mtime.tzinfo is not None
        assert before <= mtime <= after

    def test_get_firmware_mtime_returns_none_for_missing(self, tmp_path: Path) -> None:
        """Should return None when the firmware file does not exist."""
        (tmp_path / "main-v1_0.gbl").touch()

        provider = FilesystemFirmwareProvider(tftp_root=tmp_path)

        assert provider.get_firmware_mtime("main", "2.0") is None
        assert provider.get_firmware_mtime("coproc", "1.0") is None
        assert provider.get_firmware_mtime("unknown", "1.0") is None


def _bundle_bytes(tag: bytes = b"") -> bytes:
    """A bundle's bytes as far as its transit file cares: ones that compress."""
    return b"FPK1" + tag + b"sensor value report mesh node " * 1500


@pytest.mark.unit
class TestTransitFiles:
    """Each bundle's .fpz beside its .fpk, and none without one."""

    def test_a_bundle_gets_its_transit_file(self, tmp_path: Path) -> None:
        (tmp_path / "envsensor-0.3.0.fpk").write_bytes(_bundle_bytes())
        FilesystemFirmwareProvider(tftp_root=tmp_path).sync_transit()

        fpz = tmp_path / "envsensor-0.3.0.fpz"
        assert expand_transit(fpz.read_bytes()) == _bundle_bytes()
        assert fpz.stat().st_mode & 0o777 == 0o644
        assert not list(tmp_path.glob(".*.tmp"))

    def test_one_uploaded_again_is_rewritten(self, tmp_path: Path) -> None:
        fpk = tmp_path / "envsensor-0.3.0.fpk"
        fpk.write_bytes(_bundle_bytes(b"old"))
        provider = FilesystemFirmwareProvider(tftp_root=tmp_path)
        provider.sync_transit()
        fpk.write_bytes(_bundle_bytes(b"new"))
        provider.sync_transit()

        assert expand_transit((tmp_path / "envsensor-0.3.0.fpz").read_bytes()) == _bundle_bytes(b"new")

    def test_one_that_saves_too_little_has_none(self, tmp_path: Path) -> None:
        (tmp_path / "envsensor-0.3.0.fpk").write_bytes(os.urandom(4000))
        (tmp_path / "envsensor-0.3.0.fpz").write_bytes(b"stale")
        FilesystemFirmwareProvider(tftp_root=tmp_path).sync_transit()

        assert not (tmp_path / "envsensor-0.3.0.fpz").exists()

    def test_a_transit_file_without_its_bundle_is_removed(self, tmp_path: Path) -> None:
        (tmp_path / "envsensor-0.3.0.fpz").write_bytes(b"orphan")
        (tmp_path / "main-v1_0.gbl").write_bytes(b"\x00" * 256)
        FilesystemFirmwareProvider(tftp_root=tmp_path).sync_transit()

        # The GBL stays, and a copy of it among the bases, for core deltas from it.
        assert sorted(p.name for p in tmp_path.iterdir()) == ["bases", "main-v1_0.gbl"]
        assert [p.name for p in (tmp_path / "bases").iterdir()] == ["main-v1_0.gbl"]

    def test_deleting_a_bundle_deletes_its_transit_file(self, tmp_path: Path) -> None:
        from tests.unit.core.firmware.rules.test_bundle_delta import app_files, build_bundle

        (tmp_path / "envsensor-0.3.0.fpk").write_bytes(build_bundle(app_files(), "0.3.0"))
        provider = FilesystemFirmwareProvider(tftp_root=tmp_path)
        provider.sync_transit()

        assert provider.delete_firmware("app", "envsensor@0.3.0")
        # Only its copy among the bases stays, for deltas from it.
        assert [p.name for p in tmp_path.iterdir()] == ["bases"]

    def test_no_tftp_root_is_no_error(self) -> None:
        FilesystemFirmwareProvider(tftp_root=Path("/nonexistent/directory/path")).sync_transit()

    def test_a_stale_transit_file_is_gone_even_when_its_rewrite_fails(
        self, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
    ) -> None:
        fpk = tmp_path / "envsensor-0.3.0.fpk"
        fpk.write_bytes(_bundle_bytes(b"old"))
        provider = FilesystemFirmwareProvider(tftp_root=tmp_path)
        provider.sync_transit()
        fpk.write_bytes(_bundle_bytes(b"new"))

        def no_room(bundle: bytes) -> bytes:
            raise OSError("no space left on device")

        monkeypatch.setattr(provider_module, "compress_bundle", no_room)
        provider.sync_transit()

        assert not (tmp_path / "envsensor-0.3.0.fpz").exists()


@pytest.mark.unit
class TestDeltas:
    """Bundles kept by hash, and the delta to a bundle from the one a node runs."""

    @staticmethod
    def _library(tmp_path: Path) -> tuple[FilesystemFirmwareProvider, bytes, bytes]:
        from tests.unit.core.firmware.rules.test_bundle_delta import app_files, build_bundle

        old, new = build_bundle(app_files(), "1.0.0"), build_bundle(app_files(edit=3), "1.0.1")
        (tmp_path / "envsensor-1.0.0.fpk").write_bytes(old)
        (tmp_path / "envsensor-1.0.1.fpk").write_bytes(new)
        provider = FilesystemFirmwareProvider(tftp_root=tmp_path)
        provider.sync_transit()
        return provider, old, new

    def test_each_bundle_is_kept_by_its_hash(self, tmp_path: Path) -> None:
        _, old, new = self._library(tmp_path)
        assert (tmp_path / "bases" / f"{base_hash(old)}.fpk").read_bytes() == old
        assert (tmp_path / "bases" / f"{base_hash(new)}.fpk").read_bytes() == new

    def test_the_bases_are_capped_but_keep_the_librarys(self, tmp_path: Path) -> None:
        import os

        from src.infrastructure.providers.firmware.firmware_provider import BASES_KEPT_BEYOND_LIBRARY

        _, old, new = self._library(tmp_path)
        bases = tmp_path / "bases"
        # Copies of builds the library no longer holds, oldest first.
        for i in range(BASES_KEPT_BEYOND_LIBRARY + 3):
            gone = bases / f"{i:016x}.fpk"
            gone.write_bytes(b"a build no longer in the library")
            os.utime(gone, (1_000_000 + i, 1_000_000 + i))
        FilesystemFirmwareProvider(tftp_root=tmp_path).sync_transit()
        kept = {p.name for p in bases.glob("*.fpk")}
        assert {f"{base_hash(old)}.fpk", f"{base_hash(new)}.fpk"} <= kept
        assert len(kept) == 2 + BASES_KEPT_BEYOND_LIBRARY
        assert f"{0:016x}.fpk" not in kept  # the oldest went first
        assert f"{BASES_KEPT_BEYOND_LIBRARY + 2:016x}.fpk" in kept

    def test_the_delta_from_a_nodes_bundle_is_written(self, tmp_path: Path) -> None:
        provider, old, new = self._library(tmp_path)
        name = provider.prepare_delta("envsensor@1.0.1", base_hash(old))

        assert name == f"envsensor-1.0.1.{base_hash(old)}.fpd"
        fpd = tmp_path / name
        assert expand_delta(fpd.read_bytes(), old) == new
        assert fpd.stat().st_mode & 0o777 == 0o644
        assert len(fpd.read_bytes()) < len((tmp_path / "envsensor-1.0.1.fpz").read_bytes()) // 2
        # Asked again, the same file, not made again.
        mtime = fpd.stat().st_mtime_ns
        assert provider.prepare_delta("envsensor@1.0.1", base_hash(old)) == name
        assert fpd.stat().st_mtime_ns == mtime

    def test_no_delta_without_a_copy_of_the_base_or_to_itself(self, tmp_path: Path) -> None:
        provider, _, new = self._library(tmp_path)
        assert provider.prepare_delta("envsensor@1.0.1", "0123456789abcdef") is None
        assert provider.prepare_delta("envsensor@1.0.1", base_hash(new)) is None
        assert provider.prepare_delta("envsensor@9.9.9", base_hash(new)) is None
        assert provider.prepare_delta("envsensor@1.0.1", "../../etc/passwd") is None
        assert not list(tmp_path.glob("*.fpd"))

    def test_a_deleted_version_stays_a_base(self, tmp_path: Path) -> None:
        provider, old, new = self._library(tmp_path)
        assert provider.delete_firmware("app", "envsensor@1.0.0")
        name = provider.prepare_delta("envsensor@1.0.1", base_hash(old))
        assert name is not None and expand_delta((tmp_path / name).read_bytes(), old) == new

    def test_deleting_a_bundle_removes_its_deltas(self, tmp_path: Path) -> None:
        provider, old, _ = self._library(tmp_path)
        name = provider.prepare_delta("envsensor@1.0.1", base_hash(old))
        assert name is not None
        (tmp_path / "envsensor-1.0.1.1.fpk").write_bytes(b"another version's")
        (tmp_path / f"envsensor-1.0.1.1.{base_hash(old)}.fpd").write_bytes(b"another version's")
        assert provider.delete_firmware("app", "envsensor@1.0.1")
        assert not (tmp_path / name).exists()
        assert (tmp_path / f"envsensor-1.0.1.1.{base_hash(old)}.fpd").exists()

    def test_a_bundle_uploaded_again_drops_its_old_deltas(self, tmp_path: Path) -> None:
        from tests.unit.core.firmware.rules.test_bundle_delta import app_files, build_bundle

        provider, old, _ = self._library(tmp_path)
        name = provider.prepare_delta("envsensor@1.0.1", base_hash(old))
        assert name is not None
        rebuilt = build_bundle(app_files(edit=5), "1.0.1")
        (tmp_path / "envsensor-1.0.1.fpk").write_bytes(rebuilt)
        provider.sync_transit()
        assert not (tmp_path / name).exists()
        assert provider.prepare_delta("envsensor@1.0.1", base_hash(old)) == name
        assert expand_delta((tmp_path / name).read_bytes(), old) == rebuilt

    def test_a_delta_from_another_base_under_its_name_is_made_again(self, tmp_path: Path) -> None:
        from tests.unit.core.firmware.rules.test_bundle_delta import app_files, build_bundle

        provider, old, new = self._library(tmp_path)
        other = build_bundle(app_files(edit=1), "0.9.0")
        name = f"envsensor-1.0.1.{base_hash(old)}.fpd"
        wrong = make_delta(other, new)
        assert wrong is not None
        (tmp_path / name).write_bytes(wrong)
        assert provider.prepare_delta("envsensor@1.0.1", base_hash(old)) == name
        assert expand_delta((tmp_path / name).read_bytes(), old) == new


@pytest.mark.unit
class TestSignedForms:
    """On a gateway that signs, the transit file and the deltas are made from the signed form the
    upload wrote beside the bundle (.sfpk), so a node rebuilds exactly that form and checks its
    signature as for one fetched whole."""

    @staticmethod
    def _upload(tmp_path: Path, version: str, edit: int, *, sign: bool = True) -> tuple[bytes, bytes]:
        from tests.unit.core.firmware.rules.test_bundle_delta import app_files, build_bundle, signed

        fpk = build_bundle(app_files(edit=edit), version)
        (tmp_path / f"envsensor-{version}.fpk").write_bytes(fpk)
        sfpk = signed(fpk)
        if sign:
            (tmp_path / f"envsensor-{version}.sfpk").write_bytes(sfpk)
        return fpk, sfpk

    def test_the_transit_file_is_made_from_the_signed_form(self, tmp_path: Path) -> None:
        _, sfpk = self._upload(tmp_path, "1.0.0", 0)
        FilesystemFirmwareProvider(tftp_root=tmp_path).sync_transit()
        assert expand_transit((tmp_path / "envsensor-1.0.0.fpz").read_bytes()) == sfpk

    def test_one_made_before_the_bundle_was_signed_is_made_again(self, tmp_path: Path) -> None:
        _, sfpk = self._upload(tmp_path, "1.0.0", 0, sign=False)
        provider = FilesystemFirmwareProvider(tftp_root=tmp_path)
        provider.sync_transit()
        (tmp_path / "envsensor-1.0.0.sfpk").write_bytes(sfpk)
        provider.sync_transit()
        assert expand_transit((tmp_path / "envsensor-1.0.0.fpz").read_bytes()) == sfpk

    def test_both_forms_are_kept_as_bases_by_the_hash_each_carries(self, tmp_path: Path) -> None:
        fpk, sfpk = self._upload(tmp_path, "1.0.0", 0)
        FilesystemFirmwareProvider(tftp_root=tmp_path).sync_transit()
        assert (tmp_path / "bases" / f"{base_hash(fpk)}.fpk").read_bytes() == fpk
        assert (tmp_path / "bases" / f"{base_hash(sfpk)}.fpk").read_bytes() == sfpk

    def test_a_node_running_the_signed_base_gets_a_delta_to_the_signed_form(self, tmp_path: Path) -> None:
        _, old = self._upload(tmp_path, "1.0.0", 0)
        _, new = self._upload(tmp_path, "1.0.1", 3)
        provider = FilesystemFirmwareProvider(tftp_root=tmp_path)
        provider.sync_transit()
        name = provider.prepare_delta("envsensor@1.0.1", base_hash(old))
        assert name == f"envsensor-1.0.1.{base_hash(old)}.fpd"
        assert expand_delta((tmp_path / name).read_bytes(), old) == new

    def test_while_the_signed_form_is_another_builds_nothing_is_made_from_either(self, tmp_path: Path) -> None:
        from tests.unit.core.firmware.rules.test_bundle_delta import app_files, build_bundle

        _, old = self._upload(tmp_path, "1.0.0", 0)
        self._upload(tmp_path, "1.0.1", 3)
        provider = FilesystemFirmwareProvider(tftp_root=tmp_path)
        provider.sync_transit()
        assert provider.prepare_delta("envsensor@1.0.1", base_hash(old)) is not None
        # Uploaded again: the .fpk replaced, its signed form not yet rewritten.
        (tmp_path / "envsensor-1.0.1.fpk").write_bytes(build_bundle(app_files(edit=5), "1.0.1"))
        provider.sync_transit()
        assert not (tmp_path / "envsensor-1.0.1.fpz").exists()
        assert not list(tmp_path.glob("envsensor-1.0.1.*.fpd"))
        assert provider.prepare_delta("envsensor@1.0.1", base_hash(old)) is None
