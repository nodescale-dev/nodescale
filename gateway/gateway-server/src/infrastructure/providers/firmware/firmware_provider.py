# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Filesystem firmware provider (infrastructure I/O implementation).

FirmwareProvider (Protocol) and InMemoryFirmwareProvider live in
src.core.firmware.firmware_provider — import them from there directly.
FilesystemFirmwareProvider is defined here because it performs real I/O
(directory scanning, file reads) that belongs in the infrastructure layer.
"""

import contextlib
import hashlib
import logging
import re
import time
from datetime import UTC, datetime
from pathlib import Path
from typing import Optional

from src.core.firmware.constants import (
    APP_PROCESSOR,
    BUNDLE_FILE_EXTENSION,
    BUNDLE_FILENAME_PATTERN,
    FIRMWARE_FILENAME_PATTERN,
)
from src.core.firmware.rules.bundle_delta import (
    DELTA_EXTENSION,
    base_hash,
    delta_filename,
    delta_names,
    make_delta,
)
from src.core.firmware.rules.bundle_rules import (
    BundleError,
    parse_bundle,
    parse_bundle_id,
    signed_form_path,
    signed_form_sha256,
)
from src.core.firmware.rules.bundle_transit import (
    TRANSIT_EXTENSION,
    compress_bundle,
    transit_filename,
    transit_names,
)
from src.core.firmware.rules.core_delta import (
    CORE_DELTA_EXTENSION,
    core_delta_filename,
    core_delta_names,
    make_core_delta,
)
from src.core.firmware.rules.image_targets import IMAGE_TARGETS, ImageApply
from src.core.firmware.rules.library_kinds import LIBRARY_KINDS

log = logging.getLogger(__name__)

# The bundles the library holds and the latest it held, each form (as uploaded
# and signed), by the hash a node running it reports (bundle_delta.base_hash),
# so a delta can be made from it after its version is deleted from the library.
_BASES_DIR = "bases"
_BASE_HASH = re.compile(r"^[0-9a-f]{16}$")
# And every GBL of a target the node applies itself, by version (the version a
# node reports), for core deltas (core_delta.py).
_VERSION = re.compile(r"^\d+\.\d$")
# Copies kept among the bases beyond those of the files the library holds,
# newest first, for nodes still running a build the library no longer has.
BASES_KEPT_BEYOND_LIBRARY = 8


def _self_targets() -> list[str]:
    """The ids of the targets a node applies itself: their GBLs are the bases of core deltas."""
    return [t.id for t in IMAGE_TARGETS.all() if t.apply is ImageApply.SELF]


def _identity(*paths: Path) -> tuple[tuple[int, int, int, int], ...]:
    """Each file's inode, size, modification and change time: what replacing or writing it moves."""
    stats = [p.stat() for p in paths]
    return tuple((st.st_ino, st.st_size, st.st_mtime_ns, st.st_ctime_ns) for st in stats)


