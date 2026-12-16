<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Release signing

**Status: built, and every key is made.** The code on this page is in the tree: the trust set,
key statements, the installer's checks, the KMS signer and the release workflow. The project
release key is in Google Cloud KMS, and its public half is in `deploy/keys/release/`. The spare release key and the three root keys were made offline, and
their public halves are in `deploy/keys/release/` and `deploy/keys/root/`; `SECURITY.md` lists
every fingerprint. The root keys are held offline, all three by one maintainer for now
(`SECURITY.md`, "Known limits"); a key statement moves a root key to a new holder. A production
firmware signing key joins these only when the project publishes prebuilt firmware images; the
test signer, in Cloud KMS, signs test-key node images only ("The test signer", below).

## What is signed, and by which key

| What | Signed by | Checked by | Where the signature ships |
|---|---|---|---|
| A gateway release manifest (`gateway-release/1`, pulled from a registry, or `gateway-release-bundle/1`, a bundle folder) | A release key, through `deploy/sign-release` | `install.sh --bundle`, `install.sh --registry` and `nodescale-gateway update`, with `openssl dgst -sha256 -verify` against each trusted release key | `manifest.json.sig` beside a bundle's manifest; `<URL>.sig` beside a manifest at a URL |
| The images a manifest names | Covered by the manifest's signature: registry digests, or `images_sha256` over a bundle's `images.tar` | The same, before anything is pulled or loaded | In the manifest |
| A key statement (which release and root keys a gateway trusts next) | Root keys, through `deploy/sign-keys` | `nodescale-gateway update`, and `install.sh` for the statements in its own tree and beside the release | `<N>.json.sigs` beside `<N>.json` |
| A node's main and coprocessor images (the image file, `.gbl` on the reference port, and secure boot) | The firmware key (the test signer, for test-key images), through `firmware/python/tools/sign.py` | The node's bootloaders, and a secure main SoC before it sends an image to its coprocessor | Inside the image file and the signed image |
| An application bundle | The gateway's own site key, at upload (`docs/site-key.md`) | A secure node | Inside the `.sfpk` |

Every signature is ECDSA P-256 over SHA-256, DER-encoded. A key's fingerprint is the SHA-256 of
its public key's DER form (SubjectPublicKeyInfo), in lowercase hex: what `sign.py fingerprint`,
`sign-keys fingerprint`, `sign-release` and `nodescale-gateway update keys` print. A trusted key
is always written with its point uncompressed, so its DER form is exactly 91 bytes. OpenSSL keeps
a compressed point compressed, which would give the same key a second fingerprint, so every
place that reads a key to trust it (`install.sh --release-key`, `update trust`, the trust set, a
key statement, `sign-keys`) refuses any other form.

The project signs gateway releases, and test-key node images with its test signer ("The test
signer", below). A secure node in service trusts the key its maker provisioned, which
cannot be rotated in the field and is never a key the project rotates. Each site signs its own
application bundles with its site key.

## The keys

- **Release keys** sign release manifests and nothing else. The project has two. The project
  key lives in Google Cloud KMS, never leaves it, and only the release workflow signs with it.
  The spare release key is offline. A manifest verifies when any trusted release key verifies it,
  so if the project key is lost, the spare signs the next release and every gateway already
  trusts it.
- **Root keys** sign key statements and nothing else. There are three, offline. A statement
  needs valid signatures from two distinct root keys the gateway trusts (the threshold, 2). With
  each root key held by a different person, one lost or leaked root key can neither block a
  change nor make one. While one person holds all three, as now, that person can sign a
  statement alone (`SECURITY.md`, "Known limits").
- **An owner key** is a gateway owner's own release key, for an owner who builds and signs their
  own releases. `install.sh --release-key PEM` or `nodescale-gateway update trust PEM` writes it
  to `/opt/nodescale/release-key.pub.pem`. When it is there it is the only key the gateway
  trusts, and the gateway ignores key statements (it says so once in its log).

## The trust set

The project's keys are in the tree, in `deploy/keys/` (its `README.md` lists every key and its
fingerprint):

