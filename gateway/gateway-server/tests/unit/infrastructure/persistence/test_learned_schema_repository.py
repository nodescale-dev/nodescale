# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The learned-schema store, against a really-migrated database.

Production runs ``alembic upgrade head``, never ``create_all``, so the tables
the store writes are the ones the core's migrations build.
"""

from __future__ import annotations

from pathlib import Path
from typing import TYPE_CHECKING, Any

import pytest
from sqlalchemy import create_engine
from sqlalchemy.orm import sessionmaker

from src.core.firmware.learned.service import LearnedSchemaService
from src.core.firmware.rules.bundle_rules import parse_bundle, signed_form_sha256
from src.infrastructure.persistence.repositories.learned_schemas import LearnedSchemaRepository
from tests.fixtures.app_schemas import ENVSNS_SPEC, build_app_bundle, core_registry, envsns_blob

if TYPE_CHECKING:
    from collections.abc import Iterator

pytestmark = pytest.mark.unit

ALEMBIC_INI = Path(__file__).resolve().parents[4] / "alembic.ini"


def _upgrade(engine: Any, url: str, revision: str) -> None:
    from alembic import command
    from alembic.config import Config

    cfg = Config(str(ALEMBIC_INI))
    cfg.set_main_option("sqlalchemy.url", url)
    with engine.connect() as conn:
        cfg.attributes["connection"] = conn
        command.upgrade(cfg, revision)
        conn.commit()


@pytest.fixture
def engine(tmp_path: Path) -> Iterator[Any]:
    url = f"sqlite:///{tmp_path / 'gateway.db'}"
    eng = create_engine(url)
    _upgrade(eng, url, "head")
    yield eng
    eng.dispose()


def test_a_learned_bundle_reads_back_after_a_restart(engine: Any, tmp_path: Path) -> None:
    blob = build_app_bundle(tmp_path / "b", spec=ENVSNS_SPEC)
    svc = LearnedSchemaService(LearnedSchemaRepository(session_factory=sessionmaker(bind=engine)), core_registry())
    assert svc.add_bundle(blob, "envsensor-0.1.0.fpk") == 2  # envsns and blesns
    assert svc.add_bundle(blob, "envsensor-0.1.0.fpk") == 0

    restarted = LearnedSchemaRepository(session_factory=sessionmaker(bind=engine))
    sha = parse_bundle(blob).sha256
    # Kept as uploaded and as the gateway's signed form, which a node that reads signatures runs.
    assert sorted(restarted.bundles_for("envsensor", "0.1.0")) == sorted([sha, signed_form_sha256(blob)])
    assert restarted.bundles_with_prefix(sha[:16]) == [sha]
    assert restarted.bundles_with_prefix("%") == []
    stored = restarted.bundle(sha)
    assert stored is not None
    assert (stored.app, stored.version, stored.pack) == ("envsensor", "0.1.0", "demo")
    assert stored.spec is not None
    schemas = {s.set_key: s for s in restarted.schemas_of(sha)}
    assert sorted(schemas) == [64, 65]
    assert (schemas[64].set_name, schemas[64].blob) == ("envsns", envsns_blob())
    assert schemas[65].set_name == "blesns"
    sets = LearnedSchemaService(restarted, core_registry()).sets_of(sha)
    assert sets[64].hints["label"] == "Environment"


def test_an_unknown_bundle_reads_as_absent(engine: Any) -> None:
    repo = LearnedSchemaRepository(session_factory=sessionmaker(bind=engine))
    assert repo.bundle("0" * 64) is None
    assert repo.schemas_of("0" * 64) == []
    assert not repo.has_bundle("0" * 64)
