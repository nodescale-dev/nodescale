<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# NodeScale

Guidance for working in this repository, for people and coding agents. A folder with its own
rules has its own `AGENTS.md`; read it before changing that folder. Each `AGENTS.md` has a
`CLAUDE.md` symlink beside it, so tools that read either name see the same text.

## What this repository is

NodeScale is a framework for mesh-connected field units: the node firmware, the gateway server
and its on-site console, the data model, the mock mesh, and a reference application (a
temperature and humidity sensor, product id `demo`) that runs on all of it. A product built on
the framework adds its packs and choices on top of this tree, which it uses unchanged.

Four words name what is built on it, each with one meaning:

- **platform**: this repository, everything every product shares. It is not a pack, it never
  names a pack, and it assumes no hosted service.
- **app**: a program that runs on a node. Nothing else is called an app.
- **pack**: what a product adds off the node: gateway code, console pages and cards, data
  types, tables, services. A gateway add-on and a radio module are packs too. A pack plugs in
  through the pack contract's fields; adding one never means editing the platform.
- **product**: what ships: the platform, a list of packs, and the choices there is one of per
  box (brand, console shell, image, boards).

## What belongs here

A change belongs here when someone running this with none of a product's hardware, services or
packs would want it, could run it, and could test it with the reference application or the
mock mesh.

A change does not belong here when it names a customer, a site, a hosted service, or a product
other than the reference application, or when it only works with code that is not in this
repository. When a pack needs something from the platform, add a contract field and the code that
reads it here, and let the pack fill it in. If you cannot tell, make the change in the pack:
moving code into the platform later is cheap, and taking it back out is not.

A feature set the gateway learns from an app's bundle gets its alarms only from the alarm block of
that app's `spec.json`, never from an entry written by hand in the gateway's alarm catalog. The
catalog is for compiled sets; an app that needs a new alarm changes its own spec.

A stable field of the pack contract (`PackRegistration`, `PackServices`, a `pack.yaml` key) is
never removed or retyped without the maintainers' approval on the pull request, a changelog entry
and an update to `gateway/gateway-server/src/composition/contract_snapshot.json`. A new field is optional and starts experimental. The
labels are in the SDK's `pack-contract.md`.

## Write for strangers

Readers of this repository have only this repository. Do not cite tickets, plans, decision
records, people, sites or other repositories in code, comments, docs or commit messages. Write
the reason inline, so a comment or a doc stands alone. `python3 -I scripts/release/check_doc_refs.py`
fails on a path in the docs or the comments that names no file in the tree.

Comments and docs say what the code does, in the present tense: not what it did before, not
the plan step a change belonged to, and not the date it was written. The history is in git log
and the changelog.

## Writing about hardware

Write for a reader with another vendor's kit: say what the node needs, not what one chip has.
Name a vendor, part or board only where the passage is about the reference implementation (a
board's own page under `ports/`, a code path that builds only for that port, or one section of a
doc headed `### On the reference implementation`); identifiers, file names, wire values and
upstream project names keep their names.

## The data model

A compiled feature set's display facts (label, unit, range, enum labels, kind, the alarm block)
live in its fragment's spec file (`Fragment.spec`, a spec v1 document under `shared/spec/sets/`),
never in a property's description text. The gateway serves them on the schema route the same way
it serves an application's `spec.cbor`, and refuses to start when a spec names a set or property
key its fragment does not have; `nodescale pack check` runs the same check on a pack.

A setting marked `commission: true` in a spec must be written to a node, and synced, before
the node is in service. The gateway lists each such setting a node still lacks on its
commissioning checklist, and every client (the console, a dashboard, an agent) reads that list
rather than deciding for itself.

The facts API (`/api/v1/facts/`, with `/api/v1/system/version`) is the one read surface for the
console, a dashboard and an agent: the site snapshot, the version probe and each pack's agent
topics. Its routes are built from the queries that serve each part, never a second computation,
and integration tests hold the snapshot equal to the per-node routes.

## Agent content

What an agent reads about a site lives in two places only. The framework's guide (how to read a
site, write safely, read alarms and updates, judge the mesh) is Markdown topics in
`gateway/packages/core/agent/guide/`. A pack's own topics (its feature sets in words, its
alarms, its operations) live in `packs/<id>/agent/`, named by the manifest's `spec.agent`
(experimental), and `nodescale pack check` checks them: front matter with name and summary, a
size cap, no link out of the folder. Operating guidance that is specific to one product stays
in that product's own pack. No topic here uses a word a pack lists in its `domain-words.txt`; the
SDK's tests read every `packs/*/domain-words.txt` here, and in this tree's parent folder when
it has a `packs/` folder (where a project that includes this tree keeps its packs), and fail on
one.

What a person reads about agents is in `docs/agents/`: connecting an assistant, the tools and
operations (`tools.md`), and what a node tells an agent (`hooks.md`). The Claude Code plugin is
`agent-plugin/`; its skill points at the tools and topics rather than restating them. A new verb
or operation in the agent core gets its row in `docs/agents/tools.md` in the same commit; the
core's `src/docs.test.ts` fails without one. The same test holds these docs, the guide and the
plugin's skill to the domain-word rule.

