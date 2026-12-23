# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Every core devices module imports on its own, in a fresh interpreter.

A pack or a product's tests may import any module first, before the app or
the rest of the tree has loaded. An import cycle that a usual import order
hides then fails with "partially initialized module". The modules here sit
on the cycle core and the mesh slice share: core imports src.mesh
submodules, and src.mesh re-exports core's ports and SyncStatus, so those
re-exports resolve on first use, never at import.
"""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

import pytest

SERVER = Path(__file__).resolve().parents[3]

MODULES = (
    "src.core.devices.ports",
    "src.core.devices.use_cases.commands.commands_domain",
    "src.core.devices.use_cases.property_sync_manager",
    "src.core.devices.use_cases.desired_persistence",
    "src.core.devices.rules.bulk_job_confirmation",
    "src.mesh",
)


@pytest.mark.parametrize("module", MODULES)
def test_module_imports_alone(module: str) -> None:
    result = subprocess.run(  # noqa: S603 -- this interpreter, a module name the test names
        [sys.executable, "-c", f"import {module}"],
        cwd=SERVER,
        capture_output=True,
        text=True,
        timeout=120,
        check=False,
    )
    assert result.returncode == 0, result.stderr


def test_mesh_reexports_resolve_to_core() -> None:
    import src.mesh as mesh
    from src.core.devices.ports import MeshServicePort, TransportNodeView
    from src.core.devices.use_cases.commands.commands_domain import SyncStatus

    assert mesh.MeshServicePort is MeshServicePort
    assert mesh.TransportNodeView is TransportNodeView
    assert mesh.SyncStatus is SyncStatus
    with pytest.raises(AttributeError):
        _ = mesh.NoSuchName  # type: ignore[attr-defined]
