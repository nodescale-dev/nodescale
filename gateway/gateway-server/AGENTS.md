<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Gateway server

Guidance for working in the gateway server, for people and coding agents. This file holds only
the rules for who may call each route, how a caller gets a role and how people are added.

## Every route declares its minimum role

The gateway has three roles, in order: **viewer**, **operator**, **owner**. A higher role can do
everything a lower one can.

- **viewer** reads. Every `GET` is a viewer's unless it is a diagnostic, a dev route, or exposes a
  secret.
- **operator** runs the site, the gateway included: property writes, commands and the raw
  firmware command line, identify and reboot, reading a node's log, alarm acknowledgements, names,
  notes, overlays and tags, commissioning, deleting node records, firmware upload, delete,
  settings and rollouts, gateway settings, mesh and radio, the join string, and the requests that
  make a node report now.
- **owner** can do only three things an operator can't: diagnostics, admin, system and dev routes
  (`/api/v1/diag`, every dev and mock-network route); the gateway's local user accounts; and the
  gateway's container management, behind `GET /api/v1/auth/check/owner`.

Rules:

1. **Every `/api` route declares a role with `require_role`.** Use the parameter form when the
   handler needs the user (`user = Depends(require_role(Role.OPERATOR))`), and the decorator form
   when it does not (`@router.post(..., dependencies=[min_role(Role.OPERATOR)])`). A router whose
   routes all share a role may declare it once on the `APIRouter`. Both come from `src.api.authz`.
2. **A route that declares no role is refused** with 403, for every user, by the app-wide default
   deny. Two different roles on one route stop the server at startup.
3. **A public route goes in `PUBLIC_PATHS` or `PUBLIC_PATH_PREFIXES`**
   (`src/core/auth/constants/auth_constants.py`), with a comment saying why it needs no session,
   and in `PUBLIC_REASONS` in `tests/snapshots/_route_roles.py`.
4. **A viewer writes nothing but their own account.** A non-`GET` route declared viewer must be
   listed in `NON_GET_VIEWER` (same file) with its reason. It holds changing your own password
   and making, rotating and turning off your own agent key.
5. **Refresh the record in the same commit.** `tests/snapshots/<product>.route-roles.json` lists
   every route and its role, hidden diagnostic routes included; the OpenAPI snapshots carry each
   operation's role as `x-min-role`. Refresh both with `UPDATE_SNAPSHOTS=1` and review the diff.

The coverage test fails on a route with no role, the refusal tests send every role below each
route's minimum and expect 403, and the staleness test fails on an out-of-date record.

## Every way in produces a role, and none grants owner by default

A request is signed in one of four ways, and each gives the user a role through `role_of`
(`src/core/auth/roles.py`):

- **A password session.** The users file (`AUTH_USERS_FILE`) holds each user's `role`; a record
  with only `is_admin` reads as owner (true) or operator (false). The auth middleware
  reads the user's record again on every request, through one `stat` of the file, so
  `gw-usermgr set-role` counts from the next request and `gw-usermgr del` ends the user's sessions.
- **A cloud-signed assertion** (`POST /api/v1/auth/assert`). Its optional `role` claim names the
  role; without one, its `is_admin` claim reads as owner or operator. A `role` claim that names no
  role is refused, never coerced.
- **The trusted cloud header** (`X-Cloud-User`). Honoured only from an address in
  `API_CLOUD_TRUSTED_ORIGINS` (empty by default: no cloud is trusted). The user holds the role
  the cloud sends in `X-Cloud-Role` (an unknown value is viewer); without it, viewer once
  `API_CLOUD_ROLE_REQUIRED` is set, otherwise `API_CLOUD_USER_ROLE` (viewer by default).
- **`DEV_DISABLE_AUTH`**, for development only: every request is the owner `dev`.

