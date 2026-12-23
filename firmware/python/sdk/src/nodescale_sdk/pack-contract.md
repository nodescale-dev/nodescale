<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# The pack contract: what is stable

A pack plugs into NodeScale through two things: its manifest (`pack.yaml`, checked against
`pack.schema.json` beside this page) and its gateway registration (`PackRegistration`, returned
by the callable `spec.gateway.registration` names, with the `PackServices` its lifespan services
return, both in the gateway's `src/composition/contract.py`, the `DeviceKind`s it declares, in
`src/core/devices/rules/device_classification.py`, the `AlarmCatalogEntry`s it declares, in
`src/core/alarms/catalog.py`, the `WritePolicy`s it declares, in
`src/core/devices/rules/write_policies.py`, the `FeatureSetFields` it declares, in
`src/core/devices/rules/feature_set_fields.py`, the `TagTypeAction`s it declares, in
`src/core/asset_tags/tag_types.py`, the `LibraryKind`s it declares, in
`src/core/firmware/rules/library_kinds.py`, the `ChangeClass`es it gives its view-model fields, in
`src/core/devices/rules/vm_field_classes.py`, and the `PackViewInputs` its view-model builders read, in
`src/core/devices/rules/pack_view_builders.py`). This page labels every field of each
**stable** or **experimental**.

- **Stable**: a pack may rely on it. It is not removed or retyped without a recorded decision,
  a note in the changelog, and an update to the contract snapshot. When the contract reaches its
  first versioned release, the stable fields are that version.
- **Experimental**: it works today and may still change or go between releases. Use it, and
  read the changelog when you update the framework.

A new field is always optional, so no existing pack has to set it, and it starts experimental.

The gateway's `src/composition/contract_snapshot.json` records each registration field with its
type and label, and `tests/unit/composition/test_contract_snapshot.py` fails when a stable field
is removed or retyped, or when a field has no label. The same test checks this page against the
snapshot; `tests/test_pack_contract_page.py` in this package checks the manifest table against
the schema. The manifest's `apiVersion` stays `v1alpha2` until that first versioned release.

## `PackRegistration`

The core's `pwr` set reports a battery generically: charging, full, a fault, not measured. A pack
brings a device's own charging and power behaviour, and the wording that goes with it, through
the hooks below and its data-model fragment.

`broadcast_status_provider` gives the 16-bit status word every mesh advertisement carries. The
pack defines the word's bits and when they change, for example a "maintenance mode" bit its nodes
act on as soon as they hear the gateway; the core sends the word and never reads it. One pack at
most gives it; with none, every advertisement carries 0. A node application reads the word with
`nodescale.net.gateway_status()`.

`heater_mode_labels` is a wording hook: the label a product gives each value of the `pwr` feature's
mode property (`htrMode`), where the core's neutral words do not say enough. A value the pack
leaves out keeps the core's label.

A product that reports more about power than the core's generic reading serves its own power model
and fills it. It registers the model as the `power_status` response model (it declares the core
`PowerStatus` fields, in their order, and adds its own), nests that same class at `status.power`
in its device detail model, and gives `power_status_fields`: a function from the reported `pwr`
values to the model's further fields, by name. One pack at most gives it.

`schema_descriptions` replaces the description of a schema (`"Schema"`) or of one of its
properties (`"Schema.property"`, served names) in the served OpenAPI document; a key that names
nothing there stops the document's build. `device_noun` is the plural the gateway's sentences use
for many devices ("All 12 devices reachable."), `devices` unless one pack names its own.
`command_summary_params` names the command parameters copied, in that order, into the event a
command records; the core names none.

