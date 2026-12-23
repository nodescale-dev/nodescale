# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The learned-schema service: what it keeps, and which kept bundle a node runs."""

from __future__ import annotations

import pytest

from src.core.firmware.constants import AppState
from src.core.firmware.learned.service import LearnedSchemaService
from src.core.firmware.rules.bundle_rules import parse_bundle, signed_form_sha256
from src.core.firmware.rules.bundle_schemas import LearnError
from src.mesh import features_desc
from src.testing.bundles import make_bundle
from tests.fixtures.app_schemas import (
    ENVSNS_SPEC,
    build_app_bundle,
    core_registry,
    envsns_blob,
    source_module,
    with_property,
)
from tests.fixtures.learned_schema_repo import InMemoryLearnedSchemaRepo


@pytest.fixture(scope="module")
def v010(tmp_path_factory: pytest.TempPathFactory) -> bytes:
    return build_app_bundle(tmp_path_factory.mktemp("v010"), spec=ENVSNS_SPEC)


def v020(app: str = "envsensor", version: str = "0.2.0", extra: bytes = b"") -> bytes:
    """envsensor with a new property, dew_point (key 11), as source."""
    files = {
        "main.py": b"import nodescale\n" + extra,
        "lib/nodescale_features/envsns.py": source_module(with_property(envsns_blob(), 11, "dew_point")),
    }
    return make_bundle(app=app, version=version, files=files, api=11, header_extra={"pack": "demo"})


def service() -> tuple[LearnedSchemaService, InMemoryLearnedSchemaRepo]:
    repo = InMemoryLearnedSchemaRepo()
    return LearnedSchemaService(repo, core_registry()), repo


def test_todays_gateway_keeps_nothing(v010: bytes) -> None:
    repo = InMemoryLearnedSchemaRepo()
    assert LearnedSchemaService(repo, features_desc.get_registry()).add_bundle(v010, "envsensor-0.1.0.fpk") == 0
    assert repo.bundles == {}
    assert repo.schemas == {}


def test_both_versions_are_kept_and_a_reupload_is_a_no_op(v010: bytes) -> None:
    svc, repo = service()
    assert svc.add_bundle(v010, "envsensor-0.1.0.fpk") == 2  # envsns and blesns
    assert svc.add_bundle(v020(), "envsensor-0.2.0.fpk") == 1
    assert svc.add_bundle(v020(), "envsensor-0.2.0.fpk") == 0
    assert len(repo.bundles) == 4  # each as uploaded and as its signed form
    assert len(repo.schemas) == 3  # two envsns shapes and one blesns


def test_the_signed_form_names_the_same_sets(v010: bytes) -> None:
    """A node that installs the gateway's signed form reports that form's hash, not the upload's."""
    svc, repo = service()
    svc.add_bundle(v010, "envsensor-0.1.0.fpk")
    uploaded, signed = parse_bundle(v010).sha256, signed_form_sha256(v010)
    assert uploaded != signed
    assert set(repo.bundles) == {uploaded, signed}
    for sha in (uploaded, signed):
        assert list(svc.sets_for({"hash": sha[:16], "sta": int(AppState.ACTIVE)})) == [64, 65]


def test_a_bundle_kept_before_gains_its_signed_form(v010: bytes) -> None:
    """A store written before signed forms were learned gains one when the library is read again."""
    svc, repo = service()
    svc.add_bundle(v010, "envsensor-0.1.0.fpk")
    signed = signed_form_sha256(v010)
    del repo.bundles[signed]
    assert svc.add_bundle(v010, "envsensor-0.1.0.fpk") == 2
    assert signed in repo.bundles
    assert svc.add_bundle(v010, "envsensor-0.1.0.fpk") == 0


def test_a_schema_two_bundles_share_is_kept_once() -> None:
    svc, repo = service()
    svc.add_bundle(v020(version="0.2.0"), "a")
    svc.add_bundle(v020(version="0.2.1"), "b")
    assert len(repo.bundles) == 4  # each as uploaded and as its signed form
    assert len(repo.schemas) == 1