## Signing in

An agent signs in to a gateway with a token of purpose `mcp`, which the agent's host exchanges at
`POST /api/v1/auth/agent-session` for one session that ends when the token does. The token is a
person's **agent key**, or an agent token a cloud the gateway trusts signed (viewer or operator,
never owner). The gateway mints no other agent tokens: an agent token of kind `agent` that the gateway itself
signed is refused, expired or not, once its signature checks, with words that send its holder to make a key.
Keep these rules when changing sign-in:

- Whoever issues a token sets its lifetime (a person's key lasts a year, a cloud's token is set
  by its own table); the verifier caps every other token at a day.
- The web login refuses every token that carries a purpose. A new purpose gets a test that the
  web login refuses it.
- The open default trusts no outside issuer. A product that trusts a cloud names its keyset and
  issuer in its own image.
- Revoking a signing key (`POST /api/v1/agent-tokens/revoke-key`, owner) ends its sessions at
  once; a person's key is shown once, in the response that makes it, and never stored.
- A person holds at most one **agent key** of their own (`/api/v1/me/agent-key`), signed by the
  gateway's own agent key. It carries no role: every exchange, and every request on the session
  it opens, reads the account again and acts at the lowest of the person's role now, the key's
  cap and operator. Only a password session makes, rotates or
  turns off a key; an agent never manages keys. A key signed by any other key, a trusted cloud's
  included, is refused, so rotating the gateway's own agent key stops every person's key.
- A cloud that reaches a gateway for a person names itself in the token's `act` claim
  (`{"sub": <the cloud>}`, as RFC 8693 has it), and every audit line then names
  `<person> via <cloud>`. A malformed `act` refuses the token; it is never dropped.

## Contributing and licences

No commit trailer is required: no sign-off and no AI-assistance trailer. The person who opens a
change answers for all of it, whoever or whatever wrote it. `CONTRIBUTING.md` says how to run the
tests, `GOVERNANCE.md` how a change merges, and `SECURITY.md` how vulnerabilities are reported.

Every file has a known licence: `REUSE.toml` maps each one, and
`uv tool run --from 'reuse[charset-normalizer]==6.2.0' reuse lint` must pass. New code is Apache
2.0. New third-party code adds its stanza to `REUSE.toml`, its licence text under `LICENSES/`
and a row in `THIRD-PARTY.md`, in the same commit.

## Versions and changelog

NodeScale has one version, in `VERSION`. Every package it publishes carries it: the projects
`release.toml` lists under `publish`, and the files under `version_files`. Every `pyproject.toml`
is listed there once, as published, never published, or vendored, and every `package.json` is
private. `python3 -I scripts/release/check_versions.py` fails on any mismatch and names the file
and both versions; a release changes `VERSION` and the files it names, nothing else.

A change a user would notice adds a fragment in `changelog.d/` in the same commit, named
`+<slug>.<type>.md` (`changelog.d/README.md` lists the types). Never edit `CHANGELOG.md` by
hand: the release assembles it from the fragments with towncrier.

## Release checks

`scripts/check-release` runs the checks a release depends on; run it before a pull request.
What each refuses, and the fix:

- **Licences** (`reuse lint`): a file whose licence and copyright neither its header nor
  `REUSE.toml` states. Add an SPDX header, or a `REUSE.toml` stanza for third-party code.
- **Vendor SDK files** (`scripts/release/check_silabs_files.py`): a file whose header puts it
  under the Silicon Labs Master Software License Agreement, anything in a `simplicity_sdk_*`
  folder or link, a firmware project's generated output (`autogen/`, `linker_options/`, `config/`
  but its `.btconf` files, a bootloader's `.slpb`, `<project>_cmake/` but its `CMakeLists.txt`
  and `CMakePresets.json`), and a file marked with such a licence (a
  `LicenseRef-SiliconLabs-*` identifier in its header or a `REUSE.toml` annotation, or such a
  licence text in `LICENSES/`). The build fetches the SDK and generates the rest: remove the file
  from git, move a setting into the project's `.slcp` or `slc_inputs.toml`, or replace the file
  with code under this repository's licence.
- **Paths the docs name** (`scripts/release/check_doc_refs.py`): a Markdown link, or a path in
  prose, a comment or a docstring, that names no file in the tree (see "Write for strangers").
  Point at the file that is here, or rewrite the sentence so it stands without the reference.
  `scripts/release/doc-refs-baseline.txt` lists the failures still to fix; `--update` rewrites
  it, and it only shrinks.
- **One version, changelog fragments** (`scripts/release/check_versions.py`): see "Versions and
  changelog" above.
- **Secrets** (`scripts/release/check_secrets.py`, gitleaks 8.19 or later): a password, key or
  token gitleaks finds. Remove it. Only a documented dev default (a published demo
  credential or a test fixture) gets an allowlist entry: its path and reason in
  `scripts/release/dev-default-secrets.toml` and the same path in `.gitleaks.toml`, in the same
  commit. Anything else is a leak, never an allowlist entry. `--commits REVS` scans only those
  commits' changes; `scripts/hooks/pre-push` uses it.