| Field | Label | Type | Note |
|---|---|---|---|
| `PackRegistration.id` | stable | `str` |  |
| `PackRegistration.routers` | stable | `tuple[APIRouter, ...]` |  |
| `PackRegistration.diag_routers` | stable | `tuple[APIRouter, ...]` |  |
| `PackRegistration.dev_routers` | stable | `tuple[APIRouter, ...]` |  |
| `PackRegistration.diag_handlers` | stable | `Mapping[str, Callable[..., Any]]` |  |
| `PackRegistration.lifespan_services` | stable | `tuple[Callable[[LifespanContext], PackServices], ...]` |  |
| `PackRegistration.view_model_variants` | stable | `tuple[type[Any], ...]` |  |
| `PackRegistration.view_model_builders` | experimental | `Mapping[str, Callable[[Any, dict[str, Any], Any], Any]]` | new in this release |
| `PackRegistration.site_rollup` | experimental | `SiteRollupContribution \| None` |  |
| `PackRegistration.state_inits` | experimental | `tuple[StateInit, ...]` |  |
| `PackRegistration.orm_models` | stable | `tuple[Any, ...]` |  |
| `PackRegistration.migrations` | experimental | `Path \| None` | no pack has run a migration on a fielded gateway yet |
| `PackRegistration.exception_handlers` | stable | `tuple[Any, ...]` |  |
| `PackRegistration.mock_templates` | stable | `Mapping[str, Any]` |  |
| `PackRegistration.mock_verbs` | stable | `Mapping[str, Callable[..., Any]]` |  |
| `PackRegistration.mock_firmware` | stable | `tuple[tuple[str, str, int], ...]` |  |
| `PackRegistration.mock_scenarios` | stable | `Path \| None` |  |
| `PackRegistration.mock_control_routers` | experimental | `tuple[APIRouter, ...]` | new in this release |
| `PackRegistration.data_model_fragments` | stable | `tuple[Fragment, ...]` |  |
| `PackRegistration.seeds` | experimental | `tuple[Any, ...]` |  |
| `PackRegistration.multicast_fota_roles` | experimental | `Mapping[str, Mapping[str, str]]` |  |
| `PackRegistration.vocabularies` | experimental | `Mapping[str, tuple[str, ...]]` | new in this release |
| `PackRegistration.device_kinds` | stable | `tuple[DeviceKind, ...]` |  |
| `PackRegistration.alarm_catalogs` | stable | `tuple[AlarmCatalogEntry, ...]` |  |
| `PackRegistration.broadcast_state` | experimental | `Callable[[Callable[[], Any]], Any] \| None` |  |
| `PackRegistration.broadcast_status_provider` | experimental | `Callable[[int], BroadcastStatusProvider] \| None` | new in this release |
| `PackRegistration.radio_protocols` | experimental | `tuple[RadioProtocol, ...]` |  |
| `PackRegistration.status_options` | experimental | `frozenset[str]` |  |
| `PackRegistration.write_policies` | experimental | `Mapping[str, WritePolicy]` | new in this release |
| `PackRegistration.alarm_thresholds` | experimental | `Callable[[AlarmThresholdContext], AlarmThresholdSource] \| None` | new in this release |
| `PackRegistration.install_feature_set` | experimental | `str \| None` | new in this release |
| `PackRegistration.feature_set_fields` | experimental | `Mapping[str, FeatureSetFields]` | new in this release |
| `PackRegistration.response_models` | experimental | `Mapping[str, type[Any]]` | new in this release |
| `PackRegistration.tag_types` | experimental | `Mapping[str, TagTypeAction]` | new in this release |
| `PackRegistration.vm_field_classes` | experimental | `Mapping[str, Mapping[str, ChangeClass]]` | new in this release |
| `PackRegistration.device_registrations` | experimental | `tuple[DeviceTypeRegistration, ...]` | new in this release |
| `PackRegistration.hot_routes` | experimental | `Path \| None` | new in this release |
| `PackRegistration.feed_events` | experimental | `Mapping[str, Callable[[Any], Mapping[str, Any]] \| None]` | new in this release |
| `PackRegistration.feed_quiet_commands` | experimental | `frozenset[str]` | new in this release |
| `PackRegistration.alarm_scope_properties` | experimental | `frozenset[tuple[str, str]]` | new in this release |
| `PackRegistration.heater_mode_labels` | experimental | `Mapping[int, str]` | new in this release |
| `PackRegistration.power_status_fields` | experimental | `PowerStatusFields \| None` | new in this release |
| `PackRegistration.schema_descriptions` | experimental | `Mapping[str, str]` | new in this release |
| `PackRegistration.device_noun` | experimental | `str \| None` | new in this release |
| `PackRegistration.command_summary_params` | experimental | `tuple[str, ...]` | new in this release |
| `PackRegistration.wall_clock_fields` | experimental | `frozenset[str]` | new in this release |
| `PackRegistration.critical_alarm_types` | experimental | `frozenset[str]` | new in this release |
| `PackRegistration.store_records` | experimental | `tuple[PackStoreRecord, ...]` | new in this release |
| `PackRegistration.discovered_device_defaults` | experimental | `tuple[Callable[[Any, Any, str], None], ...]` | new in this release |
| `PackRegistration.volatile_state_chain_fields` | experimental | `frozenset[str]` | new in this release |
| `PackRegistration.library_kinds` | experimental | `tuple[LibraryKind, ...]` | new in this release |
| `PackRegistration.image_targets` | experimental | `tuple[ImageTarget, ...]` | new in this release |
| `PackRegistration.app_hold_effects` | experimental | `Mapping[str, str]` | new in this release |
| `PackRegistration.display_units` | experimental | `tuple[DisplayUnitSetting, ...]` | new in this release |
| `PackRegistration.status_rows` | experimental | `tuple[StatusRow, ...]` | new in this release |
| `PackRegistration.gateway_derived_alarms` | experimental | `frozenset[tuple[str, int]]` | new in this release |

