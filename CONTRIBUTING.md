<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Contributing

Anyone may open a pull request. `GOVERNANCE.md` says who approves merges, and
`CODE_OF_CONDUCT.md` how we expect people to treat each other.

A pull request is made under the Apache License 2.0, like the rest of the code (its section 5).
There is no contributor licence agreement and no Developer Certificate of Origin, and no commit
trailer is required. The person who opens a change answers for all of it, whatever an AI coding
assistant or anyone else wrote of it.

## Run the tests

From this repository's root, `make test` runs the first four (after `make setup`); each part
alone:

| Part | Command |
|---|---|
| Gateway server | `cd gateway/gateway-server && uv run pytest` |
| Web packages | `cd gateway && pnpm install && pnpm test` |
| Firmware host tests | `make -C firmware/core/tests` |
| Node Python, bundle tool and SDK | `uv run --no-project --with pytest --with-requirements firmware/python/tools/requirements.txt python -m pytest firmware/python/tests firmware/python/sdk/tests` |
| Licences | `uv tool run --from 'reuse[charset-normalizer]==6.2.0' reuse lint` |
| Release checks (licences, versions, the SDK's packages, secrets) | `scripts/check-release` |
| The console fetches nothing off the host (fonts, map tiles) | `node gateway/scripts/check-external-assets.mjs` |
| A firmware image (fetches the port's toolchain the first time, about 9 GB) | `firmware/build.sh wp2_mg24_app` |

`pnpm test` runs the web packages one after another (turbo's `--concurrency=1`). Each package's
vitest sizes its pool of workers to the whole machine, so several packages at once run several
workers per core, every test runs a few times slower, and the slowest can pass vitest's 5-second
limit. One at a time, the run takes longer but each test takes the time it does alone.

A change keeps every one of them passing, and adds tests for what it changes.

## Changelog

A change a user would notice adds a short fragment file under `changelog.d/`, which the release
assembles into `CHANGELOG.md`. `changelog.d/README.md` lists the types and the file naming.

## Licences of new files

New files are under the Apache License 2.0. Third-party code keeps its own licence: add a stanza
for it to `REUSE.toml` and its licence text under `LICENSES/` in the same change, and add it to
`THIRD-PARTY.md`.

## Secrets

Never commit a password, key or token. `scripts/check-release` scans for them with gitleaks. The
only secrets this repository carries on purpose are published defaults and test fixtures, each
listed with its reason in `scripts/release/dev-default-secrets.toml` and allowlisted by path in
`.gitleaks.toml`; the two lists must match.

## Write for strangers

Commit messages, comments and docs are read by people who have only this repository. Write the
reason inline, so a comment stands alone; do not cite private tickets, plans, people or other
repositories. `python3 -I scripts/release/check_doc_refs.py` fails on a path that names no file
in the tree.