class FilesystemFirmwareProvider:
    """Filesystem-based firmware provider.

    Scans a TFTP root directory for firmware files matching the pattern:
    {processor}-v{major}_{minor}.gbl

    Examples:
        - main-v1_0.gbl -> processor="main", version="1.0"
        - coproc-v0_3.gbl -> processor="coproc", version="0.3"

    and for application bundles, {app}-{version}.fpk:
        - envsensor-0.3.0.fpk -> processor="app", version="envsensor@0.3.0"

    and for each kind a pack registers, {kind}-v{major}_{minor}.bin:
        - board-v1_4.bin -> processor="board", version="1.4"
    """

    FILENAME_PATTERN = FIRMWARE_FILENAME_PATTERN
    _SCAN_TTL_SEC = 30.0

    def __init__(self, tftp_root: Path | None = None) -> None:
        """Initialize filesystem provider.

        Args:
            tftp_root: Root directory containing firmware files.
                       Defaults to FIRMWARE_TFTP_ROOT from config.
        """
        if tftp_root is None:
            from src.infrastructure.config import get_settings

            tftp_root = Path(get_settings().FIRMWARE_TFTP_ROOT)
        self._tftp_root = tftp_root
        self._scan_cache: dict[str, dict[str, Path]] | None = None
        self._scan_cache_time: float = 0.0
        # Deltas found not worth sending, by file name and the bundle's hash
        # (a bundle's) or the GBL's and its base's together (a core's).
        self._not_worth: set[tuple[str, str]] = set()
        # Core deltas judged by content, by the identity of the three files then.
        self._core_checked: dict[str, tuple[tuple[int, int, int, int], ...]] = {}

    def _scan_firmware_files(self) -> dict[str, dict[str, Path]]:
        """Scan TFTP root for firmware files.

        Results are cached for up to ``_SCAN_TTL_SEC`` seconds to avoid
        repeated directory reads on every ``has_firmware``, ``get_available_versions``,
        and ``get_firmware_size`` call.

        Returns:
            Nested dict mapping processor -> version -> path
        """
        now = time.monotonic()
        if self._scan_cache is not None and (now - self._scan_cache_time) < self._SCAN_TTL_SEC:
            return self._scan_cache

        result: dict[str, dict[str, Path]] = {}

        if not self._tftp_root.exists():
            return result

        for file_path in self._tftp_root.iterdir():
            if not file_path.is_file():
                continue

            bundle = BUNDLE_FILENAME_PATTERN.match(file_path.name)
            if bundle:
                result.setdefault(APP_PROCESSOR, {})[f"{bundle.group('app')}@{bundle.group('version')}"] = file_path
                continue

            library = LIBRARY_KINDS.parse(file_path.name)
            if library:
                result.setdefault(library[0].name, {})[library[1]] = file_path
                continue

            match = self.FILENAME_PATTERN.match(file_path.name)
            if not match:
                continue

            processor = match.group("processor")
            major = match.group("major")
            minor = match.group("minor")
            version = f"{major}.{minor}"

            if processor not in result:
                result[processor] = {}
            result[processor][version] = file_path

        self._scan_cache = result
        self._scan_cache_time = now
        return result

    def get_available_versions(self, processor: str) -> list[str]:
        """Get list of available firmware versions for a processor."""
        firmware_map = self._scan_firmware_files()
        if processor not in firmware_map:
            return []
        return list(firmware_map[processor].keys())

    def has_firmware(self, processor: str, version: str) -> bool:
        """Check if a specific firmware version is available."""
        firmware_map = self._scan_firmware_files()
        if processor not in firmware_map:
            return False
        return version in firmware_map[processor]

    def get_firmware_path(self, processor: str, version: str) -> Optional[Path]:
        """Get path to firmware file if it exists."""
        firmware_map = self._scan_firmware_files()
        if processor not in firmware_map:
            return None
        return firmware_map[processor].get(version)

    def get_firmware_size(self, processor: str, version: str) -> Optional[int]:
        """Get size of firmware file in bytes."""
        path = self.get_firmware_path(processor, version)
        if path is None or not path.exists():
            return None
        return path.stat().st_size

    def get_firmware_mtime(self, processor: str, version: str) -> Optional[datetime]:
        """Get the file's last-modified time as a UTC datetime.

        The mtime is set by the atomic ``temp file → rename`` write performed
        by the firmware upload command, so for newly-uploaded files it
        accurately reflects the upload completion time. Files placed by
        out-of-band tooling (rsync, manual cp) reflect their copy time, which
        is still operationally meaningful (it tells the operator when this
        ``.gbl`` last appeared in the TFTP root).
        """
        path = self.get_firmware_path(processor, version)
        if path is None or not path.exists():
            return None
        return datetime.fromtimestamp(path.stat().st_mtime, tz=UTC)

    @staticmethod
    def _served(fpk: Path) -> tuple[bytes, bytes | None]:
        """The bundle at ``fpk``, and the form a node is served of it: the signed form the
        upload wrote beside it (``.sfpk``) when there is one, else the bundle itself.

        The served form is None while the ``.sfpk`` beside it is not this build's
        signed form (a file put in the library by anything but the upload, which
        keeps the old build's off its name while it replaces a bundle): nothing is
        made from either until it is.
        """
        bundle = fpk.read_bytes()
        signed = signed_form_path(fpk)
        if signed is None or not signed.exists():
            return bundle, bundle
        served = signed.read_bytes()
        try:
            ours = parse_bundle(served).sha256 == signed_form_sha256(bundle)
        except BundleError:
            ours = False
        return bundle, served if ours else None

    def sync_transit(self) -> None:
        """Keep each bundle's transit file (``.fpz``, bundle_transit.py) beside it, and none without one.

        The ``.fpz`` is made from the form a node is served (``_served``): the
        ``.sfpk`` when the gateway signed the bundle, else the ``.fpk``. It is
        written when missing or when it no longer expands to that form (a bundle
        uploaded again, or signed since), and removed when its ``.fpk`` is gone,
        when compression would save too little, or while the signed form beside
        it is another build's. Best-effort: a node with no ``.fpz`` to fetch
        fetches the ``.sfpk`` or the ``.fpk``.

        Each form of each bundle is also kept among the bases by its hash, for
        deltas from it once a node runs it (``prepare_delta``), and a delta whose
        bundle is gone, or whose served form changed, is removed. Each GBL of a
        self-applied target is kept there by version too, for core deltas from it.
        """
        if not self._tftp_root.exists():
            return
        in_library: set[str] = set()
        for fpk in sorted(self._tftp_root.glob("*" + BUNDLE_FILE_EXTENSION)):
            if not BUNDLE_FILENAME_PATTERN.match(fpk.name):
                continue
            fpz = fpk.with_name(transit_filename(fpk.name))
            try:
                bundle, served = self._served(fpk)
                for form in dict.fromkeys(f for f in (bundle, served) if f is not None):
                    with contextlib.suppress(BundleError):  # bytes no node runs are no base
                        in_library.add(base_hash(form) + BUNDLE_FILE_EXTENSION)
                        self._keep_base(form)
                if fpz.exists():
                    if served is not None and transit_names(fpz.read_bytes(), served):
                        continue
                    # Another build's, or another form's (a bundle uploaded or
                    # signed again over it): gone before anything else, so no
                    # node is served it while the new one is compressed, or if
                    # that fails.
                    fpz.unlink()
                if served is None:
                    continue
                transit = compress_bundle(served)
                if transit is None:
                    fpz.unlink(missing_ok=True)
                    continue
                tmp = fpz.with_name(f".{fpz.name}.tmp")
                tmp.write_bytes(transit)
                tmp.chmod(0o644)
                tmp.replace(fpz)
                log.info("Bundle in transit: %s, %d B for %d B", fpz.name, len(transit), len(served))
            except OSError as exc:
                log.warning("Bundle in transit: %s not written: %s", fpz.name, exc)
        for fpz in self._tftp_root.glob("*" + TRANSIT_EXTENSION):
            if not fpz.with_name(fpz.name[: -len(TRANSIT_EXTENSION)] + BUNDLE_FILE_EXTENSION).exists():
                try:
                    fpz.unlink(missing_ok=True)
                except OSError as exc:
                    log.warning("Bundle in transit: %s not removed: %s", fpz.name, exc)
        self._prune_bases("*" + BUNDLE_FILE_EXTENSION, in_library)
        self._sync_core_deltas()
        # A delta whose bundle is gone, or whose served form is another build or form.
        for fpd in self._tftp_root.glob("*" + DELTA_EXTENSION):
            fpk = fpd.with_name(fpd.name.rsplit(".", 2)[0] + BUNDLE_FILE_EXTENSION)
            try:
                base = fpd.name.rsplit(".", 2)[1]
                served = self._served(fpk)[1] if fpk.exists() else None
                if served is None or not delta_names(fpd.read_bytes(), served, base):
                    fpd.unlink(missing_ok=True)
            except OSError as exc:
                log.warning("Bundle delta: %s not removed: %s", fpd.name, exc)

    def _prune_bases(self, pattern: str, in_library: set[str]) -> None:
        """Remove the kept copies matching ``pattern`` beyond those named in
        ``in_library`` and the newest BASES_KEPT_BEYOND_LIBRARY others, so the
        bases never grow without bound."""
        bases = self._tftp_root / _BASES_DIR
        try:
            others = sorted(
                (p for p in bases.glob(pattern) if p.name not in in_library),
                key=lambda p: p.stat().st_mtime,
                reverse=True,
            )
            for old in others[BASES_KEPT_BEYOND_LIBRARY:]:
                old.unlink(missing_ok=True)
        except OSError as exc:
            log.warning("Bases: not pruned: %s", exc)

    def _keep_base(self, bundle: bytes) -> None:
        """Keep a copy of ``bundle`` by its hash, for deltas from it later.

        Raises BundleError when the bytes are not a bundle.
        """
        bases = self._tftp_root / _BASES_DIR
        path = bases / (base_hash(bundle) + BUNDLE_FILE_EXTENSION)
        if path.exists():
            return
        bases.mkdir(exist_ok=True)
        tmp = path.with_name(f".{path.name}.tmp")
        tmp.write_bytes(bundle)
        tmp.replace(path)

    def prepare_delta(self, target: str, base: str) -> str | None:
        """Write the delta to ``target`` (``<app>@<version>``) from the bundle whose hash begins ``base``.

        The delta rebuilds the form a node is served (``_served``): the signed
        form when the gateway signed the bundle. Returns its file name, or None
        when there is none to send: no such bundle, its signed form not yet
        rewritten after an upload, no copy of the base, the base is the bundle
        itself, or the delta would not be much smaller than the bundle in
        transit. The node then fetches the ``.fpz``, the ``.sfpk`` or the
        ``.fpk`` (bundle_delta.py).
        """
        parsed = parse_bundle_id(target)
        if parsed is None or not _BASE_HASH.match(base):
            return None
        app, version = parsed
        fpk = self._tftp_root / f"{app}-{version}{BUNDLE_FILE_EXTENSION}"
        base_path = self._tftp_root / _BASES_DIR / (base + BUNDLE_FILE_EXTENSION)
        if not fpk.exists() or not base_path.exists():
            return None
        try:
            _, bundle = self._served(fpk)
            if bundle is None:
                return None
            hashed = base_hash(bundle)
        except (OSError, BundleError):
            return None
        name = delta_filename(app, version, base)
        fpd = self._tftp_root / name
        if fpd.exists() and delta_names(fpd.read_bytes(), bundle, base):
            return name
        if hashed == base or (name, hashed) in self._not_worth:
            return None
        fpz = fpk.with_name(transit_filename(fpk.name))
        try:
            delta = make_delta(base_path.read_bytes(), bundle, worth=fpz.stat().st_size if fpz.exists() else None)
        except BundleError as exc:
            log.warning("Bundle delta: %s not made: %s", name, exc)
            return None
        if delta is None:
            self._not_worth.add((name, hashed))
            fpd.unlink(missing_ok=True)
            return None
        tmp = fpd.with_name(f".{fpd.name}.tmp")
        tmp.write_bytes(delta)
        tmp.chmod(0o644)
        tmp.replace(fpd)
        log.info("Bundle delta: %s, %d B for %d B", name, len(delta), len(bundle))
        return name

    def _core_paths(self, target: str, goal: str, current: str) -> tuple[Path, Path, Path]:
        """The ``target`` GBL to ``goal``, the kept copy of ``current``'s, and the delta between them."""

        def name(version: str) -> str:
            return f"{target}-v{version.replace('.', '_')}.gbl"

        return (
            self._tftp_root / name(goal),
            self._tftp_root / _BASES_DIR / name(current),
            self._tftp_root / core_delta_filename(target, float(goal), float(current)),
        )

    def _sync_core_deltas(self) -> None:
        """Keep a copy of each self-applied target's GBL by version, and no core
        delta that does not join the two it names."""
        bases = self._tftp_root / _BASES_DIR
        cores = _self_targets()
        in_library: set[str] = set()
        for gbl in sorted(g for core in cores for g in self._tftp_root.glob(f"{core}-v*.gbl")):
            if not self.FILENAME_PATTERN.match(gbl.name):
                continue
            in_library.add(gbl.name)
            kept = bases / gbl.name
            try:
                if kept.exists() and kept.read_bytes() == gbl.read_bytes():
                    continue
                bases.mkdir(exist_ok=True)
                tmp = kept.with_name(f".{kept.name}.tmp")
                tmp.write_bytes(gbl.read_bytes())
                tmp.replace(kept)
            except OSError as exc:
                log.warning("Core base: %s not kept: %s", gbl.name, exc)
        for core in cores:
            self._prune_bases(f"{core}-v*.gbl", in_library)
        for core, gbd in ((c, d) for c in cores for d in self._tftp_root.glob(f"{c}-v*{CORE_DELTA_EXTENSION}")):
            try:
                versions = gbd.name[len(core) + 1 : -len(CORE_DELTA_EXTENSION)].split(".")
                goal, current = (v[1:].replace("_", ".") for v in versions)
                gbl, base, _ = self._core_paths(core, goal, current)
                if (
                    not gbl.exists()
                    or not base.exists()
                    or not core_delta_names(gbd.read_bytes(), base.read_bytes(), gbl.read_bytes())
                ):
                    gbd.unlink(missing_ok=True)
            except (OSError, ValueError) as exc:
                log.warning("Core delta: %s not checked: %s", gbd.name, exc)

    def prepare_core_delta(self, target: str, goal: str, current: str) -> str | None:
        """Write the core delta to ``target``'s ``goal`` from a node running ``current`` (versions as "1.7").

        Returns its file name, or None when there is none to send: no GBL for
        the goal, no copy of the current one, the two the same, or a delta
        not worth sending (core_delta.make_core_delta). The node then fetches
        the GBL.
        """
        if target not in _self_targets() or not _VERSION.match(goal) or not _VERSION.match(current):
            return None
        if goal == current:
            return None
        gbl, base, gbd = self._core_paths(target, goal, current)
        if not gbl.exists() or not base.exists():
            return None
        # Judged by content: a GBL uploaded again, or restored with old times,
        # is another build. Checking expands both GBLs, so a delta checked once
        # is not checked again while none of the three files was replaced or
        # changed (a file's inode and change time move with either).
        if gbd.exists() and self._core_checked.get(gbd.name) == _identity(gbd, base, gbl):
            return gbd.name
        goal_gbl, base_gbl = gbl.read_bytes(), base.read_bytes()
        if gbd.exists() and core_delta_names(gbd.read_bytes(), base_gbl, goal_gbl):
            self._core_checked[gbd.name] = _identity(gbd, base, gbl)
            return gbd.name
        made_from = hashlib.sha256(goal_gbl + base_gbl).hexdigest()
        if (gbd.name, made_from) in self._not_worth:
            return None
        try:
            delta = make_core_delta(base_gbl, goal_gbl)
        except ValueError as exc:
            log.warning("Core delta: %s not made: %s", gbd.name, exc)
            delta = None
        if delta is None:
            self._not_worth.add((gbd.name, made_from))
            gbd.unlink(missing_ok=True)
            return None
        tmp = gbd.with_name(f".{gbd.name}.tmp")
        tmp.write_bytes(delta)
        tmp.chmod(0o644)
        tmp.replace(gbd)
        self._core_checked[gbd.name] = _identity(gbd, base, gbl)
        log.info("Core delta: %s, %d B for %d B", gbd.name, len(delta), gbl.stat().st_size)
        return gbd.name

    def invalidate_scan_cache(self) -> None:
        """Drop the cached directory scan so the next read re-scans the TFTP root.

        Call this after any out-of-band mutation of the TFTP directory
        (uploads, deletes, manual file drops) so ``get_available_versions``
        and friends reflect the current filesystem state without waiting for
        the ``_SCAN_TTL_SEC`` TTL to expire.
        """
        self._scan_cache = None

    def delete_firmware(self, processor: str, version: str) -> bool:
        """Delete a firmware file. Returns True if it existed and was removed."""
        path = self.get_firmware_path(processor, version)
        if path is None:
            return False
        # Verify path is within tftp_root (defense in depth)
        try:
            path.resolve().relative_to(self._tftp_root.resolve())
        except ValueError:
            return False
        try:
            path.unlink()
        except FileNotFoundError:
            return False
        signed = signed_form_path(path)
        if signed is not None:
            # The signed form the upload wrote beside it goes with it.
            signed.unlink(missing_ok=True)
        if processor == APP_PROCESSOR:
            # So does the bundle's transit file.
            path.with_name(transit_filename(path.name)).unlink(missing_ok=True)
            # Its deltas; the bundle itself stays among the bases.
            for fpd in path.parent.glob(path.name[: -len(BUNDLE_FILE_EXTENSION)] + "." + "?" * 16 + DELTA_EXTENSION):
                fpd.unlink(missing_ok=True)
        # Invalidate the scan cache so the deletion is reflected immediately.
        self.invalidate_scan_cache()
        return True