## `PackServices`

`poll_handlers` are a pack's own steps in every poll's ingest. The core calls each factory once
with a `PollHandlerDeps` (the alarm registry and the node registry) and runs the handler it
returns, `(store, result)`, on every poll after its own alarm handlers, in pack order and in list
order within a pack. A handler that raises an alarm with no bit on the node names it in
`PackRegistration.gateway_derived_alarms`, by feature set and alarm id: acknowledging it then
writes nothing to the node, and the node's alarm masks never clear it, so the handler returns it
to normal itself. An id the firmware reports stops startup, since that bit is the node's to
report: a `node` alarm bit, or one the set's alarm catalog names (a mapped id, or one below its
slot count). So do the gateway's offline alarm (`node` 63) and a set no alarm catalog describes:
a set learned from an application takes its alarms from its spec.

| Field | Label | Type | Note |
|---|---|---|---|
| `PackServices.ingestion_handlers` | stable | `list[Callable[..., Any]]` |  |
| `PackServices.pre_view_model_handlers` | stable | `list[Callable[..., Any]]` |  |
| `PackServices.diag_views` | stable | `dict[str, Any]` |  |
| `PackServices.provided` | stable | `dict[str, Any]` |  |
| `PackServices.start_late` | stable | `Callable[[LateLifespanContext], Awaitable[dict[str, Any]]] \| None` |  |
| `PackServices.command_handlers` | experimental | `dict[str, CommandHandler]` | new in this release |
| `PackServices.on_command_service` | experimental | `list[Callable[[Any], None]]` | new in this release |
| `PackServices.on_device_removed` | experimental | `list[Callable[[str, str], None]]` | new in this release |
| `PackServices.fleet_aggregates` | experimental | `dict[str, Callable[[FleetReadContext], AggregateParts[Any]]]` | new in this release |
| `PackServices.dashboard_contributions` | experimental | `list[Callable[[DashboardRead], Mapping[str, Any]]]` | new in this release |
| `PackServices.on_device_commissioned` | experimental | `list[Callable[[str, datetime], None]]` | new in this release |
| `PackServices.commissioning_summary_contributions` | experimental | `list[Callable[[CommissioningSummaryRead], Mapping[str, Any]]]` | new in this release |
| `PackServices.view_context` | experimental | `ViewContextSource \| None` | new in this release |
| `PackServices.advertise_gate` | experimental | `Callable[[MeshService], None] \| None` | new in this release |
| `PackServices.telemetry_emitters` | experimental | `list[TelemetryEmitter]` | new in this release |
| `PackServices.poll_handlers` | experimental | `list[Callable[[PollHandlerDeps], Callable[[Any, Any], None]]]` | new in this release |

## `DeviceKind`

