# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Compose what the packs' lifespan services hand the core, once.

Each pack's lifespan builders return a ``PackServices`` each. The lifespan
reads them through one ``ComposedPackServices``: every list field joined in
pack order, every per-pack field paired with its pack's id, and the services
the packs provide by name merged, with a name two packs provide stopping
startup. The packs' late starts extend the provided services, checked again
with them.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import TYPE_CHECKING, Any

from src.composition.conflicts import check_provided

if TYPE_CHECKING:
    from collections.abc import Callable, Mapping, Sequence

    from src.composition.contract import LateLifespanContext, PackServices

__all__ = ["ComposedPackServices"]


@dataclass(frozen=True, slots=True)
class ComposedPackServices:
    """What the packs' lifespan services hand the core, joined.

    ``built`` pairs each pack's id with what one of its lifespan builders
    returned, in pack order. ``provided`` is every service a pack provides
    the core by name (``CorePort``); a name no pack provides reads as None,
    as a service that failed to start does. Every other field is joined
    when it is read, so it carries what each pack holds by then.
    """

    built: tuple[tuple[str, PackServices], ...]
    provided: dict[str, Any]

    @classmethod
    def of(cls, built: Sequence[tuple[str, PackServices]]) -> ComposedPackServices:
        """Join ``built``; raises ``PackConflictError`` when two packs provide one name."""
        check_provided((pack_id, served.provided) for pack_id, served in built)
        provided: dict[str, Any] = {}
        for _, served in built:
            provided.update(served.provided)
        return cls(built=tuple(built), provided=provided)

    @property
    def _services(self) -> tuple[PackServices, ...]:
        return tuple(served for _, served in self.built)

    @property
    def ingestion_handlers(self) -> list[Callable[..., Any]]:
        """Every pack's ingestion handler factories, in pack order."""
        return [make for served in self._services for make in served.ingestion_handlers]

    @property
    def poll_handlers(self) -> list[Callable[..., Any]]:
        """Every pack's poll handler factories, in pack order and in list order within a pack."""
        return [make for served in self._services for make in served.poll_handlers]

    @property
    def pre_view_model_handlers(self) -> list[Callable[..., Any]]:
        """Every pack's handler factories that run before the view-model cache, in pack order."""
        return [make for served in self._services for make in served.pre_view_model_handlers]

    @property
    def diag_views(self) -> dict[str, Any]:
        """Every pack's diagnostic views, by name."""
        views: dict[str, Any] = {}
        for served in self._services:
            views.update(served.diag_views)
        return views

    @property
    def telemetry_emitters(self) -> list[Any]:
        """Every pack's timer emitters, in pack order."""
        return [emitter for served in self._services for emitter in served.telemetry_emitters]

    @property
    def on_device_removed(self) -> tuple[Callable[[str, str], None], ...]:
        """What each pack forgets when a device is deleted."""
        return tuple(hook for served in self._services for hook in served.on_device_removed)

    @property
    def on_device_commissioned(self) -> tuple[Callable[..., None], ...]:
        """What each pack starts when a device finishes commissioning."""
        return tuple(hook for served in self._services for hook in served.on_device_commissioned)

    @property
    def dashboard_contributions(self) -> tuple[Callable[..., Mapping[str, Any]], ...]:
        """What each pack adds to the dashboard read."""
        return tuple(c for served in self._services for c in served.dashboard_contributions)

    @property
    def commissioning_summary_contributions(self) -> tuple[Callable[..., Mapping[str, Any]], ...]:
        """What each pack adds to the commissioning summary."""
        return tuple(c for served in self._services for c in served.commissioning_summary_contributions)

    @property
    def fleet_aggregates(self) -> list[tuple[str, Mapping[str, Any]]]:
        """Each pack's fleet aggregates, with its id."""
        return [(pack_id, served.fleet_aggregates) for pack_id, served in self.built]

    @property
    def command_handlers(self) -> list[tuple[str, Mapping[str, Any]]]:
        """Each pack's command handlers, with its id."""
        return [(pack_id, served.command_handlers) for pack_id, served in self.built]

    async def start_late(self, context: LateLifespanContext) -> None:
        """Run every pack's late start, in pack order, adding what each provides to ``provided``.

        Raises ``PackConflictError`` when a name a late start provides is
        another pack's, at its start or late.
        """
        late_provided: list[tuple[str, dict[str, Any]]] = []
        for pack_id, served in self.built:
            if served.start_late is not None:
                late = await served.start_late(context)
                late_provided.append((pack_id, late))
                self.provided.update(late)
        check_provided([*((pack_id, served.provided) for pack_id, served in self.built), *late_provided])