```
deploy/keys/release/<name>.pub.pem       the project release keys
deploy/keys/root/<name>.pub.pem          the root keys
deploy/keys/threshold                    the number of root signatures a statement needs: 2
deploy/keys/refused.txt                  fingerprints never trusted, one per line
deploy/keys/statements/<N>.json          key statements, N = 1, 2, 3, ...
deploy/keys/statements/<N>.json.sigs     their signatures
```

The files in `release/`, `root/`, `threshold` and `refused.txt` are trust-set version 0. A key
file in the tree is reviewed like code, and the installer copies it from its own tree, so no
network fetch decides what a new gateway trusts. A key inside the bundle it signs would prove
nothing, so a bundle carries no key, only statements a gateway checks against keys it holds.

On a gateway the trust set is `/opt/nodescale/trust/`: the same `release/`, `root/`,
`threshold` and `refused.txt`, and `version`, the number of the last statement applied. A key a
statement adds is written as `<fingerprint>.pub.pem`, its whole 64-digit fingerprint. The set is
replaced whole, by building a new folder and renaming it into place, so a failed update leaves
the old set, and only under the updater's lock, so two runs never write it at once.

## Key statements

A key statement is the trust set a gateway moves to next, as `<N>.json`:

```json
{
  "format": "nodescale-release-keys/1",
  "version": 3,
  "release_keys": ["<PEM>", "<PEM>"],
  "root_keys": ["<PEM>", "<PEM>", "<PEM>"],
  "threshold": 2,
  "refused": ["<fingerprint>"],
  "note": "shown to the operator"
}
```

Its signatures are in `<N>.json.sigs`, one line per root key: the key's fingerprint and the
base64 DER signature over the exact bytes of `<N>.json`. A gateway holding version H applies
statement H+1 when:

- it has 1 to 4 release keys and 1 to 5 root keys, all P-256 public keys written uncompressed,
  and a threshold between 1 and the number of root keys, its version and threshold written as
  digits alone (not `2.0` or `2e0`);
- no key in it is on the refused list, the gateway's or its own;
- at least as many distinct root keys the gateway holds as its threshold signed it;
- if it changes the root keys or the threshold, enough of its own new root keys to meet its own
  new threshold signed it too, so a root change is signed by the old roots and the new.

A signature from a key the gateway does not hold is ignored, and one that does not verify counts
as not signed. Applying a statement replaces the release keys, root keys, threshold and version,
and adds its refused fingerprints to the gateway's.

Statements are applied in order, as a chain: H+1, H+2, and so on, up to the first number that is
missing, at most 64 in one run. Each must be valid against the set the one before it made. One
that is present but invalid refuses the whole chain (`bad_key_statement`, exit 3), and the gateway
keeps the set it had.

An update looks for statements in the bundle's `release-keys/` folder, or, for a manifest at
`https://host/path/manifest.json`, at `https://host/path/release-keys/<N>.json`. A missing
statement (404) ends the chain; any other fetch error refuses the update. Statements are applied
before the manifest's signature is checked, so a release signed by a key a statement adds
verifies.

`deploy/sign-keys` writes, signs and checks statements on the machine that holds a root key:
`new`, `sign <N>.json --key <signer>`, `verify --trust DIR --statements DIR` and
`fingerprint`. The shell updater and `sign-keys verify` apply the same rules, and a test runs
both on the same statements.

## On a gateway

- `nodescale-gateway update keys` prints the trust set: owner key, project trust set or none; the
  version; the threshold; each release and root key's fingerprint; how many fingerprints are
  refused.
- `nodescale-gateway update keys --from DIR`, `--bundle DIR` or `--manifest URL` applies the chain
  from there and prints what changed.
- `nodescale-gateway update trust PEM` sets an owner key, and refuses one on the refused list.
- Every update checks the manifest's signature before it reads the manifest. With an owner key,
  that key only. Otherwise any release key in `trust/release/` that is not refused; with none,
  the update is refused (`untrusted`). The log names the fingerprint that verified. No option
  skips the check.
- `nodescale-gateway status` lists the trusted release keys' fingerprints, or says every update
  is refused.

## The installer