An agent signs in with a token of purpose `mcp`, exchanged at `POST /api/v1/auth/agent-session`
for a session. A person's **agent key** is such a token with no role: the exchange reads its
account, and the middleware reads it again on every request on that session (auth source
`agent-key`), through the same `stat`; it acts at the lowest of the person's role now, the key's
cap and operator, never higher. Keep both reads when changing either: a key whose role is read
once, at the exchange, keeps a demoted person's old role for the session's day. A removed person, a rotated or
turned-off key, an expired key or one unused for 90 days is refused at the next request, its
session ended, with words that name the gateway and an owner. The rules are in
`src/core/auth/agent_keys.py`; the writes in `use_cases/agent_key_service.py`.

A new way in must give a role through `role_of` and must not make anyone an owner unless an
operator of the gateway configured it.

The users file is written by the server, by the setup-code claim and by `gw-usermgr`, all
through `update_users_file` (`src/infrastructure/auth/auth_rules.py`). It takes an exclusive
`flock` on the file's folder, reads the file, applies the change to what it read, and saves
through `save_users_to_file`, which writes a temporary file and renames it over the old one,
keeping its mode and owner. So two writers at once never lose a change, and every rule is checked
against the users as they are, never against a copy read earlier. The saved file holds `role`
and `is_admin` (true only for an owner) for images that read only `is_admin`.

- **Change the users only through `update_users_file`** (or `UserRepositoryPort.update`), never by
  loading, editing and calling `save_users_to_file` yourself: that write loses a concurrent one.
  `tests/integration/auth/test_users_file_race.py` holds two writers between their read and
  their write and checks both changes land, and that without the lock one is lost.
- **The last owner stays.** A change that takes a gateway from having an owner to having none
  (removing, demoting or re-adding the last owner) raises `LastOwnerError`, in the server and in
  `gw-usermgr` alike. A locked-out gateway is recovered with `gw-setup-code`.
- **A damaged users file is never read as "no users".** One that exists but does not parse raises
  `UsersUnreadableError`: writers refuse and leave it as it is, the server will not start on it,
  `gw-setup-code` issues no code, and a running server keeps its last good copy or, holding none,
  answers 503. Read as empty, it would show the gateway as unclaimed and hand it to whoever
  holds the next setup code.

`tests/integration/auth/test_users_file_race.py` races two writers held between their read and
their write, and checks with a lock that does nothing that the race really loses a change.

## The core never creates a user; the first owner comes from the setup code

A gateway ships with no user, because a login every unit shares is public once the code is.
A one-time setup code (`src/core/auth/first_owner.py`) exists only once someone with the box runs
`gw-setup-code new` (`nodescale-gateway setup-code` on the host), which prints it; while no user is
an owner, each start logs only how to get one. No code is ever logged, at any level: logs are kept
and shared, and a logged code claims the gateway for whoever reads it. Only its Argon2 hash is
kept, beside the users file. The console's sign-in page claims the gateway with it through
`POST /api/v1/setup/claim`, one of the two setup routes in `PUBLIC_PATHS`, which allows five wrong
codes a minute from one address, so a peer that guesses never locks another out (429 with
`Retry-After`). A new code replaces the last; once an owner exists it is a recovery code, which
makes the named user an owner, keeps the other users and ends every session. `claim` checks the
code, hashes the password and writes the users file in worker threads, and counts wrong codes on
the event loop, as sign-in does.

- Never add a default user, password or account, in code, an image or a script.
  `tests/unit/architecture/test_no_default_credentials.py` checks that a start creates no user
  and that only a setup code makes the first owner.
- A test that needs users writes its own users file with its own passwords (the e2e harness's
  `{"auth": True}`); one about a new gateway boots `{"auth": "unclaimed"}` and claims it with
  `harness.new_setup_code()`.

## Sign-in is limited per address, and its hash check runs off the event loop

`POST /api/v1/auth/login` goes through `AuthManager.sign_in` (`src/core/auth/use_cases/auth_service.py`).

- **Five wrong passwords a minute from one address**, and even the right password is refused (429,
  `Retry-After: 60`) before any hash is checked. The address is `peer_host`'s
  (`src/api/peer.py`); the limit is sign-in's own, apart from the setup claim's and the welcome
  route's.
- **Argon2 runs in a worker thread** (`asyncio.to_thread`); the count is read and written on the
  event loop. A route that checks a password calls `sign_in`, or puts `verify_credentials` in a
  thread as the setup claim does; never call it on the event loop.
