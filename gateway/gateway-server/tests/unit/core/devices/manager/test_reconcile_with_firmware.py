# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Unit tests for AlarmManager.reconcile_with_firmware()."""

import pytest

from src.core.alarms.use_cases.alarm_manager import AlarmManager, AlarmState
from src.mesh.features_desc import NODE_SET


def _make_alarm(node_id: str, alarm_id: int, feature_set: str = "probe") -> AlarmState:
    """Create a minimal AlarmState for testing."""
    return AlarmState(
        node_id=node_id,
        alarm_id=alarm_id,
        causality="threshold",
        feature_set=feature_set,
        message=f"Test alarm {alarm_id}",
    )


@pytest.fixture
def manager() -> AlarmManager:
    return AlarmManager(history_duration_hours=24)


@pytest.mark.unit
class TestReconcileWithFirmware:
    def test_clears_stale_alarm_when_bitmask_zero(self, manager: AlarmManager) -> None:
        """Alarm should be auto-archived when firmware reports all bitmasks as 0."""
        alarm = _make_alarm("wp1", 5, "probe")
        manager._add_active_alarm(alarm)
        assert ("wp1", "probe", 5) in manager.active_alarms

        cleared = manager.reconcile_with_firmware("wp1", {"probe": 0, "pump": 0})

        assert cleared == 1
        assert ("wp1", "probe", 5) not in manager.active_alarms
        assert alarm.id not in manager.alarms_by_id
        assert len(manager.alarm_history) == 1

    def test_keeps_alarm_when_firmware_active(self, manager: AlarmManager) -> None:
        """Alarm should NOT be removed when firmware still reports it active."""
        alarm = _make_alarm("wp1", 5, "probe")
        manager._add_active_alarm(alarm)

        cleared = manager.reconcile_with_firmware("wp1", {"probe": 1 << 5, "pump": 0})

        assert cleared == 0
        assert ("wp1", "probe", 5) in manager.active_alarms

    def test_keeps_alarm_when_firmware_rtn(self, manager: AlarmManager) -> None:
        """Alarm should NOT be removed when firmware reports it as RTN (pending ack).

        The reported mask is active | RTN, so an RTN-only bit counts as reported.
        """
        alarm = _make_alarm("wp1", 5, "probe")
        manager._add_active_alarm(alarm)

        cleared = manager.reconcile_with_firmware("wp1", {"probe": 1 << 5, "pump": 0})

        assert cleared == 0
        assert ("wp1", "probe", 5) in manager.active_alarms

    def test_second_board_reconciles_against_its_own_mask(self, manager: AlarmManager) -> None:
        """Each board's alarms reconcile against that board's reported bits."""
        alarm = _make_alarm("wp1", 10, "pump")
        manager._add_active_alarm(alarm)

        cleared = manager.reconcile_with_firmware("wp1", {"probe": 0, "pump": 0})

        assert cleared == 1
        assert ("wp1", "pump", 10) not in manager.active_alarms

    def test_second_board_alarm_kept_when_active(self, manager: AlarmManager) -> None:
        """A board's alarm stays when firmware still reports it."""
        alarm = _make_alarm("wp1", 10, "pump")
        manager._add_active_alarm(alarm)

        cleared = manager.reconcile_with_firmware("wp1", {"probe": 0, "pump": 1 << 10})

        assert cleared == 0
        assert ("wp1", "pump", 10) in manager.active_alarms

    def test_mixed_feature_sets(self, manager: AlarmManager) -> None:
        """Alarms from different feature sets reconcile independently."""
        probe_alarm = _make_alarm("wp1", 3, "probe")
        pump_alarm = _make_alarm("wp1", 10, "pump")
        manager._add_active_alarm(probe_alarm)
        manager._add_active_alarm(pump_alarm)

        # probe alarm 3 still active, pump alarm 10 cleared
        cleared = manager.reconcile_with_firmware("wp1", {"probe": 1 << 3, "pump": 0})

        assert cleared == 1
        assert ("wp1", "probe", 3) in manager.active_alarms  # kept
        assert ("wp1", "pump", 10) not in manager.active_alarms  # cleared

    def test_does_not_touch_other_nodes(self, manager: AlarmManager) -> None:
        """Reconciliation only affects the specified node."""
        alarm_wp1 = _make_alarm("wp1", 5, "probe")
        alarm_wp2 = _make_alarm("wp2", 5, "probe")
        manager._add_active_alarm(alarm_wp1)
        manager._add_active_alarm(alarm_wp2)

        cleared = manager.reconcile_with_firmware("wp1", {"probe": 0, "pump": 0})

        assert cleared == 1
        assert ("wp1", "probe", 5) not in manager.active_alarms
        assert ("wp2", "probe", 5) in manager.active_alarms  # untouched

    def test_a_board_not_reported_is_never_judged(self, manager: AlarmManager) -> None:
        """An alarm of a board absent from the reported masks is kept."""
        manager._add_active_alarm(_make_alarm("wp1", 2, "scanned"))

        cleared = manager.reconcile_with_firmware("wp1", {"probe": 0})

        assert cleared == 0
        assert ("wp1", "scanned", 2) in manager.active_alarms

    def test_node_alarms_untouched_by_the_other_masks(self, manager: AlarmManager) -> None:
        """reconcile_with_firmware never judges node; it has its own reconcile."""
        alarm = _make_alarm("wp1", 0, NODE_SET)
        manager._add_active_alarm(alarm)

        cleared = manager.reconcile_with_firmware("wp1", {"probe": 0, "pump": 0})

        assert cleared == 0
        assert ("wp1", NODE_SET, 0) in manager.active_alarms

    def test_lowbatt_reconciles_against_the_node_mask(self, manager: AlarmManager) -> None:
        manager._add_active_alarm(_make_alarm("wp1", 0, NODE_SET))

        kept = manager.reconcile_node_alarms_with_firmware("wp1", node_alarms_active=1 << 0, node_alarms_rtn=0)
        assert kept == 0

        cleared = manager.reconcile_node_alarms_with_firmware("wp1", node_alarms_active=0, node_alarms_rtn=0)
        assert cleared == 1
        assert ("wp1", NODE_SET, 0) not in manager.active_alarms

    def test_retired_synthetic_battery_alarm_is_archived(self, manager: AlarmManager) -> None:
        """An id-62 battery alarm restored from before the gateway stopped synthesizing
        it has no firmware bit to clear it; the first reported node mask archives it."""
        manager._add_active_alarm(_make_alarm("wp1", 62, NODE_SET))

        cleared = manager.reconcile_node_alarms_with_firmware("wp1", node_alarms_active=0, node_alarms_rtn=0)

        assert cleared == 1
        assert ("wp1", NODE_SET, 62) not in manager.active_alarms

    def test_offline_alarm_is_never_reconciled(self, manager: AlarmManager) -> None:
        """The gateway owns the offline alarm; no firmware mask speaks for it."""
        manager._add_active_alarm(_make_alarm("wp1", 63, NODE_SET))
        manager._add_active_alarm(_make_alarm("wp1", 5, "probe"))

        cleared = manager.reconcile_node_alarms_with_firmware("wp1", node_alarms_active=0, node_alarms_rtn=0)

        assert cleared == 0
        assert ("wp1", NODE_SET, 63) in manager.active_alarms
        assert ("wp1", "probe", 5) in manager.active_alarms  # other sets are not node's to judge

    def test_archived_alarm_is_acknowledged(self, manager: AlarmManager) -> None:
        """Auto-archived alarms should be marked as acknowledged by system."""
        alarm = _make_alarm("wp1", 5, "probe")
        manager._add_active_alarm(alarm)

        manager.reconcile_with_firmware("wp1", {"probe": 0, "pump": 0})

        assert len(manager.alarm_history) == 1
        record = manager.alarm_history.get_all()[0]
        assert record["acknowledged"] is True
        assert record["returned_to_normal"] is True


