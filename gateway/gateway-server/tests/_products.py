# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The packs a test composes when it names no product.

Tests build for the reference application. Tests that need its models or
mock-node templates without booting its app take its packs from here, and the
root ``conftest.py`` composes them before every test (the mock-node templates
and the pack registries).

This is the seam for a product that runs these fixtures against its own packs:
its conftest calls ``set_default_test_packs`` once, at import, with a function
that returns them, and every caller of ``default_test_packs`` gets them, the
per-test reset included. ``tests/README.md`` lists the rest of what such a
conftest does.

The packs are built once per test process: building a registration constructs
the pack's routers, and the result is only read.
"""

from __future__ import annotations

from typing import TYPE_CHECKING

if TYPE_CHECKING:
    from collections.abc import Callable, Iterable

    from src.composition.contract import PackRegistration


def _reference_packs() -> Iterable[PackRegistration]:
    from src.composition.demo import packs

    return packs()


_source: Callable[[], Iterable[PackRegistration]] = _reference_packs
_built: tuple[PackRegistration, ...] | None = None


def default_test_packs() -> tuple[PackRegistration, ...]:
    """The packs tests compose: the reference application's, unless a product set its own."""
    global _built
    if _built is None:
        _built = tuple(_source())
    return _built


def set_default_test_packs(packs: Callable[[], Iterable[PackRegistration]] | None) -> None:
    """Make ``packs()`` what ``default_test_packs`` returns, or the reference application's for None.

    ``packs`` is called on the first read, not here, so a conftest can name it
    before the packs' own modules are ready to build registrations. Call this
    before the first test runs: a test that already read the packs keeps what
    it read.
    """
    global _source, _built
    _source = packs if packs is not None else _reference_packs
    _built = None
