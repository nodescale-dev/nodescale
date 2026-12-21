# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Resolving a route's ``{radio}`` to the mesh it runs.

Its own module rather than part of gateway_deps, so a router can import it
without gateway_deps' chain into the persistence adapters.
"""

from __future__ import annotations

from typing import Any

from fastapi import Depends, Request

from src.api.dependencies._resolver import _resolve_from_state
from src.core.gateway.use_cases.services.thread_joiners import ThreadJoiners
from src.infrastructure.errors import ApiError

MESH_NOT_FOUND = "urn:problem-type:mesh-not-found"
MESH_OPERATION_UNSUPPORTED = "urn:problem-type:mesh-operation-unsupported"


async def get_meshes(request: Request) -> Any:
    """Get the meshes the gateway runs (``border_router.radios.Mesh``) from app.state.

    Raises:
        ApiError: If the mesh service is not initialized.
    """
    return _resolve_from_state(request, "meshes", tuple)


def get_thread_joiners(request: Request) -> ThreadJoiners:
    """Get the nodes each Thread mesh's commissioner was asked to admit (``ThreadJoiners``) from app.state.

    Raises:
        ApiError: If it is not initialized.
    """
    return _resolve_from_state(request, "thread_joiners", ThreadJoiners)


def mesh_named(meshes: Any, mesh_id: str) -> Any:
    """The running mesh on radio ``mesh_id``.

    Raises:
        ApiError: 404 when the radio runs no mesh.
    """
    for mesh in meshes:
        if mesh.id == mesh_id:
            return mesh
    raise ApiError(
        status=404,
        title="Mesh Not Found",
        detail=f"Radio '{mesh_id}' runs no mesh.",
        type_uri=MESH_NOT_FOUND,
    )


async def get_network_mesh(radio: str, meshes: Any = Depends(get_meshes)) -> Any:
    """The mesh on ``{radio}`` whose network the ``/meshes/{radio}/network`` routes act on.

    Those routes drive the Wi-SUN border router (wsbrd), so the radio must
    run the Wi-SUN mesh. Declare it after the route's role dependency, so a
    caller without the role gets 403 before any answer about the radio.

    Raises:
        ApiError: 404 when the radio runs no mesh; 409
            ``mesh-operation-unsupported`` when its mesh is not the Wi-SUN one.
    """
    mesh = mesh_named(meshes, radio)
    if mesh.technology != "wisun":
        raise ApiError(
            status=409,
            title="Mesh Operation Unsupported",
            detail=f"The {mesh.technology} mesh on radio '{radio}' does not support this operation.",
            type_uri=MESH_OPERATION_UNSUPPORTED,
        )
    return mesh