- **By default** `install.sh` installs the project's trust set from its own tree, applies the
  tree's statements, and prints each project release key's fingerprint for you to compare with
  `SECURITY.md`. It then applies the statements beside the release (a bundle's
  `release-keys/`, or `release-keys/` beside the `--manifest` URL). A bundle's manifest, or a
  `--registry` release's, must verify with a trusted key; both paths use one check
  (`verify_release`), the same rules `nodescale-gateway update` applies. When no release key is
  trusted, either install stops and names the two ways on: `--release-key` with your own
  key, or `--unsigned`. A first install also stops, naming the same two ways, while the tree's
  `keys/root/` holds fewer distinct root keys than `keys/threshold`: that trust set would refuse
  every key statement, and the first one beside a release would leave the gateway refusing every
  update. A `--registry` release is pinned in `.env` and pulled by the digests its
  manifest gives.
- **`--release-key PEM`** trusts that key only, as an owner key.
- **`--unsigned`** trusts no key, installs the bundle or the `--registry` release without checking
  its signature, warns loudly, and says every update will be refused. It cannot be given with `--release-key`.
- **Images built on the gateway** (no `--bundle` or `--registry`) have nothing to check. The trust set is
  installed all the same, unless `--release-key` or `--unsigned` is given.
- **A repair run** keeps an existing owner key, and installs the tree's trust set only where the
  gateway has none, so it never moves a gateway's trust set back, nor forward: a gateway keeps
  the set it was installed with until a key statement changes it.

An install is only as trusted as the installer: someone who can swap the bundle and the
installer together can swap the keys too. The keys protect a bundle fetched apart from the
installer, and every update after the install. Compare the fingerprints the installer prints
with `SECURITY.md`, which you read from a source other than the download.

## The release workflow

`.github/workflows/release.yml` builds, signs and publishes a release:

1. **plan** decides whether the run is a release or a dry run. A tag `v<VERSION>` is a release; a
   tag `v<VERSION>-rc.<n>` (n from 1) is a release candidate, the same run made a draft release
   marked prerelease, which proves the release path and its approvers before the release; a
   manual run with `dry_run` (the default) is a dry run. A push to a branch starts no run. A
   release on any other ref stops here. A dry run may start on a branch, but its sign job can
   get a token only on a `v*` tag (see "The gate"), so a dry run started from a branch builds
   and then stops at the sign job's Google sign-in.
2. **build**, on amd64 and arm64 runners, runs `scripts/check-release` and then
   `deploy/build-images.sh --arch <arch> --bundle out/<arch>`. It has no access to the key.
3. **sign** is the only job that can reach the key. It recomputes each `images.tar`'s SHA-256
   and compares it with the manifest; signs in to Google Cloud with a short-lived token from the
   run's OIDC identity (no stored credential); reads the key's public half from KMS and compares
   its fingerprint with `RELEASE_KEY_FINGERPRINT`; signs each manifest with `deploy/sign-release
   --key gcpkms:<key version> --profile production`; and verifies each signature with
   `openssl dgst -sha256 -verify`, as a gateway does. A release verifies with the matching key
   in `deploy/keys/release/` and stops if there is none. A dry run signs only with a key no
   gateway trusts: it stops when the key is under `deploy/keys/release/` or on
   `deploy/keys/refused.txt`, and verifies with the public key KMS returns. Its manifest is
   published, so it must never install; the dry-run key version is never committed afterwards.
   It writes `signing-record.json`: whether the run is a release or a DRY RUN, the version, tag
   and commit, the key's fingerprint, each manifest's SHA-256, the run, who started it and who
   approved it.
4. **publish** checks each bundle again and packs one archive per architecture,
   `nodescale-gateway-<version>-<arch>.tar`, holding a folder with `manifest.json`,
   `manifest.json.sig`, `images.tar` and `release-keys/` (the statements in
   `deploy/keys/statements/`). It attaches them with `SHA256SUMS` and the signing record to a
   GitHub release whose notes give the key's fingerprint. A release is a draft for its tag, which
   a person reviews and publishes once its candidate has passed the hardware checks
   (`docs/release-checklist.md`). A dry run is a prerelease named `dryrun-<run id>`, titled
   and noted DRY RUN, with no install steps in its notes. It changes nothing in the bundles.

