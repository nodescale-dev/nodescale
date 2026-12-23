# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Firmware upload API routes."""

import asyncio
import logging
from pathlib import Path
from typing import Any

from fastapi import APIRouter, Depends, File, Query, Request, UploadFile

from src.api.authz.require import min_role, require_role
from src.api.dependencies import get_firmware_provider, get_key_store
from src.core.auth.roles import Role
from src.core.firmware.rules.image_targets import IMAGE_TARGETS
from src.core.firmware.site_key import join_line, site_public, site_signer
from src.core.firmware.use_cases.commands.upload_firmware import FirmwareStorageError, FirmwareUploadError
from src.core.firmware.use_cases.commands.upload_firmware import upload_firmware as uc_upload_firmware
from src.core.firmware.use_cases.schemas.firmware_responses import FirmwareUploadResponse, SiteKeyResponse
from src.infrastructure.config import get_settings
from src.infrastructure.errors import ApiError
from src.infrastructure.response.envelope import ApiResponse, envelope

log = logging.getLogger(__name__)

router = APIRouter()


@router.get("/site-key", response_model=ApiResponse[SiteKeyResponse], dependencies=[min_role(Role.OPERATOR)])
async def get_site_key(
    key_store: Any = Depends(get_key_store),
) -> ApiResponse[SiteKeyResponse]:
    """The public half of the gateway's site key, which signs every bundle uploaded here.

    A secure node installs only bundles its site key signed, so an operator gives
    each node this key over its USB console (``join_line``). The key is made on
    first use, here or at the first upload. Its private half never leaves the
    gateway. Operator: reading it makes the key, and setting nodes up is an operator's.
    """
    point, fingerprint = site_public(key_store)  # a public key is refused with 409 (PublicSiteKeyError)
    return envelope(SiteKeyResponse(point=point.hex(), fingerprint=fingerprint, join_line=join_line(point)))


@router.post("/upload", response_model=ApiResponse[FirmwareUploadResponse])
async def upload_firmware(
    request: Request,
    file: UploadFile = File(..., description="Firmware file to upload"),
    overwrite: bool = Query(False, description="Overwrite existing file if present"),  # noqa: FBT001
    _user: dict[str, Any] = Depends(require_role(Role.OPERATOR)),
    firmware_provider: Any = Depends(get_firmware_provider),
    key_store: Any = Depends(get_key_store),
) -> ApiResponse[FirmwareUploadResponse]:
    """Upload a firmware file to the TFTP directory.

    Validates the firmware filename, GBL file header, file size, disk space,
    and processor type. Writes atomically via temp file + fsync + rename.

    Requires the operator role: operators load the images they roll out, and
    delete them and change the firmware settings too.
    """
    settings = get_settings()
    username = _user.get("username", "unknown")
    learned_schema_service = getattr(request.app.state, "learned_schema_service", None)
    try:
        result = await uc_upload_firmware(
            file=file,
            overwrite=overwrite,
            content_length_header=request.headers.get("content-length"),
            tftp_root_str=settings.FIRMWARE_TFTP_ROOT,
            max_size_mb=settings.FIRMWARE_MAX_UPLOAD_SIZE_MB,
            min_disk_margin_mb=settings.FIRMWARE_MIN_DISK_MARGIN_MB,
            max_stored_per_processor=settings.FIRMWARE_MAX_STORED_PER_PROCESSOR,
            username=username,
            check_feature_sets=learned_schema_service.check_bundle if learned_schema_service is not None else None,
            sign_digest=site_signer(key_store),
        )
    except FirmwareUploadError as exc:
        raise ApiError(
            status=exc.http_status,
            title=exc.title,
            detail=exc.detail,
            type_uri=exc.type_uri,
        ) from exc
    except FirmwareStorageError as exc:
        raise ApiError(
            status=exc.http_status,
            title=exc.title,
            detail=exc.detail,
            type_uri=exc.type_uri,
        ) from exc

    # The upload command writes directly to the TFTP root, so the provider's
    # in-memory directory scan cache (30s TTL) doesn't see the new file until
    # it expires. Drop the cache so the very next GET /firmware/available —
    # which the gateway-web library tab fires immediately after upload to
    # confirm — reflects the new firmware. Symmetric with delete_firmware.
    if hasattr(firmware_provider, "invalidate_scan_cache"):
        firmware_provider.invalidate_scan_cache()
    # A bundle's transit file (.fpz) goes beside it, for the cores that fetch
    # it, and a self-applied target's GBL is kept as a base for core deltas;
    # compressing takes a second or two, so off the event loop.
    keeps = result.processor == "app" or IMAGE_TARGETS.applies_self(result.processor)
    if keeps and hasattr(firmware_provider, "sync_transit"):
        await asyncio.to_thread(firmware_provider.sync_transit)

    if result.filename.endswith(".fpk"):
        node_log_service = getattr(request.app.state, "node_log_service", None)
        await _learn_from_bundle(
            Path(settings.FIRMWARE_TFTP_ROOT) / result.filename, node_log_service, learned_schema_service
        )

    return envelope(result)


async def _learn_from_bundle(path: Path, node_log_service: Any, learned_schema_service: Any) -> None:
    """Give the node log a stored bundle's strings and learn its feature sets.

    Best-effort: the upload stands without either. The bundle is read once, in
    a worker thread, so the event loop serves every other request meanwhile.
    """
    if node_log_service is None and learned_schema_service is None:
        return
    try:
        blob = await asyncio.to_thread(path.read_bytes)
    except OSError as exc:
        if node_log_service is not None:
            log.warning("node log: no strings from %s: %s", path.name, exc)
        if learned_schema_service is not None:
            log.warning("learned sets: cannot read %s: %s", path.name, exc)
        return

    # A bundle's strings join the node log's dictionary, so its records decode,
    # those already read included.
    if node_log_service is not None:
        try:
            node_log_service.add_bundle(blob, path.name)
        except (OSError, ValueError) as exc:
            log.warning("node log: no strings from %s: %s", path.name, exc)

    # A bundle's own feature sets are learned, so a node running it decodes them
    # (an upload whose sets cannot be learned was refused above).
    if learned_schema_service is not None:
        try:
            learned_schema_service.add_bundle(blob, path.name)
        except OSError as exc:
            log.warning("learned sets: cannot read %s: %s", path.name, exc)