def test_a_refused_bundle_keeps_nothing() -> None:
    svc = LearnedSchemaService(InMemoryLearnedSchemaRepo(), features_desc.get_registry())
    # dew_point changes the compiled envsns, so today's gateway refuses to learn it
    assert svc.add_bundle(v020(), "envsensor-0.2.0.fpk") == 0
    assert svc.add_bundle(b"not a bundle", "junk.fpk") == 0


def test_the_kept_sets_carry_their_hints(v010: bytes) -> None:
    svc, repo = service()
    svc.add_bundle(v010, "envsensor-0.1.0.fpk")
    sha = parse_bundle(v010).sha256
    sets = svc.sets_of(sha)
    assert list(sets) == [64, 65]
    assert sets[64].blob == envsns_blob()
    assert sets[64].hints["props"]["1"]["unit"] == "°C"
    svc.sets_of(sha)
    assert repo.reads == 1  # immutable rows: read once


class TestRunningBundle:
    def _two(self, v010: bytes) -> tuple[LearnedSchemaService, str, str]:
        svc, _ = service()
        svc.add_bundle(v010, "envsensor-0.1.0.fpk")
        svc.add_bundle(v020(), "envsensor-0.2.0.fpk")
        return svc, parse_bundle(v010).sha256, parse_bundle(v020()).sha256

    @staticmethod
    def _either_form(sha: str, blob: bytes) -> set[str]:
        """A goal names a version, which is kept as uploaded and signed: either form, same sets."""
        return {sha, signed_form_sha256(blob)}

    def test_an_active_node_by_its_hash(self, v010: bytes) -> None:
        svc, a, _ = self._two(v010)
        app = {"cur": "envsensor@0.1.0", "hash": a[:16], "sta": int(AppState.ACTIVE), "pack": "demo"}
        assert svc.running_bundle(app) == a

    def test_a_node_on_trial_by_its_goal(self, v010: bytes) -> None:
        svc, a, b = self._two(v010)
        app = {"cur": "envsensor@0.1.0", "hash": a[:16], "sta": int(AppState.TRIAL), "set": "envsensor@0.2.0"}
        assert svc.running_bundle(app) in self._either_form(b, v020())

    def test_a_multicast_goal_names_the_same_bundle(self, v010: bytes) -> None:
        svc, _, b = self._two(v010)
        assert svc.running_bundle({"sta": int(AppState.TRIAL), "set": "-envsensor@0.2.0"}) in self._either_form(
            b, v020()
        )

    def test_a_rolled_back_node_runs_the_old_one_again(self, v010: bytes) -> None:
        svc, a, _ = self._two(v010)
        app = {"cur": "envsensor@0.1.0", "hash": a[:16], "sta": int(AppState.FAILED), "set": "envsensor@0.2.0"}
        assert svc.running_bundle(app) == a

    def test_an_overwrite_with_the_same_sets_reads_the_newer(
        self, v010: bytes, monkeypatch: pytest.MonkeyPatch
    ) -> None:
        svc, _, b = self._two(v010)
        rebuilt = v020(extra=b"# rebuilt\n")
        monkeypatch.setattr("src.core.shared.clock.epoch", lambda: 2_000_000_000.0)
        svc.add_bundle(rebuilt, "envsensor-0.2.0.fpk")
        newer = svc.running_bundle({"sta": int(AppState.TRIAL), "set": "envsensor@0.2.0"})
        assert newer in self._either_form(parse_bundle(rebuilt).sha256, rebuilt)
        assert svc.sets_of(newer) == svc.sets_of(b)

    def test_two_kept_versions_with_other_sets_are_ambiguous(self) -> None:
        """Only a store written before uploads were checked can hold them; the set reads unknown."""
        svc, _ = service()
        svc.add_bundle(v020(), "envsensor-0.2.0.fpk")
        changed = make_bundle(
            app="envsensor",
            version="0.2.0",
            files={
                "main.py": b"import nodescale\n",
                "lib/nodescale_features/envsns.py": source_module(with_property(envsns_blob(), 12, "frost")),
            },
            api=11,
            header_extra={"pack": "demo"},
        )
        svc.add_bundle(changed, "envsensor-0.2.0.fpk")
        assert svc.running_bundle({"sta": int(AppState.TRIAL), "set": "envsensor@0.2.0"}) is None

    @pytest.mark.parametrize(
        "app",
        [
            {},
            {"cur": "", "hash": "", "sta": 0},
            {"hash": "0123456789abcdef", "sta": int(AppState.ACTIVE)},
            {"hash": "short", "sta": int(AppState.ACTIVE)},
            {"sta": int(AppState.TRIAL), "set": "not a goal"},
            {"sta": int(AppState.TRIAL), "set": 3},
        ],
        ids=["no app", "idle", "unknown hash", "short hash", "bad goal", "goal not text"],
    )
    def test_no_kept_bundle(self, v010: bytes, app: dict[str, object]) -> None:
        svc, _, _ = self._two(v010)
        assert svc.running_bundle(app) is None


