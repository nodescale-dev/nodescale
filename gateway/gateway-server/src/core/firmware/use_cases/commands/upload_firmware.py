# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Upload firmware command — all business logic for the firmware upload flow.

The command performs every pre-read and post-stream validation step and writes
atomically via a temp file + fsync + rename pattern. Everything after the
streamed read (the fsync, the whole-file checks, the signing, the duplicate
hash and the rename) runs in one worker thread, so a large image never holds
up the event loop. Never imports FastAPI or raises ApiError directly; callers
translate ``FirmwareUploadError`` exceptions into HTTP responses.
"""

from __future__ import annotations

import asyncio
import contextlib
import hashlib
import logging
import os
import shutil
import stat
from pathlib import Path
from typing import TYPE_CHECKING, Optional

from src.core.firmware.constants import (
    APP_PROCESSOR,
    BUNDLE_FILE_EXTENSION,
    BUNDLE_FILENAME_PATTERN,
    BUNDLE_MIN_FILE_SIZE_BYTES,
    BUNDLE_SIGNED_EXTENSION,
    FIRMWARE_FILENAME_PATTERN,
    FIRMWARE_MIN_FILE_SIZE_BYTES,
)
from src.core.firmware.rules.bundle_delta import DELTA_EXTENSION
from src.core.firmware.rules.bundle_rules import (
    BundleError,
    bundle_id,
    parse_bundle,
    parse_bundle_filename,
    sign_bundle,
    validate_bundle_prefix,
)
from src.core.firmware.rules.bundle_schemas import LearnError
from src.core.firmware.rules.bundle_transit import transit_filename
from src.core.firmware.rules.image_targets import image_processors
from src.core.firmware.rules.library_kinds import LIBRARY_KINDS, LibraryKind
from src.core.firmware.rules.upload_rules import (
    check_disk_space_sufficient,
    check_firmware_count_within_limit,
    check_path_within_root,
    check_size_within_limits,
    files_are_identical,
    validate_gbl_header,
    validate_processor_supported,
)
from src.core.firmware.use_cases.schemas.firmware_responses import FirmwareUploadResponse

if TYPE_CHECKING:
    from collections.abc import Callable, Iterator

    from fastapi import UploadFile

log = logging.getLogger(__name__)

UPLOAD_CHUNK_SIZE = 65_536  # 64 KB chunks for streaming


# ---------------------------------------------------------------------------
# Domain-style exceptions (translated to HTTP by the handler)
# ---------------------------------------------------------------------------


class FirmwareUploadError(Exception):
    """Base class for firmware upload errors."""

    def __init__(
        self,
        detail: str,
        *,
        http_status: int = 400,
        type_uri: str = "urn:problem-type:firmware-upload-error",
        title: str = "Bad Request",
    ) -> None:
        self.detail = detail
        self.http_status = http_status
        self.type_uri = type_uri
        self.title = title
        super().__init__(detail)


class FirmwareStorageError(FirmwareUploadError):
    """Raised for disk/permission issues during upload."""

    def __init__(self, detail: str, *, http_status: int = 500) -> None:
        super().__init__(
            detail,
            http_status=http_status,
            type_uri="urn:problem-type:firmware-storage-error",
            title="Server Error",
        )


# ---------------------------------------------------------------------------
# Filename helper (kept here because command owns parsing)
# ---------------------------------------------------------------------------


def parse_firmware_filename(filename: str) -> Optional[tuple[str, str]]:
    """Parse firmware filename to extract processor and version.

    Returns:
        Tuple of (processor, version) if valid, None otherwise.
        Version is returned as "major.minor" format (e.g., "1.2").
    """
    match = FIRMWARE_FILENAME_PATTERN.match(filename)
    if not match:
        return None
    processor = match.group("processor")
    major = match.group("major")
    minor = match.group("minor")
    return processor, f"{major}.{minor}"


def is_bundle_filename(filename: str) -> bool:
    """An upload whose name ends .fpk is an application bundle, not a .gbl image."""
    return filename.lower().endswith(BUNDLE_FILE_EXTENSION)


# ---------------------------------------------------------------------------
# Internal helpers
# ---------------------------------------------------------------------------


def _count_firmware_for_processor(tftp_root: Path, processor: str) -> int:
    """Count firmware files for a specific processor in the TFTP directory.

    For ``app`` this is every bundle, whatever application it carries: the
    limit is on what the library stores, per kind.
    """
    if not tftp_root.exists():
        return 0
    count = 0
    for entry in tftp_root.iterdir():
        if not entry.is_file():
            continue
        if processor == APP_PROCESSOR:
            if BUNDLE_FILENAME_PATTERN.match(entry.name):
                count += 1
            continue
        library = LIBRARY_KINDS.parse(entry.name)
        if library is not None:
            if library[0].name == processor:
                count += 1
            continue
        match = FIRMWARE_FILENAME_PATTERN.match(entry.name)
        if match and match.group("processor") == processor:
            count += 1
    return count


def _check_bundle(temp_path: Path, filename: str, version: str, username: str) -> None:
    """Verify a whole uploaded bundle, and that its name says what its header says.

    The node fetches ``<app>-<version>.fpk`` for the goal ``<app>@<version>``,
    and installs whatever the header says it is; a file whose name disagrees
    with its header would install something other than what the rollout named.
    Bundles are small (tens of KB), so the whole file is read once here.
    """
    try:
        header = parse_bundle(temp_path.read_bytes())
    except BundleError as exc:
        log.warning("Upload rejected: invalid bundle (file=%s, user=%s): %s", filename, username, exc)
        raise FirmwareUploadError(f"Invalid application bundle '{filename}': {exc}") from exc
    if header.bundle_id != version:
        log.warning(
            "Upload rejected: bundle name/header mismatch (file=%s, header=%s, user=%s)",
            filename,
            header.bundle_id,
            username,
        )
        raise FirmwareUploadError(
            f"Bundle filename '{filename}' does not match its header, which names "
            f"{header.app} {header.version}: rename the file '{header.filename}'"
        )


def _check_feature_sets(temp_path: Path, filename: str, username: str, check: Callable[[bytes], None]) -> None:
    """Refuse a bundle whose own feature sets this gateway could not read a node by."""
    try:
        check(temp_path.read_bytes())
    except LearnError as exc:
        log.warning("Upload rejected: feature sets (file=%s, user=%s): %s", filename, username, exc)
        raise FirmwareUploadError(
            f"Bundle '{filename}' carries feature sets this gateway cannot use: {exc}",
            http_status=422,
            title="Unprocessable Content",
            type_uri="urn:problem-type:bundle-feature-sets",
        ) from exc


def _write_signed_form(bundle_path: Path, sign_digest: Callable[[bytes], bytes] | None) -> None:
    """Write ``<app>-<version>.sfpk``, the bundle at ``bundle_path`` signed by the site key.

    The original stays as it was uploaded: a core built before signatures
    refuses a signed bundle and fetches only the ``.fpk``, while a core that
    reads them fetches the ``.sfpk`` first (``firmware/core/ota/bundle.h``).
    With no signer, any signed form left from before is removed, so a node
    never fetches a signature over an older upload's bytes.
    """
    signed_path = bundle_path.with_suffix(BUNDLE_SIGNED_EXTENSION)
    if sign_digest is None:
        signed_path.unlink(missing_ok=True)
        return
    try:
        signed = sign_bundle(bundle_path.read_bytes(), sign_digest)
    except Exception as e:  # the key store's own errors are not the core's to name
        # The original is stored; a secure node refuses it until it is signed.
        signed_path.unlink(missing_ok=True)
        raise FirmwareStorageError(
            f"The bundle was stored but not signed, so a secure node will refuse it: "
            f"the gateway's site key could not sign ({e}). Upload it again once the key is usable."
        ) from e
    temp = signed_path.with_name(f".{signed_path.name}.tmp")
    try:
        temp.write_bytes(signed)
        temp.chmod(stat.S_IRUSR | stat.S_IWUSR | stat.S_IRGRP | stat.S_IROTH)  # 0o644, as the TFTP daemon reads it
        temp.replace(signed_path)
    finally:
        temp.unlink(missing_ok=True)


def _check_library_image(kind: LibraryKind, temp_path: Path, filename: str, username: str) -> None:
    """Verify a whole uploaded image of a pack's library kind by the kind's own check.

    These images are small, so the whole file is read once here. A kind with
    no check takes any file.
    """
    if kind.fault is None:
        return
    fault = kind.fault(temp_path.read_bytes())
    if fault is not None:
        log.warning("Upload rejected: invalid %s image (file=%s, user=%s): %s", kind.name, filename, username, fault)
        raise FirmwareUploadError(f"Invalid {kind.name} image '{filename}': {fault}")


@contextlib.contextmanager
def _temp_removed_on_error(temp_path: Path) -> Iterator[None]:
    """Remove the upload's temp file when the body fails, and say a storage failure in the upload's words."""
    try:
        yield
    except FirmwareUploadError:
        temp_path.unlink(missing_ok=True)
        raise
    except PermissionError as e:
        temp_path.unlink(missing_ok=True)
        raise FirmwareStorageError("Cannot write firmware file: permission denied") from e
    except OSError as e:
        temp_path.unlink(missing_ok=True)
        raise FirmwareStorageError(f"Cannot write firmware file: {e}") from e


def _drop_made_from(bundle_path: Path) -> None:
    """Remove the files the gateway made from the bundle at *bundle_path*: its transit file (.fpz)
    and the deltas to it (``<app>-<version>.<base>.fpd``, ``base`` 16 hex digits, so a version
    that only begins with this one keeps its own)."""
    made = [bundle_path.with_name(transit_filename(bundle_path.name))]
    made += bundle_path.parent.glob(f"{bundle_path.name[: -len(BUNDLE_FILE_EXTENSION)]}.{'?' * 16}{DELTA_EXTENSION}")
    for path in made:
        with contextlib.suppress(OSError):
            path.unlink(missing_ok=True)


@contextlib.contextmanager
def _signed_form_set_aside(bundle_path: Path) -> Iterator[None]:
    """Keep the bundle's signed form (.sfpk) off its name while the body replaces the bundle.

    The signed form carries a valid signature and the name the new build's will have: left in
    place until the new one is written, a node or a campaign would take the old build from it.
    It moves to a hidden name, which nothing serves, and is deleted once the body succeeds; if
    the body fails, the old bundle is still in place and gets its signed form back. A signed
    form that cannot be moved raises before the body runs, so the bundle is not replaced."""
    signed = bundle_path.with_suffix(BUNDLE_SIGNED_EXTENSION)
    aside = signed.with_name(f".{signed.name}.old")
    try:
        signed.replace(aside)
    except FileNotFoundError:
        yield
        return
    try:
        yield
    except BaseException:
        try:
            aside.replace(signed)
        except OSError:
            log.exception("The bundle %s was not replaced and its signed form could not be restored", bundle_path.name)
        raise
    aside.unlink(missing_ok=True)


def _compute_file_sha256(file_path: Path) -> str:
    """Compute SHA-256 of an existing file by reading in chunks."""
    hasher = hashlib.sha256()
    with file_path.open("rb") as f:
        while True:
            chunk = f.read(UPLOAD_CHUNK_SIZE)
            if not chunk:
                break
            hasher.update(chunk)
    return hasher.hexdigest()


# ---------------------------------------------------------------------------
# Command entry point
# ---------------------------------------------------------------------------


async def upload_firmware(  # noqa: C901
    *,
    file: UploadFile,
    overwrite: bool,
    content_length_header: str | None,
    tftp_root_str: str,
    max_size_mb: int,
    min_disk_margin_mb: int,
    max_stored_per_processor: int,
    username: str = "unknown",
    check_feature_sets: Callable[[bytes], None] | None = None,
    sign_digest: Callable[[bytes], bytes] | None = None,
) -> FirmwareUploadResponse:
    """Execute the firmware upload command.

    Performs all 18 validation and write steps.  Raises ``FirmwareUploadError``
    (or its subclass ``FirmwareStorageError``) on failure; returns a typed
    ``FirmwareUploadResponse`` on success.

    *check_feature_sets*, when given, reads a bundle's own feature sets and
    raises ``LearnError`` to refuse it (the learned schema service's
    ``check_bundle``).

    *sign_digest*, when given, signs a SHA-256 digest with the gateway's site
    key (r then s); every bundle accepted is then also written signed, as
    ``<app>-<version>.sfpk`` beside the original (``_write_signed_form``).
    """
    # 1. Validate filename is provided
    if not file.filename:
        log.warning("Upload rejected: no filename provided (user=%s)", username)
        raise FirmwareUploadError("Filename is required")

    # 2. Validate filename matches expected pattern. A .fpk is an application
    # bundle (processor "app", version "<app>@<version>"); <kind>-v<m>_<n>.bin is
    # an image of a kind a pack registered; anything else must name a .gbl image.
    is_bundle = is_bundle_filename(file.filename)
    library = LIBRARY_KINDS.parse(file.filename)
    library_kind = library[0] if library is not None else None
    if library is not None:
        processor, version = library[0].name, library[1]
    elif is_bundle:
        parsed_bundle = parse_bundle_filename(file.filename)
        if not parsed_bundle:
            log.warning("Upload rejected: invalid bundle filename '%s' (user=%s)", file.filename, username)
            raise FirmwareUploadError(
                f"Invalid bundle filename '{file.filename}'. "
                "Expected format: {app}-{version}.fpk (e.g., envsensor-0.3.0.fpk), where the "
                "application name is 1 to 23 of [a-z0-9_] and the version 1 to 15 of [A-Za-z0-9.+-]"
            )
        bundle_app, bundle_version = parsed_bundle
        processor, version = APP_PROCESSOR, bundle_id(bundle_app, bundle_version)
    else:
        parsed = parse_firmware_filename(file.filename)
        if not parsed:
            log.warning("Upload rejected: invalid filename '%s' (user=%s)", file.filename, username)
            raise FirmwareUploadError(
                f"Invalid firmware filename '{file.filename}'. "
                "Expected format: {processor}-v{major}_{minor}.gbl "
                f"({', '.join(image_processors()) or 'no image targets here'}), "
                "{app}-{version}.fpk for an application bundle, "
                "or {kind}-v{major}_{minor}.bin for a kind a pack registers"
                + (f" ({', '.join(LIBRARY_KINDS.names())})" if LIBRARY_KINDS.names() else " (none here)")
            )

        processor, version = parsed

        # 3. Validate processor is supported
        images = image_processors()
        if not validate_processor_supported(processor, images):
            log.warning(
                "Upload rejected: unsupported processor '%s' in '%s' (user=%s)",
                processor,
                file.filename,
                username,
            )
            raise FirmwareUploadError(
                f"Unsupported processor '{processor}'. Supported processors: {', '.join(images) or 'none here'}"
            )

    # 4. Early Content-Length rejection (advisory — not a security check)
    max_size_bytes = max_size_mb * 1024 * 1024
    content_length = content_length_header
    if content_length and content_length.isdigit() and int(content_length) > max_size_bytes:
        log.warning(
            "Upload rejected: Content-Length %s exceeds limit %d (file=%s, user=%s)",
            content_length,
            max_size_bytes,
            file.filename,
            username,
        )
        raise FirmwareUploadError(
            f"Content-Length ({int(content_length) / (1024 * 1024):.1f} MB) "
            f"exceeds maximum allowed size ({max_size_mb} MB)",
            http_status=413,
            title="Payload Too Large",
        )

    # 5. Resolve TFTP root
    tftp_root = Path(tftp_root_str)
    try:
        tftp_root.mkdir(parents=True, exist_ok=True)
    except PermissionError as e:
        raise FirmwareStorageError("Cannot create firmware directory: permission denied") from e
    except OSError as e:
        raise FirmwareStorageError(f"Cannot create firmware directory: {e}") from e

    # 6. Path traversal defense-in-depth
    unresolved_path = tftp_root / file.filename
    target_path = unresolved_path.resolve()
    root_resolved = tftp_root.resolve()
    if not check_path_within_root(str(target_path), str(root_resolved)):
        log.warning(
            "Upload rejected: path traversal detected (file=%s, resolved=%s, user=%s)",
            file.filename,
            target_path,
            username,
        )
        raise FirmwareUploadError("Invalid firmware filename")

    # 7. Symlink protection
    if unresolved_path.is_symlink():
        log.warning(
            "Upload rejected: target is symlink (path=%s, user=%s)",
            target_path,
            username,
        )
        raise FirmwareUploadError("Cannot overwrite symlink target")

    # 8. Check disk space
    margin_bytes = min_disk_margin_mb * 1024 * 1024
    try:
        disk_usage = shutil.disk_usage(str(root_resolved))
    except OSError as e:
        raise FirmwareStorageError(f"Cannot check disk space: {e}") from e

    estimated_size = int(content_length) if (content_length and content_length.isdigit()) else 0
    if estimated_size > 0 and not check_disk_space_sufficient(
        available_bytes=disk_usage.free,
        file_size_bytes=estimated_size,
        margin_bytes=margin_bytes,
    ):
        log.warning(
            "Upload rejected: insufficient disk space (available=%dMB, needed=%dMB, user=%s)",
            disk_usage.free // (1024 * 1024),
            (estimated_size + margin_bytes) // (1024 * 1024),
            username,
        )
        raise FirmwareUploadError(
            f"Insufficient disk space. Available: {disk_usage.free // (1024 * 1024)} MB, "
            f"Required: {(estimated_size + margin_bytes) // (1024 * 1024)} MB "
            f"(includes {min_disk_margin_mb} MB safety margin)",
            http_status=507,
            title="Insufficient Storage",
            type_uri="urn:problem-type:firmware-storage-error",
        )

    # 9. Check per-processor firmware count
    if not (overwrite and target_path.exists()):
        current_count = _count_firmware_for_processor(root_resolved, processor)
        if not check_firmware_count_within_limit(
            current_count=current_count,
            max_count=max_stored_per_processor,
        ):
            log.warning(
                "Upload rejected: firmware count limit reached (%d/%d for %s, user=%s)",
                current_count,
                max_stored_per_processor,
                processor,
                username,
            )
            raise FirmwareUploadError(
                f"Maximum firmware files for processor '{processor}' reached "
                f"({max_stored_per_processor}). "
                "Delete an existing version before uploading a new one.",
                http_status=409,
                title="Conflict",
                type_uri="urn:problem-type:firmware-storage-error",
            )

    # 10. Conflict check
    if target_path.exists() and not overwrite:
        log.warning(
            "Upload rejected: file exists without overwrite flag (file=%s, user=%s)",
            file.filename,
            username,
        )
        raise FirmwareUploadError(
            f"Firmware file '{file.filename}' already exists. Use ?overwrite=true to replace it.",
            http_status=409,
            title="Conflict",
            type_uri="urn:problem-type:firmware-conflict",
        )

    # --- Streaming write to temp file ---

    temp_path = root_resolved / f".{file.filename}.tmp"
    hasher = hashlib.sha256()
    total_size = 0
    header_validated = False

    with _temp_removed_on_error(temp_path):
        fd = os.open(str(temp_path), os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
        received = False  # once true, the worker thread owns fd and closes it
        try:
            while True:
                chunk = await file.read(UPLOAD_CHUNK_SIZE)
                if not chunk:
                    break

                # A pack's library image is checked whole, by its kind's
                # own check, once the file is written.
                if not header_validated and library_kind is None:
                    if is_bundle:
                        if not validate_bundle_prefix(chunk):
                            log.warning(
                                "Upload rejected: invalid bundle magic (file=%s, user=%s)",
                                file.filename,
                                username,
                            )
                            raise FirmwareUploadError(
                                "File does not appear to be an application bundle. "
                                "Invalid header magic bytes (expected FPK1)."
                            )
                    elif not validate_gbl_header(chunk):
                        log.warning(
                            "Upload rejected: invalid GBL header (file=%s, user=%s)",
                            file.filename,
                            username,
                        )
                        raise FirmwareUploadError(
                            "File does not appear to be a valid GBL firmware file. Invalid header magic bytes."
                        )
                    header_validated = True

                total_size += len(chunk)

                if total_size > max_size_bytes:
                    log.warning(
                        "Upload rejected: size exceeded during streaming (file=%s, user=%s)",
                        file.filename,
                        username,
                    )
                    raise FirmwareUploadError(f"Firmware file size exceeds maximum allowed size ({max_size_mb} MB)")

                hasher.update(chunk)
                os.write(fd, chunk)
            received = True
        finally:
            if not received:
                os.close(fd)

    checksum = hasher.hexdigest()
    filename = file.filename

    def store() -> FirmwareUploadResponse:  # noqa: C901
        """Everything after the read, in a worker thread: flush, check the whole file, sign, rename."""
        with _temp_removed_on_error(temp_path):
            try:
                os.fsync(fd)
            finally:
                os.close(fd)

            if total_size == 0:
                log.warning(
                    "Upload rejected: empty file (file=%s, user=%s)",
                    filename,
                    username,
                )
                raise FirmwareUploadError("Firmware file is empty")

            if library_kind is not None:
                min_size, kind = 1, f"{library_kind.name} image"
            elif is_bundle:
                min_size, kind = BUNDLE_MIN_FILE_SIZE_BYTES, "bundle"
            else:
                min_size, kind = FIRMWARE_MIN_FILE_SIZE_BYTES, "GBL file"
            if not check_size_within_limits(
                total_size,
                min_bytes=min_size,
                max_bytes=max_size_bytes,
            ):
                log.warning(
                    "Upload rejected: size %d outside limits [%d, %d] (file=%s, user=%s)",
                    total_size,
                    min_size,
                    max_size_bytes,
                    filename,
                    username,
                )
                raise FirmwareUploadError(
                    f"Firmware file size ({total_size} bytes) is below the minimum "
                    f"expected size for a valid {kind} ({min_size} bytes)"
                )

            if is_bundle:
                _check_bundle(temp_path, filename, version, username)
                if check_feature_sets is not None:
                    _check_feature_sets(temp_path, filename, username, check_feature_sets)
            elif library_kind is not None:
                _check_library_image(library_kind, temp_path, filename, username)

            # Post-streaming disk space re-check when Content-Length was absent
            if estimated_size == 0:
                disk_usage_post = shutil.disk_usage(str(root_resolved))
                if not check_disk_space_sufficient(
                    available_bytes=disk_usage_post.free,
                    file_size_bytes=0,  # Already written to temp
                    margin_bytes=margin_bytes,
                ):
                    raise FirmwareUploadError(
                        "Disk space critically low after write",
                        http_status=507,
                        title="Insufficient Storage",
                        type_uri="urn:problem-type:firmware-storage-error",
                    )

            # Hash-based duplicate detection
            if overwrite and target_path.exists():
                existing_hash = _compute_file_sha256(target_path)
                if files_are_identical(checksum, existing_hash):
                    log.info(
                        "Upload skipped (identical file): %s checksum=%s (user=%s)",
                        filename,
                        checksum[:12],
                        username,
                    )
                    temp_path.unlink(missing_ok=True)
                    if is_bundle:
                        _write_signed_form(target_path, sign_digest)
                    return FirmwareUploadResponse(
                        filename=filename,
                        processor=processor,
                        version=version,
                        size_bytes=total_size,
                        checksum=checksum,
                        message="Firmware already up to date (identical file)",
                    )

            # A bundle uploaded again over another build: the files made from
            # the old one go first, and its signed form is kept off its name
            # until the new bundle is in place, so no node or campaign is
            # served the old build.
            replacing = is_bundle and target_path.exists()
            if replacing:
                _drop_made_from(target_path)

            # Atomic rename: temp → target
            with _signed_form_set_aside(target_path) if replacing else contextlib.nullcontext():
                temp_path.replace(target_path)

            # Ensure correct permissions for TFTP daemon
            target_path.chmod(stat.S_IRUSR | stat.S_IWUSR | stat.S_IRGRP | stat.S_IROTH)  # 0o644
            if is_bundle:
                _write_signed_form(target_path, sign_digest)

        log.info(
            "Firmware uploaded: %s (processor=%s, version=%s, size=%d, checksum=%s, overwrite=%s, user=%s)",
            filename,
            processor,
            version,
            total_size,
            checksum[:12],
            overwrite,
            username,
        )

        return FirmwareUploadResponse(
            filename=filename,
            processor=processor,
            version=version,
            size_bytes=total_size,
            checksum=checksum,
            message="Firmware uploaded successfully",
        )

    return await asyncio.to_thread(store)