@pytest.mark.unit
class TestPackDerivedAlarmsSurviveReconciliation:
    """An alarm a pack derives has no bit on the node, so the node's masks never clear it."""

    @pytest.fixture(autouse=True)
    def _derived(self):
        from src.core.alarms.catalog import AlarmCatalogEntry, register_alarm_catalogs, reset_alarm_catalogs
        from src.core.alarms.gateway_derived import register_gateway_derived_alarms, reset_gateway_derived_alarms

        # A board whose firmware reports slots 0 to 7, as its alarm catalog says.
        register_alarm_catalogs([AlarmCatalogEntry(feature_set="probe", count=8)])
        register_gateway_derived_alarms([("probe", 40), (NODE_SET, 41)])
        yield
        reset_gateway_derived_alarms()
        reset_alarm_catalogs()

    def test_a_derived_alarm_stays_when_its_board_reports_no_bit(self, manager: AlarmManager) -> None:
        derived = _make_alarm("wp1", 40, "probe")
        firmware = _make_alarm("wp1", 5, "probe")
        manager._add_active_alarm(derived)
        manager._add_active_alarm(firmware)

        cleared = manager.reconcile_with_firmware("wp1", {"probe": 0})

        assert cleared == 1
        assert ("wp1", "probe", 40) in manager.active_alarms
        assert ("wp1", "probe", 5) not in manager.active_alarms

    def test_a_derived_node_alarm_stays_when_the_node_masks_report_no_bit(self, manager: AlarmManager) -> None:
        derived = _make_alarm("wp1", 41, NODE_SET)
        firmware = _make_alarm("wp1", 2, NODE_SET)
        manager._add_active_alarm(derived)
        manager._add_active_alarm(firmware)

        cleared = manager.reconcile_node_alarms_with_firmware("wp1", 0, 0)

        assert cleared == 1
        assert ("wp1", NODE_SET, 41) in manager.active_alarms
        assert ("wp1", NODE_SET, 2) not in manager.active_alarms