Each kind a pack declares in `PackRegistration.device_kinds`. `in_service_toggle` says whether a
node of the kind is put in and out of service; `in_service_moves_hardware` whether doing so lets
it move something (unset counts as yes, and only a kind that declares false lets an agent put its
nodes in service). The core names one kind of its own, the reference application's `env_sensor`.
A pack also registers its kinds with `register_device_kinds` when its package is imported, as it
registers its data-model fragment: the classification table takes no new kind once read, so
the kinds are in it before anything classifies a device or builds a route from the table.

`out_of_service` reads the operator's out-of-service act from a node's reported feature sets
(`FeatureData`, a set's name to its data or None) and answers True when the operator has taken
the device out of service: the one thing that leaves a device out of the fleet tallies (totals,
alarm counts, the dashboard). It is asked of every node, so it answers False for a node that
reports none of the sets it reads. Unset, the kind's devices are always in service.

`label` is the kind's name in a sentence a person reads ("Weather station"), where a list names
each device's kind (the network rename's device list, `typeLabel`). Unset, those lists name none.

`reports_battery` says the kind's devices report a battery (the core's `pwr` set): the battery
views that filter by kind, a pack's included, accept the kind, and refuse any kind without it.

`motion_source` names a reported property whose change shows that a device of the kind moved: a
(feature set, property) pair whose value changes as the device moves. The node's motion
(`Node.motion`, read by a pack's view-model builder) is its change from one applied poll to the
next. Unset, the kind's devices report no motion.

`temperatures` reads a node's latest temperatures, in degrees Celsius, from its reported feature
sets (`FeatureData`): one value per channel, None for a channel with no reading. They feed the
device's temperature trend (`GET /api/v1/nodes/{node_id}/temperature-trends`), the site's
(`GET /api/v1/monitoring/temperature-trends`) and the readings beside the device's alarm history.
It is asked of every node, and the first kind with a reading wins, so it answers an empty list
for a node that reports none of the sets it reads. Unset, the kind's devices report no
temperatures.

| Field | Label | Type | Note |
|---|---|---|---|
| `DeviceKind.kind` | stable | `str` |  |
| `DeviceKind.role` | stable | `str` |  |
| `DeviceKind.priority` | stable | `int` |  |
| `DeviceKind.in_service_toggle` | experimental | `bool` | new in this release |
| `DeviceKind.in_service_moves_hardware` | experimental | `bool \| None` | new in this release |
| `DeviceKind.flag` | experimental | `KindFlag \| None` | new in this release |
| `DeviceKind.out_of_service` | experimental | `Callable[[FeatureData], bool] \| None` | new in this release |
| `DeviceKind.label` | experimental | `str \| None` | new in this release |
| `DeviceKind.reports_battery` | experimental | `bool` | new in this release |
| `DeviceKind.motion_source` | experimental | `tuple[str, str] \| None` | new in this release |
| `DeviceKind.temperatures` | experimental | `Callable[[FeatureData], list[float \| None]] \| None` | new in this release |

## `KindFlag`

A kind's boolean filter on the device list, the alarm list and its counts, and the dashboard,
which a `DeviceKind` declares in `flag`. `field` is its snake-case name (`is_<kind>`): the query
parameter is its camel-case form (`KindFlag.alias`), and so is the response field a pack's
summary model declares for it. `description` is the parameter's description, and `short_name` the
kind's value in the device list's single-select `deviceType` filter and its key in that filter's
counts. The filters appear in the order the kinds were registered; a product whose kinds carry no
flag serves neither the booleans nor `deviceType`, and a kind without one is filtered by `role`.

| Field | Label | Type | Note |
|---|---|---|---|
| `KindFlag.field` | experimental | `str` | new in this release |
| `KindFlag.description` | experimental | `str` | new in this release |
| `KindFlag.short_name` | experimental | `str` | new in this release |

## `DeviceTypeRegistration`

A sub-aggregate per device of one kind, which a pack declares in
`PackRegistration.device_registrations`. `registry` builds the registry that keeps the kind's
sub-aggregates; the composition root calls it once per app, and the pack reads the registry back
with `device_registry.sub_registry(kind)` (`LateLifespanContext.device_registry` and
`FleetReadContext.device_registry`). On each poll whose feature sets
include one of `discriminators` (unset: the sets of the role the kind's `DeviceKind` names), the
device registry creates the device's sub-aggregate if it has none and hands it the poll's feature
data through `ingest`; it removes the sub-aggregate once the node no longer reports any of them.
`on_online_poll` runs on every answered poll of a device that holds one, with the node, whatever
the poll carried. The registrations route in the order given.

| Field | Label | Type | Note |
|---|---|---|---|
| `DeviceTypeRegistration.kind` | experimental | `str` | new in this release |
| `DeviceTypeRegistration.ingest` | experimental | `Callable[[Any, Mapping[str, Any]], None]` | new in this release |
| `DeviceTypeRegistration.discriminators` | experimental | `frozenset[str] \| None` | new in this release |
| `DeviceTypeRegistration.registry` | experimental | `Callable[[], SubAggregateRegistry] \| None` | new in this release |
| `DeviceTypeRegistration.on_online_poll` | experimental | `Callable[[Any, Node], None] \| None` | new in this release |

## `AlarmCatalogEntry`

Each board's alarm vocabulary a pack declares in `PackRegistration.alarm_catalogs`. `ext` holds
namespaced values (`"<pack>.<capability>"` keys) for a board whose data the other fields do not
cover; `label` names the board in a fallback alarm label. `board` is the board's alarm codec
(`src.core.alarms.boards.AlarmBoard`), for a board whose alarms a scan of its `count` slots cannot
read: the engine asks it for the board's events, the readings its threshold alarms follow, whether
its masks are the whole truth about its alarms, and whether every sensor it watches has failed.
`severities` gives each alarm id its tier (`critical`, `warning` or `info`), read from the alarm
block of the set's spec with `src.core.alarms.learned_alarms.bit_tiers`; an id with none takes its
type's tier.

| Field | Label | Type | Note |
|---|---|---|---|
| `AlarmCatalogEntry.feature_set` | stable | `str` |  |
| `AlarmCatalogEntry.type_map` | stable | `Mapping[int, str]` |  |
| `AlarmCatalogEntry.messages` | stable | `Mapping[int, str]` |  |
| `AlarmCatalogEntry.default_type` | stable | `str \| None` |  |
| `AlarmCatalogEntry.count` | stable | `int \| None` |  |
| `AlarmCatalogEntry.ext` | experimental | `Mapping[str, Any]` |  |
| `AlarmCatalogEntry.label` | experimental | `str \| None` |  |
| `AlarmCatalogEntry.board` | experimental | `AlarmBoard \| None` | new in this release |
| `AlarmCatalogEntry.severities` | experimental | `Mapping[int, str]` | new in this release |

## `WritePolicy`

One feature set's write rules, which a pack declares in `PackRegistration.write_policies`
under the set's name.
`riders` maps a property to the properties written with it every time, with their values; a
write that names a rider itself keeps its own value. `fleet_refusals` maps a property to why a
fleet property job may not write it. `optimistic` names the properties whose write rebuilds the
device's view model at once, so the next read shows the pending value rather than waiting for
the device's next poll. `requires_app_set` maps a property to the values a node that reports no
`app` feature set is not sent, each with the reason; both property write doors send the rest of
the batch.

| Field | Label | Type | Note |
|---|---|---|---|
| `WritePolicy.riders` | experimental | `Mapping[str, Mapping[str, Any]]` | new in this release |
| `WritePolicy.fleet_refusals` | experimental | `Mapping[str, str]` | new in this release |
| `WritePolicy.optimistic` | experimental | `frozenset[str]` | new in this release |
| `WritePolicy.requires_app_set` | experimental | `Mapping[str, Mapping[Any, str]]` | new in this release |

## `LibraryKind`

A kind of file a pack keeps in the gateway's firmware library, beside the core's radio images
and application bundles, which a pack declares in `PackRegistration.library_kinds`. `name` is
the kind as the library lists it (lower-case letters and digits, starting with a letter, none of
the image targets' ids and `app`; the library refuses a kind without one); its files are named
`<name>-v<major>_<minor>.bin`. `fault` takes a whole uploaded file and returns why it is not an
image of the kind, or None when it is; a kind with no `fault` takes any file. The library stores, lists, serves and deletes those files, and no rollout targets them.

| Field | Label | Type | Note |
|---|---|---|---|
| `LibraryKind.name` | experimental | `str` | new in this release |
| `LibraryKind.fault` | experimental | `Callable[[bytes], str \| None] \| None` | new in this release |

## `FeatureSetFields`

What one feature set fills in the core's responses, which a pack declares in
`PackRegistration.feature_set_fields` under the set's name. `summary` takes the node (None for a
device never polled) and every feature set the device reported, and returns fields of the
device's list row; it runs only for a device that reported the set. Its fields are laid over the
ones the core built, and must be fields of the model the product serves for the list
(`PackRegistration.response_models`). `detail` does the same for one device's detail
(`GET /api/v1/nodes/{node_id}`): it also takes a `DetailContext` (the node id, the
alarm manager and the database session, either of which may be None) and returns fields of the
model the product serves for the detail.

| Field | Label | Type | Note |
|---|---|---|---|
| `FeatureSetFields.summary` | experimental | `SummaryFields \| None` | new in this release |
| `FeatureSetFields.detail` | experimental | `DetailFields \| None` | new in this release |

## `TagTypeAction`

One asset tag type's name and action, which a pack declares in `PackRegistration.tag_types` under
the value the API carries. `preset` is the preset a device near a tag of the type is put in, in
the pack's numbering, or None; `lights_lamp` says whether such a tag lights the
nearest device's identify lamp. The core lists the types and parses their values; the pack acts on
them.

| Field | Label | Type | Note |
|---|---|---|---|
| `TagTypeAction.display_name` | experimental | `str` | new in this release |
| `TagTypeAction.description` | experimental | `str` | new in this release |
| `TagTypeAction.preset` | experimental | `int \| None` | new in this release |
| `TagTypeAction.lights_lamp` | experimental | `bool` | new in this release |

## `ChangeClass`

How one field of a pack's view-model variant changes, which a pack declares in
`PackRegistration.vm_field_classes`: under the serialized (camelCase) name of the sub-model its
variant adds, each field's path relative to it (dotted, `[]` for a list's items). `STABLE` moves
only when the device's state does; `VOLATILE_AT_SOURCE` is real data that moves on most polls;
`REQUEST_TIME` moves with the clock or poll timing and stays out of the view-model change key, at
the variant's top level and inside every classified sub-model. The core classifies the fields
every variant shares (`BASE_FIELD_CLASSES`, which a sub-model that repeats them reuses). A unit
test fails on a field of a composed variant that no class covers, and two packs classifying one
sub-model are refused at start.

| Value | Label | Note |
|---|---|---|
| `ChangeClass.STABLE` | experimental | new in this release |
| `ChangeClass.VOLATILE_AT_SOURCE` | experimental | new in this release |
| `ChangeClass.REQUEST_TIME` | experimental | new in this release |

## `AlarmThresholdContext` and `AlarmThresholdSource`

Where the alarm engine gets each device's alarm thresholds. A pack declares a builder in
`PackRegistration.alarm_thresholds`; a product composes at most one. The core calls it once,
when it builds the alarm cache, with an `AlarmThresholdContext`: the hydrated Store and the
cache. The source it returns writes each device's thresholds into the cache
(`set_thresholds_for_node`, `clear_node`) and keeps them current, usually by observing
the Store. The engine asks it `channel_name(node_id, channel)`, the name a device gives a
sensor channel or None for the generic name, when it names an alarm, and
`describe(node_id)`, what the source knows of the device by field name, for the alarm
diagnostics. Without a source no device has thresholds and every channel takes its generic name.

A threshold is a mapping keyed by `alarm_id`. The engine reads `channel` (the sensor channel the
alarm is measured on), `threshold_trip`, `threshold_rtn`, `description` and, optionally, `unit`
(the unit the levels and the channel's readings are in, such as `"°C"`, `"%RH"` or `"V"`); a
source may keep keys of its own beside them. The core has no unit of its own: an alarm raised on
a threshold carries its `unit`, the alarm detail serves it as `thresholdUnit`, and the console
shows the alarm's levels and values in it, converting only a `"°C"` value to the site's
temperature unit. A threshold with no `unit` is shown as a bare number. By default the engine words an alarm after its channel and cause,
follows the reading on `channel` while the alarm is active, and records nothing more.

A source may also implement any of the `AlarmThresholdRules` methods, which the engine calls
when present, to decide what its own keys mean:

- `alarm_message(causality, threshold, channel_names)`: the alarm's wording;
  `channel_names(channel)` names a device's channel.
- `alarm_value(threshold, readings)`: the value an active alarm follows, from the board's
  readings; None leaves the value as it was. Called only when `channel` is within the readings.
- `alarm_record(node_id, threshold)`: fields recorded on the alarm when it is raised, with
  `threshold` None for an alarm with none. They appear in the alarm's history entry and never
  replace a field the core records.
- `alarm_detail(threshold, record, readings)`: fields of the alarm's detail computed when it is
  read, from the threshold, the alarm's record and the board's readings (None when unknown).

| Field | Label | Type | Note |
|---|---|---|---|
| `AlarmThresholdContext.store` | experimental | `Any` | new in this release |
| `AlarmThresholdContext.thresholds` | experimental | `Any` | new in this release |
| `AlarmThresholdSource.channel_name` | experimental | `(str, int) -> str \| None` | new in this release |
| `AlarmThresholdSource.describe` | experimental | `(str) -> Mapping[str, Any]` | new in this release |
| `AlarmThresholdRules.alarm_message` | experimental | `(str, Mapping[str, Any], Callable[[int], str \| None] \| None) -> str` | new in this release |
| `AlarmThresholdRules.alarm_value` | experimental | `(Mapping[str, Any], Sequence[Any]) -> Any` | new in this release |
| `AlarmThresholdRules.alarm_record` | experimental | `(str, Mapping[str, Any] \| None) -> Mapping[str, Any]` | new in this release |
| `AlarmThresholdRules.alarm_detail` | experimental | `(Mapping[str, Any] \| None, Mapping[str, Any], Sequence[Any] \| None) -> Mapping[str, Any]` | new in this release |

## `PackViewInputs`

What a view-model builder (`PackRegistration.view_model_builders`) gets beyond the node and the
fields every variant shares. The gateway builds it and a pack only reads it, so a new field may
come without a default.

| Field | Label | Type | Note |
|---|---|---|---|
| `PackViewInputs.now` | experimental | `datetime` | new in this release |
| `PackViewInputs.sync_states` | experimental | `Mapping[str, Mapping[str, Any]] \| None` | new in this release |
| `PackViewInputs.context` | experimental | `Mapping[str, Any] \| None` | new in this release |

## Manifest keys (`pack.yaml`)

| Key | Label | Note |
|---|---|---|
| `apiVersion` | stable | |
| `kind` | stable | |
| `metadata` | stable | |
| `metadata.name` | stable | |
| `metadata.title` | stable | |
| `spec` | stable | |
| `spec.version` | stable | |
| `spec.owner` | stable | |
| `spec.depends` | stable | |
| `spec.requires` | stable | |
| `spec.requires.nodescale` | stable | |
| `spec.gateway` | stable | |
| `spec.gateway.package` | stable | |
| `spec.gateway.registration` | stable | |
| `spec.gateway.borderRouterDefault` | stable | |
| `spec.gateway.mockScenario` | stable | |
| `spec.device` | stable | |
| `spec.device.modbusRedirect` | stable | |
| `spec.web` | stable | |
| `spec.web.package` | stable | |
| `spec.web.export` | stable | |
| `spec.dataModel` | stable | |
| `spec.dataModel.fragment` | stable | |
| `spec.dataModel.symbol` | stable | |
| `spec.dataModel.keyRange` | stable | |
| `spec.firmware` | stable | |
| `spec.firmware.apps` | stable | |
| `spec.cloud` | stable | |
| `spec.cloud.commands` | stable | |
| `spec.agent` | experimental | new in this release |
| `spec.agent.path` | experimental | |