class TestSetsFor:
    def test_a_node_reads_its_bundles_sets(self, v010: bytes) -> None:
        svc, repo = service()
        svc.add_bundle(v010, "envsensor-0.1.0.fpk")
        sha = parse_bundle(v010).sha256
        assert list(svc.sets_for({"hash": sha[:16], "sta": int(AppState.ACTIVE)})) == [64, 65]
        assert svc.sets_for({}) == {}

    def test_a_hash_is_looked_up_once(self, v010: bytes) -> None:
        svc, repo = service()
        svc.add_bundle(v010, "envsensor-0.1.0.fpk")
        calls = 0
        lookup = repo.bundles_with_prefix

        def counted(prefix: str) -> list[str]:
            nonlocal calls
            calls += 1
            return lookup(prefix)

        repo.bundles_with_prefix = counted  # type: ignore[method-assign]
        unknown = {"hash": "0123456789abcdef", "sta": int(AppState.ACTIVE)}
        for _ in range(3):
            assert svc.sets_for(unknown) == {}
        assert calls == 1

    def test_a_new_bundle_is_found_by_a_hash_that_named_nothing(self) -> None:
        svc, _ = service()
        blob = v020()
        from src.core.firmware.rules.bundle_rules import parse_bundle

        app = {"hash": parse_bundle(blob).sha256[:16], "sta": int(AppState.ACTIVE)}
        assert svc.sets_for(app) == {}
        svc.add_bundle(blob, "envsensor-0.2.0.fpk")
        assert list(svc.sets_for(app)) == [64]


class TestCheckBundle:
    def test_a_learnable_bundle_passes(self, v010: bytes) -> None:
        svc, _ = service()
        svc.check_bundle(v010)
        svc.check_bundle(v020())

    def test_a_bundle_that_teaches_nothing_passes(self, v010: bytes) -> None:
        LearnedSchemaService(InMemoryLearnedSchemaRepo(), features_desc.get_registry()).check_bundle(v010)

    @pytest.mark.parametrize(
        ("blob", "error"),
        [(b"not a bundle", "bundle"), (b"", "bundle")],
        ids=["junk", "empty"],
    )
    def test_an_unreadable_bundle_is_refused(self, blob: bytes, error: str) -> None:
        svc, _ = service()
        with pytest.raises(LearnError, match=error):
            svc.check_bundle(blob)

    def test_a_changed_compiled_set_is_refused(self) -> None:
        svc = LearnedSchemaService(InMemoryLearnedSchemaRepo(), features_desc.get_registry())
        with pytest.raises(LearnError, match="differs from the compiled set at key 64"):
            svc.check_bundle(v020())

    def test_a_version_kept_with_other_sets_is_refused(self) -> None:
        svc, _ = service()
        svc.add_bundle(v020(), "envsensor-0.2.0.fpk")
        changed = make_bundle(
            app="envsensor",
            version="0.2.0",
            files={
                "main.py": b"import nodescale\n",
                "lib/nodescale_features/envsns.py": source_module(with_property(envsns_blob(), 12, "frost")),
            },
            api=11,
            header_extra={"pack": "demo"},
        )
        with pytest.raises(LearnError, match="a changed set needs a new version"):
            svc.check_bundle(changed)
        svc.check_bundle(v020(extra=b"# rebuilt\n"))  # same sets, other code
        svc.check_bundle(v020(version="0.2.1"))  # same sets, another version
