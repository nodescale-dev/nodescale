<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Tests Directory

Every test of the framework's gateway server lives here. A pack's own tests
live with the pack.

## Structure

```
tests/
├── unit/           # One module at a time; mirrors src/ (core/, mesh/, api/, …)
│   └── architecture/  # Invariants that enforce the layer rules
├── integration/    # Several modules together: DB, real sockets, mock mesh
│   └── features/   # Mirror of the feature slices
├── e2e/            # Full app boot with mock nodes (see e2e/README.md)
├── fixtures/       # Shared harnesses (mock mesh bus, CoAP test harness)
├── snapshots/      # Golden files (OpenAPI, route roles)
├── load/           # Standalone load scripts, not collected by pytest
└── conftest.py     # Fixtures every suite gets (process globals, DB cleanup)
```

> `tests/load/polling_soak.py` is a **standalone script, not a pytest module** — it is run
> directly against a gateway (`uv run python tests/load/polling_soak.py --help` for its options) and is
> deliberately outside the `python_files` patterns, so no pytest selection collects it. An empty
> result for `tests/load/` is expected, not a gap.

## Tests are hermetic

Every test must pass the same way on any machine: a laptop, a container, or
a hosted CI runner. Never depend on the checkout's folder name, the host's
identity, an IPv6 network, or a developer's `.env`. The root `conftest.py`
enforces what it can for every test: each pytest process gets a database file
of its own (`DB_URL`), the machine id is fixed, and an IPv6 literal such as
`::1` resolves on a host with no IPv6 network. A test that needs a file or a
port takes a fresh one (`tmp_path`, port 0), never a fixed one, since the suite
runs on every core at once.

## Running Tests

```bash
uv run pytest -m unit          # Unit tests (fast)
uv run pytest -m integration   # Integration tests
uv run pytest -m e2e           # End-to-end tests
uv run pytest -m golden        # The reference application's golden master
uv run pytest -m perf -n0      # Performance budgets (excluded by default)
```

## Test Placement Rules

- **One module under test** → `tests/unit/`, at the path that mirrors `src/`
- **Several modules or layers together** → `tests/integration/`
  (feature slices under `tests/integration/features/{feature}/`)
- **Full HTTP cycle through the booted app** → `tests/e2e/`
- **Performance budgets** are marked `perf`, which the default run excludes

The default `uv run pytest` runs every tier but `perf`, on every core; `-m`
selects one tier, and `-n0` runs in one process.

## Running these tests against a product's packs

Every fixture here builds for the reference application: the root
`conftest.py` composes `default_test_packs()` (`tests/_products.py`) before
each test, and tests that need models or mock-node templates without an app
take their packs from it. A product built on NodeScale that runs these
fixtures against its own packs does so from a conftest of its own, kept in its
own tree:

1. **Import its packs' packages first**, before anything from `tests` or
   `src`. Importing a pack registers its data-model fragment, and the data
   model refuses a fragment once it has been read; the framework's conftest
   imports modules that read it.
2. **Take the framework's fixtures and hooks** from `tests.conftest`, for
   example by copying its public names into the product's conftest.
3. **Name its packs** with `set_default_test_packs`, once, at import:

   ```python
   from tests._products import set_default_test_packs

   set_default_test_packs(my_product_packs)  # a function returning the packs
   ```

   From then on every caller of `default_test_packs()` gets the product's
   packs, the per-test reset included. Assigning over
   `tests._products.default_test_packs` instead misses every module that
   imported the function by name.
4. **Load each pack's test plugin** (its per-test resets and fixtures) the
   usual pytest way: `pytest_plugins = [...]` in the product's root conftest,
   or `config.pluginmanager.import_plugin(...)` in its `pytest_configure`.

For booted-app tests, `E2EHarness` (`e2e/_harness.py`) takes the product's
`app_factory` and `scenario`, and its `node_handle_class` carries the verbs of
the product's node kinds (`e2e/README.md`). A product whose packs need more
from the harness (a simulated service started before the app, start-up
patches) subclasses it.

With no call to `set_default_test_packs`, the packs are the reference
application's, and `unit/test_default_test_packs.py` holds both
behaviours.