The workflow reads four repository variables, and the sign job fails naming any that is unset:
`GCP_WIF_PROVIDER` (the workload identity provider), `GCP_SIGNER_SA` (the service account
allowed to sign), `KMS_KEY_VERSION` (the key version's resource name) and
`RELEASE_KEY_FINGERPRINT`. There are no secrets. No step prints a value other than the
fingerprint. Two runs never overlap.

**The gate.** The sign job runs in the GitHub environment `release`. On a plan that has
environment protection rules, that environment has required reviewers, with self-review
prevented: a second maintainer approves the run before the job starts, and the signing record
names who did.
In a private repository on GitHub's Free, Pro or Team plan, environments have no protection
rules, variables or branch rules, so a copy of the workflow there reads only repository variables
and signs without an approval. On the Google Cloud side the workload identity provider admits
a token only when all of these hold: the repository is `nodescale-dev/nodescale` and its
repository id is `1458906709`, the environment is `release`, the job's workflow
(`job_workflow_ref`) starts `nodescale-dev/nodescale/.github/workflows/release.yml@`, and the
ref starts `refs/tags/v`. A run on any other ref, a dry run started from a branch included,
fails at the sign job's Google sign-in. The signing service account may only sign with the one
key version.
Another workflow's job that gets an OIDC token, such as the test signer's (below), runs in
another environment and another workflow file, so the release key's provider refuses it.

## The test signer

The test signer signs secure node images built with the `test-key` profile, and nothing else:
not a release manifest, not a key statement, not a production image. It is an ECDSA P-256 key
in Google Cloud KMS, made there and never exported.

`.github/workflows/test-image.yml` is the only thing that signs with it. Anyone with write
access to the repository starts it by hand, on `main` or a `v*` tag, and every `v*` tag starts
it. It runs in five jobs, and only two of them, `sign-boot` and `sign-gbl`, get an OIDC token:

1. **build** builds the reference node's main SoC and coprocessor images from that commit with
   `firmware/tools/secure_build.sh <project> --profile test-key --no-sign --public-key <pem>`,
   which compiles the test signer's public key into the core and signs nothing, and has
   Commander write the bytes to sign for secure boot (`sign.py extsign`).
2. **sign-boot** signs them (`sign.py sign-file`).
3. **package** puts those signatures in and has Commander write each GBL's bytes to sign
   (`sign.py extsign-gbl`).
4. **sign-gbl** signs them.
5. **finish** puts those signatures in (`sign.py finish`), verifies each image file's signature,
   and the secure boot signature of the image it carries, with `firmware/python/tools/gbl.py`
   and the public key, checks that the main SoC's core holds that key, and uploads the signed
   image files, the signed images for flashing over a debugger and a `signing-record.json` (the
   commit, the ref, the key's fingerprint, each file's SHA-256, the run and who started it) as
   one artifact, kept 30 days.

The vendor toolchain (the SDK, the compilers and Commander) is installed by version and package
revision, not checked against a hash, so it runs only in the jobs with no token. The two sign jobs
run no toolchain: only actions pinned to a commit, uv checked against its SHA-256, and `sign.py`
from a Python environment of wheels installed with `--require-hashes` and `--no-build` from
`deploy/release/requirements-kms.txt`. Each job checks every file it takes from the job before
against the SHA-256 digests that job reported as its outputs
(`scripts/release/artifact_digests.py`), and stops on any difference, a missing file or an extra
one. Those digests prove only that nothing changed between jobs. The bytes to sign and the public
key compiled into the core both come from the build, whose toolchain is installed by version, not
by hash, and the repository's rules do not cover the toolchain. A compromised toolchain never
holds a token, but it can still get anything signed with the test key: a sign job signs the
SHA-256 of whatever bytes the build hands over. That is bounded by the key itself, which no
production bootloader trusts, and which the production profile and a gateway set up from this
tree refuse (below). finish checks that the main SoC's core holds the
test key's public point, the key it checks coprocessor images with. For the code it builds, the
signer relies on the repository's rules for what reaches the refs that may sign. `main` takes a
reviewed pull request (only a repository admin may bypass it), and a tag ruleset on `refs/tags/v*`
lets only a repository admin create, move or delete a `v*` tag. Only a run on reviewed code on
`main`, or on a `v*` tag only an admin can create, ever signs. No job keeps a cache.

The jobs run in the GitHub environment `test-key` (all but package and finish, which read only
what the jobs before them report), which allows `main` and `v*` tags and has no reviewers. The
sign jobs sign in to Google Cloud with a short-lived token from the run's OIDC identity. The
workload identity provider admits a token only from the repository `nodescale-dev/nodescale`
(repository id `1458906709`), the environment `test-key`, a `job_workflow_ref` starting
`nodescale-dev/nodescale/.github/workflows/test-image.yml@`, and the ref `refs/heads/main` or a
ref starting `refs/tags/v`; the service account may only sign with the test key's one key
version. The workflow reads five environment variables and fails naming any that is unset:
`TEST_GCP_WIF_PROVIDER`, `TEST_GCP_SIGNER_SA`, `TEST_KMS_KEY_VERSION`, `TEST_KEY_FINGERPRINT`
and `TEST_KEY_PUBLIC_PEM`, the public key in PEM. The build checks `TEST_KEY_PUBLIC_PEM`
against `TEST_KEY_FINGERPRINT`, and each sign job checks the key KMS holds against the same
fingerprint before it signs, so the key compiled into the core is the key that signs. The public
key the build compiles in is a variable, beside its fingerprint, and changes with it when the key
is replaced; the copy in `firmware/python/tests/vectors/test-signer.pub.pem` is for `build`'s check and
the tests that refuse it. There are no secrets.

Test-key images are for test boards, whose `test-key` bootloader takes its key from an erasable
flash page. A production bootloader trusts only the key its maker provisioned, never this one,
so it refuses every image the test signer signs. The tree makes that a rule too. The test
signer's fingerprint is on `firmware/python/tools/signing-denylist.txt`, so the production
profile neither signs with it nor builds an image that trusts it (`secure_build.sh --profile
production` refuses it before building, given as `--key` or `--public-key`). It is also on
`deploy/keys/refused.txt`, which reaches a gateway's trust set when `install.sh` installs that
set from this tree, and `install.sh --release-key` refuses a key on it even on a gateway with no
trust set yet. A gateway whose trust set came from an older tree keeps that set's refused list,
which does not hold the key, and `install.sh` keeps an existing set. `build` fails unless
`TEST_KEY_FINGERPRINT` is the fingerprint of `firmware/python/tests/vectors/test-signer.pub.pem`
and on both lists (`scripts/release/check_test_signer.py`), so a replaced key cannot run until the
tree names it. If the key leaks, only boards given its public half trust it. To replace the key,
disable the key version in KMS, make a new one, set `TEST_KMS_KEY_VERSION`,
`TEST_KEY_FINGERPRINT` and `TEST_KEY_PUBLIC_PEM` to it, replace
`firmware/python/tests/vectors/test-signer.pub.pem`, and add the new fingerprint to both lists;
keep the old one there.

## When a key leaks

- **The project release key.** The root keys sign a statement that drops it and adds a new
  release key, and puts its fingerprint on the refused list; the spare signs releases meanwhile.
  Its fingerprint also goes on `firmware/python/tools/signing-denylist.txt`, so the project's
  own tools refuse to sign with it. The next release carries the statement. A gateway keeps its
  trust set, and a re-run of `install.sh` does not replace it: to move one by hand, remove
  `/opt/nodescale/trust` and run `install.sh` again from a tree that holds the new keys, or trust
  a key of the owner's own with `nodescale-gateway update trust`, which leaves the project's keys
  and their statements behind.
- **A root key.** The two other root holders sign a statement that replaces it.
- **Two root keys.** The holders can make any trust set. Gateways must be moved by hand, the
  same two ways, and the security advisory says how.

The limit: a gateway receives a statement only when its owner updates it. A gateway that is
never updated keeps trusting a leaked key, and anyone holding that key can sign a release it
installs. The advisory tells owners to update, or to remove the key by hand.

A statement reaches a gateway only through the release it updates from: the bundle, or the
host that serves the manifest. Whoever controls that bundle or host can withhold a statement
that revokes a key, and offer a release the leaked key signed instead. So revocation reaches a
gateway only when it updates from a source the project controls. The owner of a gateway that
updates from anywhere else (a mirror, a bundle someone hands over, their own host) must act by
hand: apply the statement from this repository (`nodescale-gateway update keys --from
deploy/keys`), or trust a key of their own with `update trust`.

## Still open

- **Anti-rollback.** A gateway installs an older signed release after a newer one; rotating
  keys does not stop it. A version floor in the manifest check is the fix.