- **A name with no password costs one hash check**, as a wrong password does, so the answer's
  time does not say which names exist.

## An owner adds people; each sets their own password with a one-time code

The Users page's routes (`/api/v1/users`, owner only) list, add, change, remove and reset the
people who sign in. Their rules live in `src/core/auth/people.py`, `one_time_codes.py` and
`use_cases/people_service.py`.

- **No one types another person's password.** Adding a person or resetting one gives a one-time
  code (the setup code's form, `XXXX-XXXX-XXXX`), shown once in that response. The person uses it
  at `POST /api/v1/auth/welcome` (in `PUBLIC_PATHS`) to choose a password, and is signed in. A
  record with no `hash` is a person who cannot sign in until they use their code.
- **A code names one person, works once and stops after 7 days.** Only its Argon2 hash is kept,
  in `<users file stem>.codes.json` beside the users file. A new code for a person replaces
  their old one; removing them deletes it. A wrong, used, replaced or expired code all get the
  same 401.
- **The codes file is written inside the users change**, while its lock is held, so a code and
  the record it belongs to never disagree. Write it nowhere else. A codes file that cannot be
  read holds no working code; it never stops the users from loading.
- **Each change runs in a worker thread.** It waits for the users file's lock and saves with an
  fsync, and a code or a password also costs Argon2 work; `PeopleService` and `AgentKeyService`
  run the whole locked change with `asyncio.to_thread`, so the event loop serves every other
  request meanwhile. The wrong-code count and the session store are read and written on the event
  loop, never in the thread. `tests/unit/api/routers/test_users_file_off_the_loop.py` has another
  writer hold the real lock until the loop lets it go, once the request waits for it, and holds
  each Argon2 call in its thread until the loop has run; neither finishes unless the loop kept
  running.
- **Five wrong codes a minute from one address**, and even the right code is refused (429,
  `Retry-After: 60`). The limit is the welcome route's own; it never touches the setup claim's.
- **Every owner write names the `version` it saw** (a query parameter). A record changed since
  answers 409, so two owners never overwrite each other blind. The version leaves out the
  password hash and the agent key's last use.
- **Agent keys.** Each person holds at most one, in `agent_keys` on their record: its id, the
  gateway key that signed it, when it was made and expires (a year on), its cap and its last
  use, kept to the hour and written at most once an hour. The key itself is in the response that
  makes it, once. Making one while a working one exists answers 409; rotating or turning off a
  key that is no longer the person's current one (a stale page), or when they hold none, answers 409 too. A rotate is one locked write: there is never a
  moment with two working keys. A stopped or expired record stays, so the page can say why,
  until a new key replaces it. An owner turns off anyone's key; a recovery claim turns off all.
- **What ends which sessions.** Removing a person ends every session they hold. A reset clears
  their password and ends their password sessions; their agent key keeps working. Using a code
  ends their older password sessions. Changing your own password (`POST /api/v1/me/password`,
  any role, password sessions only) asks for the current one and ends your other password
  sessions, keeping this one.
- An owner resets someone else, never themselves (409). The last-owner rule holds here as in
  `gw-usermgr`: the only owner cannot be demoted or removed, and the answer names them.
- Every refusal has a test that tries to get past it: `tests/unit/api/routers/test_users_routes.py`,
  `test_welcome_routes.py` and `test_me_routes.py`; the race test covers two owners at once.

## No response carries a secret

Every role a route allows can read its response, viewers included, so no response returns a
password, a token or a key, even to an owner.

- Say whether a secret is stored with a boolean named `*_set` (`password_set`), never the secret.
- A save that takes a secret keeps the stored one when the field is absent or empty, replaces it
  when a value is sent, and removes it only on an explicit flag (`clear_password`): a form that
  re-sends what it read has no secret to send.
- `tests/snapshots/test_secret_fields.py` fails on any response property named like a secret
  (password, secret, token, private key, API key) that is not a boolean `*_set`. A property that
  only looks like one goes in `ALLOWED` in `tests/snapshots/_secret_fields.py`, with the reason.
