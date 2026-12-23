#!/usr/bin/env bash
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# `nodescale-gateway update` against a stand-in docker (update-stubs/docker) and the real
# compose.yml: the state machine, its refusals, the rollback that puts .env back byte for byte,
# the migration guard, recovery after an interruption, the daily timer's choice between check
# and apply, and which keys a release must be signed by: the owner key, or any release key of
# the project trust set, with the key statements beside a release applied first (every rule of
# a statement is a case of test_key_statements.sh; here, how check and apply use them). No
# daemon is needed; `docker compose config` runs for real.
#
#     bash deploy/tests/test_update.sh            # every case
#     UPDATE_TEST_ONLY=<regex> bash deploy/tests/test_update.sh
# Each check's condition is a string expect() evaluates, so its $ expands there.
# shellcheck disable=SC2016,SC2034
set -uo pipefail
DEPLOY="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CMD="$DEPLOY/host/nodescale-gateway"
REAL_DOCKER="$(command -v docker)" || { echo "test_update: needs the docker CLI (compose config only)"; exit 1; }
export REAL_DOCKER
ONLY="${UPDATE_TEST_ONLY:-.}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
fails=0 n=0
ok() { echo "  ok: $*"; }
bad() { echo "FAIL: $*"; fails=$((fails + 1)); }
expect() { if eval "$2"; then ok "$1"; else bad "$1"; [ -z "${OUT:-}" ] || sed 's/^/      | /' <<< "$OUT" | tail -n 12; fi; }

h() { printf 'sha256:%064d' "$1"; } # a digest or id, from a number

# The release key and another one, made for this run in TMP and deleted with it; never committed.
for k in key other; do
    openssl ecparam -name prime256v1 -genkey -noout -out "$TMP/$k.pem" 2> /dev/null \
        && openssl ec -in "$TMP/$k.pem" -pubout -out "$TMP/$k.pub.pem" 2> /dev/null || { echo "test_update: needs openssl"; exit 1; }
done
sign() { openssl dgst -sha256 -sign "$TMP/${2:-key}.pem" -out "$1.sig" "$1"; } # sign <manifest> [key]
# Project keys for the trust-set cases: release keys p1 p2 p3, root keys r1 to r6.
# shellcheck source-path=SCRIPTDIR source=fixtures/key_statements.sh
. "$DEPLOY/tests/fixtures/key_statements.sh"
ks_init "$TMP/ks"
ks_key p1 p2 p3 r1 r2 r3 r4 r5 r6 || exit 1
psign() { openssl dgst -sha256 -sign "$TMP/ks/$2.pem" -out "$1.sig" "$1"; } # psign <manifest> <project key>
# project [ks_tree's arguments]: the gateway trusts a project trust set (version 0), no owner key.
project() {
    rm -f "$G/release-key.pub.pem"
    ks_tree "$G/trust" 2 "$@"
    rm -rf "$G/trust/statements"
    echo 0 > "$G/trust/version"
}
tsnap() { (cd "$G/trust" && find . -type f -exec cksum {} + | sort); }

# gateway <name>: a gateway folder (NODESCALE_DIR) running gateway-server (image 1, head h2),
# caddy (image 2) and docker-proxy, each container in sync with compose.yml and .env.
gateway() {
    local svc
    G="$TMP/$1/gw" S="$TMP/$1/stub"
    mkdir -p "$G" "$S/knobs" "$S/bin"
    cp "$DEPLOY/compose.yml" "$G/compose.yml"
    cp "$DEPLOY/.env.example" "$G/.env"
    chmod 640 "$G/.env"
    cp "$DEPLOY/tests/update-stubs/docker" "$DEPLOY/tests/update-stubs/timeout" "$S/bin/"
    cat > "$S/images.tsv" << EOF
localhost/gateway-server:latest $(h 1)
localhost/caddy:latest $(h 2)
ghcr.io/tecnativa/docker-socket-proxy:v0.4.1 $(h 3)
EOF
    printf '%s h2\n' "$(h 1)" > "$S/heads.tsv"
    echo h2 > "$S/db_heads"
    cat > "$S/registry.tsv" << EOF
registry.example/im/gateway-server@$(h 101) $(h 11)
registry.example/im/caddy@$(h 102) $(h 12)
registry.example/im/caddy@$(h 202) $(h 22)
registry.example/im/gateway-server@$(h 301) $(h 31)
EOF
    printf '%s h3\n%s h1\n' "$(h 11)" "$(h 31)" >> "$S/heads.tsv"
    : > "$S/load.tsv"
    export STUB_DIR="$S"
    for svc in gateway-server caddy docker-proxy; do
        PATH="$S/bin:$PATH" docker compose --ansi never --project-directory "$G" up -d --no-deps "$svc" > /dev/null || bad "setup: up $svc"
    done
    : > "$S/calls.log"
    cp "$TMP/key.pub.pem" "$G/release-key.pub.pem"
    cp -p "$G/.env" "$TMP/$1/env.orig"
}

# release <file> <version> <name>=<digest number>...: a gateway-release/1 manifest.
release() {
    local file="$1" version="$2" sep="" pair
    shift 2
    {
        printf '{"format": "gateway-release/1", "version": "%s", "arch": "amd64", "images": [' "$version"
        for pair in "$@"; do
            printf '%s{"name": "%s", "ref": "registry.example/im/%s:%s", "digest": "%s"}' "$sep" "${pair%%=*}" "${pair%%=*}" "$version" "$(h "${pair#*=}")"
            sep=", "
        done
        printf ']}\n'
    } > "$file"
    sign "$file"
}

run() { # run <args...>: the command against the current gateway; OUT and RC
    OUT="$(PATH="$S/bin:$PATH" NODESCALE_DIR="$G" UPDATE_POLL_S=0 UPDATE_STEADY_S=0 UPDATE_VERIFY_TIMEOUT_S=2 \
        UPDATE_MIN_FREE_MB="${MIN_FREE:-1}" "$CMD" update "$@" 2>&1)"
    RC=$?
}
job_state() { jq -r "$2" "$(ls -d "$G"/updates/*-"$1"*/state.json | tail -n 1)"; }
mode() { stat -c %a "$1" 2> /dev/null || stat -f %Lp "$1"; }
private_job() { # private_job <service> <file...>: the job's folder and the updates folder 0700, each file 0600
    local j f
    j="$(ls -d "$G"/updates/*-"$1"* | tail -n 1)"
    shift
    [ "$(mode "$G/updates")" = 700 ] && [ "$(mode "$j")" = 700 ] || return 1
    for f in "$@"; do [ "$(mode "$j/$f")" = 600 ] || return 1; done
}
env_same() { cmp -s "$G/.env" "$TMP/$CASE/env.orig" && [ "$(stat -c %a "$G/.env" 2> /dev/null || stat -f %Lp "$G/.env")" = 640 ]; }
no_change_calls() { ! grep -Eq '^(pull|load|compose .* up -d --no-deps (--force-recreate )?[a-z-]+$)' "$S/calls.log"; }
container_id() { jq -r .Image "$S/containers/$1.json"; }
case_() { CASE="$1"; [[ "$1" =~ $ONLY ]] || return 1; n=$((n + 1)); echo "== $1"; gateway "$1"; }

if case_ happy-caddy; then
    release "$TMP/r.json" 0.7.0 caddy=102
    run apply --manifest "file://$TMP/r.json" --service caddy
    expect "exit 0" '[ "$RC" = 0 ]'
    expect "succeeded" '[ "$(job_state caddy .state)" = succeeded ]'
    expect "states in order" '[ "$(grep -o "\"state\":\"[a-z_]*\"" "$G/updates/history.jsonl" | cut -d\" -f4 | paste -sd " " -)" = "checking pulling pinned recreating verifying succeeded" ]'
    expect ".env: CADDY_IMAGE pinned by digest, every other line as it was" \
        '[ "$(diff "$TMP/$CASE/env.orig" "$G/.env" | grep "^[<>]")" = "> CADDY_IMAGE=registry.example/im/caddy@$(h 102)" ]'
    expect ".env keeps its mode" '[ "$(stat -c %a "$G/.env" 2> /dev/null || stat -f %Lp "$G/.env")" = 640 ]'
    expect "the copies of .env are 0600, in a 0700 job folder inside a 0700 updates folder" 'private_job caddy env.bak env.new'
    expect "caddy runs the release's image" '[ "$(container_id caddy)" = "$(h 12)" ]'
    expect "gateway-server untouched (the pin is blanked in its environment)" \
        '! grep -q "up -d --no-deps.* gateway-server$" "$S/calls.log" && [ "$(container_id gateway-server)" = "$(h 1)" ]'
fi

if case_ happy-agent-host; then
    # A gateway that runs the agent overlay: compose reads both files.
    cp -R "$DEPLOY/agent" "$G/agent"
    printf 'COMPOSE_FILE=compose.yml:agent/compose.agent.yml\n' >> "$G/.env"
    cp -p "$G/.env" "$TMP/$CASE/env.orig"
    printf 'localhost/agent-host:latest %s\n' "$(h 5)" >> "$S/images.tsv"
    printf 'registry.example/im/agent-host@%s %s\n' "$(h 105)" "$(h 15)" >> "$S/registry.tsv"
    # From $G, as the command runs compose: a relative COMPOSE_FILE resolves against the working directory.
    for svc in gateway-server caddy agent-host; do
        (cd "$G" && PATH="$S/bin:$PATH" docker compose --ansi never --project-directory "$G" up -d --no-deps "$svc" > /dev/null) || bad "setup: up $svc"
    done
    : > "$S/calls.log"
    release "$TMP/r.json" 0.7.0 agent-host=105
    run apply --manifest "file://$TMP/r.json" --service agent-host
    expect "exit 0" '[ "$RC" = 0 ]'
    expect "succeeded" '[ "$(job_state agent-host .state)" = succeeded ]'
    expect ".env: AGENT_HOST_IMAGE pinned by digest, every other line as it was" \
        '[ "$(diff "$TMP/$CASE/env.orig" "$G/.env" | grep "^[<>]")" = "> AGENT_HOST_IMAGE=registry.example/im/agent-host@$(h 105)" ]'
    expect "agent-host runs the release's image" '[ "$(container_id agent-host)" = "$(h 15)" ]'
fi

if case_ all-services; then
    release "$TMP/r.json" 0.7.0 gateway-server=101 caddy=102 tftpd-hpa=103 wisun-br=104 agent-host=105
    run apply --manifest "file://$TMP/r.json"
    expect "exit 0" '[ "$RC" = 0 ]'
    expect "wisun-br left alone: it forms the mesh" 'grep -q "left alone: wisun-br forms the mesh" <<< "$OUT"'
    expect "tftpd-hpa left alone: its profile is off here" 'grep -q "left alone: tftpd-hpa does not run on this gateway" <<< "$OUT"'
    expect "agent-host left alone: no agent overlay here" 'grep -q "left alone: agent-host does not run on this gateway" <<< "$OUT"'
    expect "gateway-server and caddy succeeded" '[ "$(job_state gateway-server .state)/$(job_state caddy .state)" = succeeded/succeeded ]'
    expect "the database was backed up at h2 first" 'grep -qx "HEADS=h2" "$(ls -d "$G"/updates/*-gateway-server)/db.bak.log"'
    expect "the database backup and the copies of .env are 0600, in a 0700 job folder" 'private_job gateway-server db.bak db.bak.log env.bak env.new'
    expect "the database is at the new image's head" '[ "$(cat "$S/db_heads")" = h3 ]'
    expect "nothing pulled for wisun-br" '! grep -q "pull.*wisun-br" "$S/calls.log"'
fi

for svc in wisun-br wsbrd openthread; do
    if case_ "refuse-$svc"; then
        release "$TMP/r.json" 0.7.0 caddy=102 "$svc=104"
        run apply --manifest "file://$TMP/r.json" --service "$svc"
        expect "exit 3 (refused before any change)" '[ "$RC" = 3 ]'
        expect "says it forms the mesh" 'grep -q "refused (mesh_service)" <<< "$OUT"'
        expect ".env byte for byte, no job, nothing pulled or started" 'env_same && [ ! -e "$G/updates/history.jsonl" ] && no_change_calls'
    fi
done

if case_ refuse-tag; then
    release "$TMP/r.json" 0.7.0 caddy=102
    sed -i.x "s/$(h 102)/latest/" "$TMP/r.json"
    sign "$TMP/r.json"
    run apply --manifest "file://$TMP/r.json"
    expect "a tag in place of a digest: refused (bad_manifest)" '[ "$RC" = 3 ] && grep -q "refused (bad_manifest)" <<< "$OUT"'
    expect ".env untouched, nothing pulled" 'env_same && no_change_calls'
fi

if case_ refuse-arch; then
    release "$TMP/r.json" 0.7.0 caddy=102
    STUB_ARCH=aarch64 run apply --manifest "file://$TMP/r.json"
    expect "an amd64 release on an arm64 gateway: refused (wrong_arch)" '[ "$RC" = 3 ] && grep -q "refused (wrong_arch)" <<< "$OUT"'
fi

if case_ refuse-http; then
    run apply --manifest "http://example.invalid/r.json"
    expect "an http:// manifest: refused" '[ "$RC" = 3 ] && grep -q "must be https:// or file://" <<< "$OUT"'
fi

if case_ low-disk; then
    release "$TMP/r.json" 0.7.0 caddy=102
    MIN_FREE=999999999 run apply --manifest "file://$TMP/r.json"
    expect "fails low_disk" '[ "$RC" = 1 ] && [ "$(job_state caddy .error)" = low_disk ]'
    expect ".env untouched, nothing pulled or started" 'env_same && no_change_calls'
fi

if case_ drift; then
    jq '.Config.Labels["com.docker.compose.config-hash"] = "edited"' "$S/containers/gateway-server.json" > "$S/x" && mv "$S/x" "$S/containers/gateway-server.json"
    release "$TMP/r.json" 0.7.0 caddy=102
    run apply --manifest "file://$TMP/r.json"
    expect "gateway-server out of step with compose: caddy's update fails drift" '[ "$RC" = 1 ] && [ "$(job_state caddy .error)" = drift ]'
    expect "the reason names gateway-server" 'grep -q "drift gateway-server" <<< "$(job_state caddy .message)"'
    expect ".env untouched, nothing pulled or started" 'env_same && no_change_calls'
fi

if case_ unhealthy; then
    h 12 > "$S/bad.txt"
    release "$TMP/r.json" 0.7.0 caddy=102
    run apply --manifest "file://$TMP/r.json"
    expect "fails unhealthy, rolled back" '[ "$RC" = 1 ] && [ "$(job_state caddy .error)/$(job_state caddy .rolled_back)" = unhealthy/true ]'
    expect ".env byte for byte, mode 640" 'env_same'
    expect "caddy back on its previous image, healthy" '[ "$(container_id caddy)" = "$(h 2)" ] && grep -q "back on localhost/caddy:latest, healthy" <<< "$(job_state caddy .message)"'
    expect "the record says it is no longer pinned" '[ "$(job_state caddy .pinned)" = false ]'
fi

if case_ dry-run; then
    touch "$S/knobs/dryrun_extra"
    release "$TMP/r.json" 0.7.0 caddy=102
    run apply --manifest "file://$TMP/r.json"
    expect "a dry run that would change a second container fails dry_run_mismatch" '[ "$RC" = 1 ] && [ "$(job_state caddy .error)" = dry_run_mismatch ]'
    expect ".env byte for byte, and no real up" 'env_same && ! grep -Eq "^compose .* up -d --no-deps (--force-recreate )?caddy$" "$S/calls.log"'
fi

if case_ unblanked-pin; then
    # Without the blanking in gateway-server's environment, a caddy pin changes gateway-server.
    grep -v '^      - CADDY_IMAGE=$' "$DEPLOY/compose.yml" > "$G/compose.yml"
    for svc in gateway-server caddy docker-proxy; do
        PATH="$S/bin:$PATH" docker compose --ansi never --project-directory "$G" up -d --no-deps "$svc" > /dev/null
    done
    release "$TMP/r.json" 0.7.0 caddy=102
    run apply --manifest "file://$TMP/r.json"
    expect "the dry run catches the pin changing gateway-server's configuration" \
        '[ "$(job_state caddy .error)" = dry_run_mismatch ] && grep -q "changes another service" <<< "$(job_state caddy .message)" && env_same'
fi

if case_ older-gateway-server; then
    release "$TMP/new.json" 0.7.0 gateway-server=101
    release "$TMP/old.json" 0.5.0 gateway-server=301
    release "$TMP/back.json" 0.6.0 gateway-server=1
    printf 'localhost/gateway-server:0.6.0 %s\n' "$(h 1)" >> "$S/images.tsv"
    run apply --manifest "file://$TMP/new.json"
    first="$(basename "$(ls -d "$G"/updates/*-gateway-server)")"
    expect "0.6.0 (h2) to 0.7.0 (h3) succeeds and backs up the database at h2" '[ "$RC" = 0 ] && grep -qx HEADS=h2 "$G/updates/$first/db.bak.log"'
    cp -p "$G/.env" "$TMP/$CASE/env.orig"
    run apply --manifest "file://$TMP/old.json"
    expect "an image at h1 on a database at h3: refused (needs_restore)" '[ "$RC" = 1 ] && grep -q "older than the database" <<< "$OUT" && grep -q needs_restore <<< "$OUT"'
    expect ".env untouched, nothing recreated" 'env_same && [ "$(container_id gateway-server)" = "$(h 11)" ]'
    run apply --manifest "file://$TMP/old.json" --service gateway-server --restore-from "$first"
    expect "--restore-from a backup at h2 for an image at h1: restore_unusable" '[ "$RC" = 1 ] && grep -q restore_unusable <<< "$OUT" && env_same'
    sed -i.x 's/^HEADS=h2$/HEADS=h1/' "$G/updates/$first/db.bak.log"
    run apply --manifest "file://$TMP/old.json" --service gateway-server --restore-from "$first"
    expect "with a backup at h1: succeeded, the database restored from it" '[ "$RC" = 0 ] && [ -s "$S/restored.bin" ] && [ "$(container_id gateway-server)" = "$(h 31)" ]'
    expect "--restore-from with a newer image: refused" \
        'run apply --manifest "file://$TMP/new.json" --service gateway-server --restore-from "$first"; [ "$RC" = 1 ] && grep -q "for an image older" <<< "$OUT"'
fi

if case_ lineage; then
    # 0.8.0's migrations start from a baseline of their own (b1): it has none of the database's
    # revisions, and the running image (h2) has none of 0.8.0's, so 0.8.0 is not older.
    printf 'registry.example/im/gateway-server@%s %s\n' "$(h 401)" "$(h 41)" >> "$S/registry.tsv"
    printf '%s b1\n' "$(h 41)" >> "$S/heads.tsv"
    release "$TMP/cut.json" 0.8.0 gateway-server=401
    run apply --manifest "file://$TMP/cut.json"
    expect "an image on another revision line: refused (lineage_mismatch), not sent to a restore" \
        '[ "$RC" = 1 ] && [ "$(job_state gateway-server .error)" = lineage_mismatch ] && grep -q "revision line" <<< "$OUT" && ! grep -q needs_restore <<< "$OUT"'
    expect ".env untouched, nothing recreated, the database where it was" \
        'env_same && [ "$(container_id gateway-server)" = "$(h 1)" ] && [ "$(cat "$S/db_heads")" = h2 ]'
    refused="$(basename "$(ls -d "$G"/updates/*-gateway-server | tail -n 1)")"
    run apply --manifest "file://$TMP/cut.json" --service gateway-server --restore-from "$refused"
    expect "--restore-from does not get past it: no backup is on the image's line" \
        '[ "$RC" = 1 ] && [ "$(job_state gateway-server .error)" = lineage_mismatch ] && env_same'
fi

if case_ rollback-database; then
    h 11 > "$S/bad.txt"
    release "$TMP/r.json" 0.7.0 gateway-server=101
    run apply --manifest "file://$TMP/r.json"
    expect "a gateway-server that migrates to h3 and never turns healthy: rolled back" \
        '[ "$RC" = 1 ] && [ "$(job_state gateway-server .error)/$(job_state gateway-server .rolled_back)" = unhealthy/true ]'
    expect "the database restored to h2 from the job's backup" '[ "$(cat "$S/db_heads")" = h2 ] && grep -q "database restored to \[h2\]" <<< "$(job_state gateway-server .message)"'
    expect "gateway-server back on its image, .env byte for byte" '[ "$(container_id gateway-server)" = "$(h 1)" ] && env_same'
fi

if case_ skip; then
    printf 'registry.example/im/caddy@%s %s\n' "$(h 9)" "$(h 2)" >> "$S/registry.tsv"
    release "$TMP/r.json" 0.6.2 caddy=9
    run apply --manifest "file://$TMP/r.json"
    expect "the image it runs: skipped, exit 0" '[ "$RC" = 0 ] && [ "$(job_state caddy .state)" = skipped ]'
    expect "no pin, no recreate" 'env_same && ! grep -Eq "up -d --no-deps (--force-recreate )?caddy$" "$S/calls.log"'
    run check --manifest "file://$TMP/r.json"
    expect "check says current" 'grep -qx "caddy: current (0.6.2)" <<< "$OUT"'
fi

if case_ busy; then
    mkdir -p "$G/updates/.lock"
    echo "$$ $(PATH="$S/bin:$PATH" NODESCALE_DIR="$G" bash -c 'cat /proc/sys/kernel/random/boot_id 2>/dev/null || sysctl -n kern.boottime | sed -E "s/.*sec = ([0-9]+).*/\1/"')" > "$G/updates/.lock/owner"
    release "$TMP/r.json" 0.7.0 caddy=102
    run apply --manifest "file://$TMP/r.json"
    expect "a live lock: refused (busy)" '[ "$RC" = 3 ] && grep -q "refused (busy)" <<< "$OUT" && env_same'
    echo "999999 old-boot" > "$G/updates/.lock/owner"
    run apply --manifest "file://$TMP/r.json"
    expect "a lock from a dead process: taken over" '[ "$RC" = 0 ]'
fi

if case_ recover; then
    # A job killed after its pin, before the recreate: the pin is undone.
    release "$TMP/r.json" 0.7.0 caddy=102
    run apply --manifest "file://$TMP/r.json"
    j="$(ls -d "$G"/updates/*-caddy)"
    cp -p "$TMP/$CASE/env.orig" "$G/.env"
    cp -p "$G/.env" "$j/env.bak"
    echo "CADDY_IMAGE=registry.example/im/caddy@$(h 202)" >> "$G/.env"
    jq --arg i "registry.example/im/caddy@$(h 202)" '.state = "pinned" | .pid = 999999 | .pinned = true | .recreated = false | .image = $i' "$j/state.json" > "$j/x" && mv "$j/x" "$j/state.json"
    run recover
    expect "pinned and interrupted: .env byte for byte, state interrupted" \
        '[ "$RC" = 0 ] && env_same && [ "$(jq -r .state "$j/state.json")/$(jq -r .error "$j/state.json")" = interrupted/interrupted ]'
    # A job killed mid-recreate: finished on its image when it turns healthy.
    echo "CADDY_IMAGE=registry.example/im/caddy@$(h 202)" >> "$G/.env"
    printf 'registry.example/im/caddy@%s %s\n' "$(h 202)" "$(h 22)" >> "$S/images.tsv"
    jq --arg i "registry.example/im/caddy@$(h 202)" --arg t "$(h 22)" '.state = "recreating" | .pid = 999999 | .pinned = true | .recreated = false | .image = $i | .target_id = $t | .error = null' "$j/state.json" > "$j/x" && mv "$j/x" "$j/state.json"
    run recover
    expect "recreating and interrupted (the flag not yet written): finished, caddy on the pinned image" \
        '[ "$(jq -r .state "$j/state.json")" = succeeded ] && [ "$(container_id caddy)" = "$(h 22)" ] && grep -q "finished at recovery" "$j/state.json"'
    # The same, with an image that never turns healthy: rolled back.
    h 22 > "$S/bad.txt"
    jq '.state = "verifying" | .pid = 999999' "$j/state.json" > "$j/x" && mv "$j/x" "$j/state.json"
    run recover
    expect "verifying, interrupted, and unhealthy at recovery: rolled back, .env byte for byte" \
        '[ "$(jq -r .state "$j/state.json")/$(jq -r .rolled_back "$j/state.json")" = failed/true ] && cmp -s "$j/env.bak" "$G/.env"'
    run recover
    expect "a second recover finds nothing" 'grep -q "recover: 0 interrupted" <<< "$OUT"'
fi

if case_ timer; then
    release "$TMP/r.json" 0.7.0 caddy=102
    run scheduled
    expect "no UPDATE_MANIFEST_URL: nothing checked" '[ "$RC" = 0 ] && grep -q "nothing to check" <<< "$OUT" && [ ! -e "$G/updates" ]'
    echo "UPDATE_MANIFEST_URL=file://$TMP/r.json" > "$G/update.conf"
    run scheduled
    expect "by default: check only" '[ "$RC" = 0 ] && grep -q "caddy: update to 0.7.0" <<< "$OUT" && grep -q "UPDATE_AUTO_APPLY is off" <<< "$OUT"'
    expect "nothing applied" 'env_same && [ ! -e "$G/updates/history.jsonl" ] && no_change_calls'
    echo 'UPDATE_AUTO_APPLY="true"' >> "$G/update.conf"
    run scheduled
    expect "with UPDATE_AUTO_APPLY=true: applied" '[ "$RC" = 0 ] && [ "$(job_state caddy .state)" = succeeded ]'
    run scheduled
    expect "then: nothing to do" 'grep -q "check: 0 update" <<< "$OUT"'
fi

# bundle <dir> <version> <name>=<id number>...: a release bundle whose images.tar holds only
# the two indexes the updater reads, its SHA-256 in the signed manifest; load.tsv is what
# `docker load` does with it.
bundle() {
    local dir="$1" version="$2" sep="" pair name sep2=""
    shift 2
    mkdir -p "$dir/tar"
    printf '[' > "$dir/tar/manifest.json"
    printf '{"manifests": [' > "$dir/tar/index.json"
    printf '{"format": "gateway-release-bundle/1", "version": "%s", "arch": "amd64", "images": [' "$version" > "$dir/manifest.json"
    for pair in "$@"; do
        name="${pair%%=*}"
        printf '%s{"Config": "blobs/sha256/%s", "RepoTags": ["localhost/%s:%s", "localhost/%s:latest"]}' "$sep" "$(h "${pair#*=}" | cut -c8-)" "$name" "$version" "$name" >> "$dir/tar/manifest.json"
        printf '%s{"digest": "%s", "annotations": {"io.containerd.image.name": "localhost/%s:%s"}}' "$sep2" "$(h "9${pair#*=}")" "$name" "$version" >> "$dir/tar/index.json"
        printf '%s{"name": "%s", "ref": "localhost/%s:%s", "digest": "%s"}' "$sep" "$name" "$name" "$version" "$(h "${pair#*=}")" >> "$dir/manifest.json"
        printf 'localhost/%s:%s %s\nlocalhost/%s:latest %s\n' "$name" "$version" "$(h "${pair#*=}")" "$name" "$(h "${pair#*=}")" >> "$S/load.tsv"
        sep=", " sep2=", "
    done
    printf ']' >> "$dir/tar/manifest.json"
    printf ']}' >> "$dir/tar/index.json"
    printf ']}\n' >> "$dir/manifest.json"
    tar -cf "$dir/images.tar" -C "$dir/tar" manifest.json index.json
    jq --arg h "$(openssl dgst -sha256 -r "$dir/images.tar" | cut -d' ' -f1)" '. + {images_sha256: $h}' \
        "$dir/manifest.json" > "$dir/m.json" && mv "$dir/m.json" "$dir/manifest.json"
    sign "$dir/manifest.json"
}

if case_ bundle; then
    bundle "$TMP/b" 0.7.0 caddy=42
    run check --bundle "$TMP/b"
    expect "check from a bundle, before loading: an update" 'grep -q "caddy: update to 0.7.0" <<< "$OUT"'
    run apply --bundle "$TMP/b"
    expect "applied from the bundle, with no pull" '[ "$RC" = 0 ] && [ "$(job_state caddy .state)" = succeeded ] && ! grep -q "^pull" "$S/calls.log"'
    expect ".env pins CADDY_IMAGE to the loaded image's id" 'grep -qx "CADDY_IMAGE=$(h 42)" "$G/.env" && [ "$(container_id caddy)" = "$(h 42)" ]'
    expect "loading moved no tag the gateway had: localhost/caddy:latest is still the old image" \
        'grep -qx "localhost/caddy:latest $(h 2)" "$S/images.tsv"'
    run check --bundle "$TMP/b"
    expect "check after: current" 'grep -qx "caddy: current (0.7.0)" <<< "$OUT"'
fi

if case_ bundle-unhealthy; then
    bundle "$TMP/b" 0.7.0 caddy=42
    h 42 > "$S/bad.txt"
    run apply --bundle "$TMP/b"
    expect "a bundle image that never turns healthy: rolled back to the image .env named" \
        '[ "$RC" = 1 ] && [ "$(container_id caddy)" = "$(h 2)" ] && env_same'
fi

if case_ bundle-mismatch; then
    bundle "$TMP/b" 0.7.0 caddy=42
    sed -i.x "s/$(h 42)/$(h 43)/" "$TMP/b/manifest.json"
    sign "$TMP/b/manifest.json"
    run apply --bundle "$TMP/b"
    expect "a manifest digest images.tar does not give: refused (load_failed)" '[ "$RC" = 3 ] && grep -q "refused (load_failed)" <<< "$OUT" && env_same'
fi

if case_ bundle-tar-changed; then
    bundle "$TMP/b" 0.7.0 caddy=42
    sed -i.x "s/$(h 942)/$(h 943)/" "$TMP/b/tar/index.json"
    tar -cf "$TMP/b/images.tar" -C "$TMP/b/tar" manifest.json index.json
    run apply --bundle "$TMP/b"
    expect "images.tar changed after signing: refused (bad_signature), nothing loaded" \
        '[ "$RC" = 3 ] && grep -q "refused (bad_signature)" <<< "$OUT" && grep -q "images.tar is not the one" <<< "$OUT" && ! grep -q "^load" "$S/calls.log" && env_same'
    run check --bundle "$TMP/b"
    expect "check refuses it too" '[ "$RC" = 3 ] && grep -q "refused (bad_signature)" <<< "$OUT"'
    bundle "$TMP/b" 0.7.0 caddy=42
    jq 'del(.images_sha256)' "$TMP/b/manifest.json" > "$TMP/m.json" && mv "$TMP/m.json" "$TMP/b/manifest.json"
    sign "$TMP/b/manifest.json"
    run apply --bundle "$TMP/b"
    expect "a signed manifest without images.tar's SHA-256: refused (bad_manifest), nothing loaded" \
        '[ "$RC" = 3 ] && grep -q "refused (bad_manifest)" <<< "$OUT" && ! grep -q "^load" "$S/calls.log" && env_same'
fi

if case_ status; then
    release "$TMP/r.json" 0.7.0 caddy=102
    run apply --manifest "file://$TMP/r.json"
    run status
    expect "status: the newest job, not alive" '[ "$RC" = 0 ] && [ "$(jq -r .state <<< "$OUT")/$(jq -r .alive <<< "$OUT")" = succeeded/false ]'
    run status 20200101T000000Z-caddy
    expect "status of no such job: exit 4" '[ "$RC" = 4 ]'
fi

if case_ signed; then
    release "$TMP/r.json" 0.7.0 caddy=102
    printf ' ' >> "$TMP/r.json" # one byte added after signing
    run apply --manifest "file://$TMP/r.json"
    expect "a manifest changed after signing: refused (bad_signature)" '[ "$RC" = 3 ] && grep -q "refused (bad_signature)" <<< "$OUT"'
    expect "before anything was pulled, recorded or changed" 'env_same && no_change_calls && [ ! -e "$G/updates/history.jsonl" ]'
    run check --manifest "file://$TMP/r.json"
    expect "check refuses it too" '[ "$RC" = 3 ] && grep -q "refused (bad_signature)" <<< "$OUT"'
    release "$TMP/r.json" 0.7.0 caddy=102
    rm "$TMP/r.json.sig"
    run apply --manifest "file://$TMP/r.json"
    expect "no signature at <URL>.sig: refused (unsigned)" '[ "$RC" = 3 ] && grep -q "refused (unsigned)" <<< "$OUT" && env_same && no_change_calls'
    release "$TMP/r.json" 0.7.0 caddy=102
    sign "$TMP/r.json" other
    run apply --manifest "file://$TMP/r.json"
    expect "signed by another key: refused (bad_signature)" '[ "$RC" = 3 ] && grep -q "refused (bad_signature)" <<< "$OUT" && env_same && no_change_calls'
    bundle "$TMP/b" 0.7.0 caddy=42
    rm "$TMP/b/manifest.json.sig"
    run apply --bundle "$TMP/b"
    expect "a bundle with no manifest.json.sig: refused (unsigned), nothing loaded" '[ "$RC" = 3 ] && grep -q "refused (unsigned)" <<< "$OUT" && ! grep -q "^load" "$S/calls.log" && env_same'
    rm "$G/release-key.pub.pem"
    release "$TMP/r.json" 0.7.0 caddy=102
    run apply --manifest "file://$TMP/r.json"
    expect "no trusted key: refused (untrusted), naming update trust" '[ "$RC" = 3 ] && grep -q "refused (untrusted)" <<< "$OUT" && grep -q "update trust" <<< "$OUT" && no_change_calls'
fi

if case_ trust; then
    rm "$G/release-key.pub.pem"
    run trust "$TMP/key.pem"
    expect "a private key is never trusted" '[ "$RC" = 3 ] && [ ! -e "$G/release-key.pub.pem" ]'
    run trust "$TMP/key.pub.pem"
    want="$(openssl pkey -pubin -in "$TMP/key.pub.pem" -outform DER | openssl dgst -sha256 -r | cut -d" " -f1)"
    expect "trust writes the key and prints its fingerprint" '[ "$RC" = 0 ] && grep -q "$want" <<< "$OUT" && cmp -s <(openssl pkey -pubin -in "$G/release-key.pub.pem") <(openssl pkey -pubin -in "$TMP/key.pub.pem")'
    release "$TMP/r.json" 0.7.0 caddy=102
    run check --manifest "file://$TMP/r.json"
    expect "a release signed by it is read" '[ "$RC" = 0 ] && grep -q "caddy: update to 0.7.0" <<< "$OUT"'
    run trust "$TMP/other.pub.pem"
    run check --manifest "file://$TMP/r.json"
    expect "the owner's own key replaces it: the same release is now refused" '[ "$RC" = 3 ] && grep -q "refused (bad_signature)" <<< "$OUT"'
    echo "UPDATE_TRUSTED_KEY=$TMP/key.pub.pem" > "$G/update.conf"
    run check --manifest "file://$TMP/r.json"
    expect "UPDATE_TRUSTED_KEY names another file" '[ "$RC" = 0 ]'
fi

if case_ sign-release; then
    if python3 -c "import cryptography" 2> /dev/null; then
        release "$TMP/r.json" 0.7.0 caddy=102
        rm "$TMP/r.json.sig"
        OUT="$("$DEPLOY/sign-release" "$TMP/r.json" --key "local:$TMP/key.pem" --profile test-key 2>&1)"
        expect "sign-release signs through the signer interface" '[ -s "$TMP/r.json.sig" ] && grep -q "$(openssl pkey -pubin -in "$TMP/key.pub.pem" -outform DER | openssl dgst -sha256 -r | cut -d" " -f1)" <<< "$OUT"'
        expect "openssl verifies it" 'openssl dgst -sha256 -verify "$TMP/key.pub.pem" -signature "$TMP/r.json.sig" "$TMP/r.json" > /dev/null'
        run apply --manifest "file://$TMP/r.json"
        expect "and the updater applies the release" '[ "$RC" = 0 ] && [ "$(job_state caddy .state)" = succeeded ]'
        OUT="$("$DEPLOY/sign-release" "$TMP/r.json" --key "$DEPLOY/../firmware/python/tests/vectors/gbl/test-key.pem" --profile production 2>&1)"
        prc=$?
        expect "the production profile refuses the committed test key" '[ "$prc" = 1 ] && grep -q "refuses this key" <<< "$OUT"'
    else
        echo "  skip: sign-release needs python3 with cryptography"
    fi
fi

if case_ gateway-status; then
    # curl answers the health probe from $S/health (200 unless it says otherwise); any other
    # call, the updater's fetch of a file:// manifest, goes to the real curl.
    printf '#!/usr/bin/env bash\ncase " $* " in *" -w "*) cat "$STUB_DIR/health" 2> /dev/null || printf 200 ;; *) exec %q "$@" ;; esac\n' "$(command -v curl)" > "$S/bin/curl"
    chmod +x "$S/bin/curl"
    status() { OUT="$(PATH="$S/bin:$PATH" NODESCALE_DIR="$G" ZIGBEE_RULE="$S/zigbee.rules" "$CMD" status 2>&1)"; RC=$?; }
    status
    expect "every service running and healthy, the console answering: exit 0" \
        '[ "$RC" = 0 ] && grep -Eq "^gateway-server +gateway-server +running +healthy" <<< "$OUT" && grep -q "/api/health through caddy: 200" <<< "$OUT"'
    expect "no Zigbee coordinator rule: no warning, nothing said of one" '! grep -q warning <<< "$OUT" && ! grep -q zigbee2mqtt <<< "$OUT"'
    expect "no radio command pending: nothing said of one" '! grep -q "^radio:" <<< "$OUT"'
    mkdir -p "$G/radio-busy"; : > "$G/radio-busy/subghz"
    status
    expect "a busy file left with no radio-stopped: exit 1, and radio restore named" \
        '[ "$RC" = 1 ] && grep -q "^radio: .*services wait to start: run nodescale-gateway radio restore" <<< "$OUT"'
    printf 'radio subghz\n' > "$G/radio-stopped"
    status
    expect "radio-stopped left: exit 1, and radio restore named" \
        '[ "$RC" = 1 ] && grep -q "^radio: .*cut short and left services stopped: run nodescale-gateway radio restore" <<< "$OUT"'
    rm -rf "$G/radio-busy" "$G/radio-stopped"
    printf 'ACTION=="add", SUBSYSTEM=="tty", KERNEL=="ttyACM0", TAG+="systemd"\n' > "$S/zigbee.rules"
    status
    expect "a coordinator rule for ZIGBEE_SERIAL_PORT's default port: no warning" '[ "$RC" = 0 ] && ! grep -q warning <<< "$OUT"'
    printf 'ACTION=="add", SUBSYSTEM=="tty", KERNEL=="ttyUSB0", TAG+="systemd"\n' > "$S/zigbee.rules"
    status
    expect "a coordinator rule for another port than ZIGBEE_SERIAL_PORT: a warning saying what to run, the exit as before" \
        '[ "$RC" = 0 ] && grep -q "warning: $S/zigbee.rules starts zigbee2mqtt when /dev/ttyUSB0 appears, but ZIGBEE_SERIAL_PORT is /dev/ttyACM0: run install.sh --radio zigbee again" <<< "$OUT"'
    rm "$S/zigbee.rules"
    expect "it names the trusted key's fingerprint, and no update yet" \
        'grep -qxF "release keys: $(openssl pkey -pubin -in "$TMP/key.pub.pem" -outform DER | openssl dgst -sha256 -r | cut -d" " -f1) (owner key)" <<< "$OUT" && grep -q "last update: none" <<< "$OUT"'
    release "$TMP/r.json" 0.7.0 caddy=102
    run apply --manifest "file://$TMP/r.json" --service caddy
    status
    expect "after an update, its job and state" 'grep -Eq "last update: [0-9TZ]+-caddy: succeeded" <<< "$OUT"'
    jq '.State.Health.Status = "unhealthy"' "$S/containers/caddy.json" > "$S/c.json" && mv "$S/c.json" "$S/containers/caddy.json"
    status
    expect "an unhealthy service: exit 1" '[ "$RC" = 1 ] && grep -Eq "^caddy +caddy +running +unhealthy" <<< "$OUT"'
    rm "$S/containers/caddy.json"
    status
    expect "a missing container: exit 1" '[ "$RC" = 1 ] && grep -Eq "^caddy +caddy +missing" <<< "$OUT"'
    jq '.State.Health.Status = "healthy"' "$S/containers/gateway-server.json" > /dev/null
    echo 000 > "$S/health"
    status
    expect "a console that does not answer: exit 1, said so" '[ "$RC" = 1 ] && grep -q "no answer (000)" <<< "$OUT"'
    expect "without tftpd-hpa in the compose files, no TFTP line" '! grep -q "^tftp:" <<< "$OUT"'
    # The radio profile runs tftpd-hpa. nft answers from $S/nft: nothing there lists the rule,
    # "none" is no such table, "denied" is a user who is not root.
    cat > "$S/bin/nft" << 'NFT'
#!/usr/bin/env bash
case "$(cat "$STUB_DIR/nft" 2> /dev/null)" in
  none) echo "Error: No such file or directory" >&2; exit 1 ;;
  denied) echo "Operation not permitted" >&2; exit 1 ;;
  *) echo '        udp dport 69 iifname != { "lo", "tun0", "wpan0" } drop' ;;
esac
NFT
    chmod +x "$S/bin/nft"
    cp "$G/.env" "$TMP/env.before-radio"; echo COMPOSE_PROFILES=radio >> "$G/.env"
    export TFTP_RULE_MARKER="$TMP/tftp-rule-loaded"
    status
    expect "the rule loaded but no marker (the unit stopped): exit 1, a new tftpd-hpa will not start, said so" \
        '[ "$RC" = 1 ] && grep -qF "tftp:     the rule is loaded but its marker is missing, so a new tftpd-hpa will not start (systemctl restart nodescale-tftp-mesh-only)" <<< "$OUT"'
    : > "$TFTP_RULE_MARKER"
    status
    expect "tftpd-hpa running behind the mesh-only rule: said so" 'grep -qx "tftp:     from the mesh only" <<< "$OUT"'
    echo none > "$S/nft"
    status
    expect "tftpd-hpa running without the rule: exit 1, TFTP open, and how to load it" \
        '[ "$RC" = 1 ] && grep -qF "tftp:     NOT mesh-only: the rule is not loaded, so a running tftpd-hpa answers on every interface and a new one will not start (systemctl restart nodescale-tftp-mesh-only)" <<< "$OUT"'
    echo denied > "$S/nft"
    status
    expect "not root: the rule's state unknown, said so" 'grep -qx "tftp:     unknown: reading the firewall needs root" <<< "$OUT"'
    rm -f "$S/nft" "$TFTP_RULE_MARKER"; unset TFTP_RULE_MARKER; cp "$TMP/env.before-radio" "$G/.env"
    rm "$G/release-key.pub.pem"
    status
    expect "no key: every update is refused, it says" 'grep -qx "release keys: none (every update is refused)" <<< "$OUT"'
    ks_tree "$G/trust" 2 --release p1 p2 --root r1 r2 r3; echo 4 > "$G/trust/version"
    status
    expect "a project trust set: its release keys, and its version" \
        'grep -qx "release keys: $(ks_fp p1) $(ks_fp p2) (project trust set, version 4)" <<< "$OUT" || grep -qx "release keys: $(ks_fp p2) $(ks_fp p1) (project trust set, version 4)" <<< "$OUT"'
    : > "$S/calls.log"
    PATH="$S/bin:$PATH" NODESCALE_DIR="$G" "$CMD" logs > /dev/null 2>&1
    PATH="$S/bin:$PATH" NODESCALE_DIR="$G" "$CMD" logs gateway-server --tail 50 --since 1h -f > /dev/null 2>&1
    expect "logs: every service's last 200 lines, or the ones named, with --tail, --since and --follow passed on" \
        'grep -Eq "compose .* logs --tail=200\$" "$S/calls.log" && grep -Eq "compose .* logs gateway-server --tail 50 --since 1h --follow\$" "$S/calls.log"'
    PATH="$S/bin:$PATH" NODESCALE_DIR="$G" "$CMD" logs --bogus > /dev/null 2>&1
    rc=$?
    expect "an unknown option is a usage error" '[ "$rc" = 2 ]'
    : > "$S/calls.log"
    OUT="$(PATH="$S/bin:$PATH" NODESCALE_DIR="$G" "$CMD" setup-code 2>&1)"; rc=$?
    PATH="$S/bin:$PATH" NODESCALE_DIR="$G" "$CMD" setup-code status > /dev/null 2>&1
    expect "setup-code: a new code from gw-setup-code in the gateway-server container, or its status" \
        '[ "$rc" = 0 ] && [ "$OUT" = ABCD-EFGH-JKMN ] &&
         grep -Eq "compose .* exec -T gateway-server gw-setup-code new\$" "$S/calls.log" &&
         grep -Eq "compose .* exec -T gateway-server gw-setup-code status\$" "$S/calls.log"'
    PATH="$S/bin:$PATH" NODESCALE_DIR="$G" "$CMD" setup-code claim > /dev/null 2>&1
    rc=$?
    expect "setup-code with anything else is a usage error" '[ "$rc" = 2 ]'
fi

if case_ project-any-key; then
    project --release p1 p2 p3 --root r1 r2 r3
    release "$TMP/r.json" 0.7.0 caddy=102
    psign "$TMP/r.json" p3
    run apply --manifest "file://$TMP/r.json" --service caddy
    expect "any trusted release key: signed by the third of three, applied" '[ "$RC" = 0 ] && [ "$(job_state caddy .state)" = succeeded ]'
    expect "the log names the key that verified" 'grep -q "signed by the trusted key $(ks_fp p3)" <<< "$OUT"'
    psign "$TMP/r.json" p1
    run check --manifest "file://$TMP/r.json"
    expect "and by the first: read" '[ "$RC" = 0 ] && grep -q "signed by the trusted key $(ks_fp p1)" <<< "$OUT"'
    sign "$TMP/r.json" other
    run check --manifest "file://$TMP/r.json"
    expect "by a key not in the set: refused (bad_signature), naming the keys tried" \
        '[ "$RC" = 3 ] && grep -q "refused (bad_signature)" <<< "$OUT" && grep -q "$(ks_fp p2)" <<< "$OUT"'
    echo "$(ks_fp p3) leaked" >> "$G/trust/refused.txt"
    psign "$TMP/r.json" p3
    run check --manifest "file://$TMP/r.json"
    expect "a release key on the refused list is not trusted" '[ "$RC" = 3 ] && grep -q "refused (bad_signature)" <<< "$OUT"'
    run trust "$TMP/ks/p3.pub.pem"
    expect "update trust refuses a key on the refused list" '[ "$RC" = 3 ] && grep -q "refused (refused_key)" <<< "$OUT" && [ ! -e "$G/release-key.pub.pem" ]'
    openssl ec -pubin -in "$TMP/ks/p3.pub.pem" -pubout -conv_form compressed -out "$TMP/p3c.pub.pem" 2> /dev/null
    run trust "$TMP/p3c.pub.pem"
    expect "the same refused key written compressed (another fingerprint to OpenSSL): refused all the same" \
        '[ "$RC" = 3 ] && grep -q "refused (invalid_input)" <<< "$OUT" && grep -q "not an uncompressed ECDSA P-256 public key" <<< "$OUT" && [ ! -e "$G/release-key.pub.pem" ]'
    project --release p1 p2 p3 --root r1 r2 r3
    echo "$(ks_fp p3 | tr a-f A-F) leaked, in capitals" >> "$G/trust/refused.txt"
    run check --manifest "file://$TMP/r.json"
    expect "a refused fingerprint in capitals refuses its key in the check" '[ "$RC" = 3 ] && grep -q "refused (bad_signature)" <<< "$OUT"'
    run trust "$TMP/ks/p3.pub.pem"
    expect "and in update trust" '[ "$RC" = 3 ] && grep -q "refused (refused_key)" <<< "$OUT" && [ ! -e "$G/release-key.pub.pem" ]'
fi

if case_ test-signer-refused; then
    # The refused list this tree ships, as install.sh copies it into the trust set: the test
    # signer's key, which signs test-key node images only, is never trusted for a release.
    project --release p1 p2 --root r1 r2 r3
    cp "$DEPLOY/keys/refused.txt" "$G/trust/refused.txt"
    run trust "$DEPLOY/../firmware/python/tests/vectors/test-signer.pub.pem"
    expect "update trust refuses the test signer's key" '[ "$RC" = 3 ] && grep -q "refused (refused_key)" <<< "$OUT" && [ ! -e "$G/release-key.pub.pem" ]'
fi

if case_ compressed-keys; then
    # OpenSSL keeps a compressed point compressed, so a key written so has a second fingerprint:
    # no compressed key is ever trusted, wherever it is read.
    openssl ec -pubin -in "$TMP/key.pub.pem" -pubout -conv_form compressed -out "$TMP/keyc.pub.pem" 2> /dev/null
    rm "$G/release-key.pub.pem"
    run trust "$TMP/keyc.pub.pem"
    expect "update trust of a compressed key: refused (invalid_input), nothing written" \
        '[ "$RC" = 3 ] && grep -q "refused (invalid_input)" <<< "$OUT" && grep -q "not an uncompressed ECDSA P-256 public key" <<< "$OUT" && [ ! -e "$G/release-key.pub.pem" ]'
    release "$TMP/r.json" 0.7.0 caddy=102
    cp "$TMP/keyc.pub.pem" "$G/release-key.pub.pem"
    run check --manifest "file://$TMP/r.json"
    expect "an owner key on disk written compressed: refused (untrusted)" \
        '[ "$RC" = 3 ] && grep -q "refused (untrusted)" <<< "$OUT" && grep -q "not an uncompressed" <<< "$OUT"'
    run keys
    expect "and update keys says it trusts none" 'grep -q "^release key: none: .* is not an uncompressed" <<< "$OUT"'
    project --root r1 r2 r3
    openssl ec -pubin -in "$TMP/ks/p1.pub.pem" -pubout -conv_form compressed -out "$G/trust/release/p1c.pub.pem" 2> /dev/null
    psign "$TMP/r.json" p1
    run check --manifest "file://$TMP/r.json"
    expect "a compressed key in the trust set's release/: not trusted, so no release key (untrusted)" \
        '[ "$RC" = 3 ] && grep -q "refused (untrusted)" <<< "$OUT" && grep -q "has no release key" <<< "$OUT"'
fi

if case_ project-no-key; then
    project --root r1 r2 r3
    release "$TMP/r.json" 0.7.0 caddy=102
    psign "$TMP/r.json" p1
    run apply --manifest "file://$TMP/r.json"
    expect "a trust set with no release key: refused (untrusted), fail closed" \
        '[ "$RC" = 3 ] && grep -q "refused (untrusted)" <<< "$OUT" && grep -q "has no release key" <<< "$OUT" && env_same && no_change_calls'
    run keys
    expect "update keys: the project trust set, version 0, threshold 2, no release key, 3 root keys" \
        '[ "$RC" = 0 ] && grep -q "^mode: project trust set" <<< "$OUT" && grep -qx "version: 0" <<< "$OUT" && grep -qx "threshold: 2" <<< "$OUT" &&
         grep -qx "release key: none (every update is refused)" <<< "$OUT" && [ "$(grep -c "^root key: " <<< "$OUT")" = 3 ]'
    run keys --manifest "http://example.invalid/r.json"
    expect "update keys --manifest http://: refused" '[ "$RC" = 3 ] && grep -q "must be https:// or file://" <<< "$OUT"'
    run keys --bogus
    expect "update keys --bogus: a usage error" '[ "$RC" = 2 ]'
fi

if case_ owner-key-wins; then
    project --release p1 --root r1 r2 r3
    cp "$TMP/key.pub.pem" "$G/release-key.pub.pem"
    release "$TMP/r.json" 0.7.0 caddy=102
    mkdir -p "$TMP/release-keys"
    ks_statement "$TMP/release-keys/1.json" 1 2 --release p2 --root r1 r2 r3; ks_sign "$TMP/release-keys/1.json" r1 r2
    psign "$TMP/r.json" p1
    before="$(tsnap)"
    run check --manifest "file://$TMP/r.json"
    expect "an owner key is the only key: a release signed by a project key is refused" '[ "$RC" = 3 ] && grep -q "refused (bad_signature)" <<< "$OUT"'
    expect "statements beside it are not applied, and it says so once" \
        '[ "$(tsnap)" = "$before" ] && [ "$(grep -c "owner key is trusted" <<< "$OUT")" = 1 ]'
    sign "$TMP/r.json"
    run check --manifest "file://$TMP/r.json"
    expect "signed by the owner key: read" '[ "$RC" = 0 ] && grep -q "caddy: update to 0.7.0" <<< "$OUT"'
    run keys
    expect "update keys says owner key" 'grep -q "^mode: owner key" <<< "$OUT"'
    rm -rf "$TMP/release-keys"
fi

if case_ statements-bundle; then
    project --root r1 r2 r3
    bundle "$TMP/b" 0.7.0 caddy=42
    psign "$TMP/b/manifest.json" p1
    mkdir -p "$TMP/b/release-keys"
    ks_statement "$TMP/b/release-keys/1.json" 1 2 --release p1 --root r1 r2 r3 --note "the first project key"
    ks_sign "$TMP/b/release-keys/1.json" r1 r3
    run apply --bundle "$TMP/b"
    expect "a bundle whose release-keys/ adds the key that signed it: the statement first, then applied" \
        '[ "$RC" = 0 ] && [ "$(job_state caddy .state)" = succeeded ] && [ "$(cat "$G/trust/version")" = 1 ] && grep -q "key statement 1: valid: the first project key" <<< "$OUT"'
    expect "the trust set: 0644 files in 0755 folders, the key named by its fingerprint, no leftovers" \
        '[ -f "$G/trust/release/$(ks_fp p1).pub.pem" ] && [ "$(mode "$G/trust/release")" = 755 ] && [ "$(mode "$G/trust/version")" = 644 ] &&
         [ -z "$(ls -d "$G"/trust.* 2> /dev/null)" ]'
    run check --bundle "$TMP/b"
    expect "again: nothing more to apply, current" '[ "$RC" = 0 ] && [ "$(cat "$G/trust/version")" = 1 ] && grep -qx "caddy: current (0.7.0)" <<< "$OUT"'
fi

if case_ statements-manifest; then
    project --release p1 --root r1 r2 r3
    mkdir -p "$TMP/pub/release-keys"
    release "$TMP/pub/r.json" 0.7.0 caddy=102
    psign "$TMP/pub/r.json" p2
    K="$TMP/pub/release-keys"
    ks_statement "$K/1.json" 1 2 --release p1 p2 --root r1 r2 r3; ks_sign "$K/1.json" r1 r2
    ks_statement "$K/2.json" 2 2 --release p2 --root r1 r2 r3 --refused "$(ks_fp p1)"; ks_sign "$K/2.json" r2 r3
    run check --manifest "file://$TMP/pub/r.json"
    expect "a chain of 2 beside the manifest's URL, applied before the check: p2 signs, version 2" \
        '[ "$RC" = 0 ] && grep -q "caddy: update to 0.7.0" <<< "$OUT" && [ "$(cat "$G/trust/version")" = 2 ] && grep -q "signed by the trusted key $(ks_fp p2)" <<< "$OUT"'
    expect "p1 is gone and refused" '[ ! -e "$G/trust/release/$(ks_fp p1).pub.pem" ] && grep -q "$(ks_fp p1)" "$G/trust/refused.txt"'
    run keys --manifest "file://$TMP/pub/r.json"
    expect "update keys --manifest: nothing more, exit 0" '[ "$RC" = 0 ] && grep -q "version 2, no key statement to apply" <<< "$OUT"'
fi

if case_ statements-refused; then
    # Each kind of statement that is not valid, beside a bundle the held key signed: refused
    # before anything is read from the manifest, the trust set and the gateway as they were.
    project --release p1 --root r1 r2 r3
    before="$(tsnap)"
    refused_statement() { # refused_statement <label> <statement version> <signers> [ks_statement's key arguments]: 1.json
        local label="$1" v="$2" signers="$3"
        shift 3
        bundle "$TMP/b" 0.7.0 caddy=42
        psign "$TMP/b/manifest.json" p1
        rm -rf "$TMP/b/release-keys"; mkdir -p "$TMP/b/release-keys"
        ks_statement "$TMP/b/release-keys/1.json" "$v" 2 "$@"
        # shellcheck disable=SC2086
        ks_sign "$TMP/b/release-keys/1.json" $signers
        run apply --bundle "$TMP/b"
        expect "$label: refused (bad_key_statement), nothing loaded, the trust set as it was" \
            '[ "$RC" = 3 ] && grep -q "refused (bad_key_statement)" <<< "$OUT" && [ "$(tsnap)" = "$before" ] && ! grep -q "^load" "$S/calls.log" && env_same'
    }
    refused_statement "a wrong version (2 in 1.json)" 2 "r1 r2" --release p2 --root r1 r2 r3
    refused_statement "signed by 1 of 3 roots" 1 "r1" --release p2 --root r1 r2 r3
    refused_statement "signed by 1 root and an unknown key" 1 "r1 r4" --release p2 --root r1 r2 r3
    refused_statement "new roots signed by the old ones only" 1 "r1 r2" --release p2 --root r4 r5 r6
    refused_statement "a refused key in the statement" 1 "r1 r2" --release p2 p3 --root r1 r2 r3 --refused "$(ks_fp p3)"
    bundle "$TMP/b" 0.7.0 caddy=42; psign "$TMP/b/manifest.json" p1
    rm -rf "$TMP/b/release-keys"; mkdir -p "$TMP/b/release-keys"
    ks_statement "$TMP/b/release-keys/1.json" 1 2 --release p2 --root r1 r2 r3
    jq --rawfile k "$TMP/ks/p2.pem" '.release_keys = [$k]' "$TMP/b/release-keys/1.json" > "$TMP/x.json" && mv "$TMP/x.json" "$TMP/b/release-keys/1.json"
    ks_sign "$TMP/b/release-keys/1.json" r1 r2
    run check --bundle "$TMP/b"
    expect "a private key in a statement: refused" '[ "$RC" = 3 ] && grep -q "holds a private key" <<< "$OUT" && [ "$(tsnap)" = "$before" ]'
    rm -rf "$TMP/b/release-keys"; mkdir -p "$TMP/b/release-keys"
    ks_statement "$TMP/b/release-keys/2.json" 2 2 --release p2 --root r1 r2 r3; ks_sign "$TMP/b/release-keys/2.json" r1 r2
    run check --bundle "$TMP/b"
    expect "a skipped version (2.json, no 1.json): the chain ends at 1, nothing applied, the release read" \
        '[ "$RC" = 0 ] && [ "$(tsnap)" = "$before" ] && grep -q "caddy: update to 0.7.0" <<< "$OUT"'
    ks_statement "$TMP/b/release-keys/1.json" 1 2 --release p1 p2 --root r1 r2 r3; ks_sign "$TMP/b/release-keys/1.json" r1 r2
    : > "$TMP/b/release-keys/2.json.sigs"; ks_sign "$TMP/b/release-keys/2.json" r1
    run check --bundle "$TMP/b"
    expect "all or nothing: 1 valid and 2 not, refused, and 1 is not applied" \
        '[ "$RC" = 3 ] && grep -q "key statement 2.json" <<< "$OUT" && [ "$(tsnap)" = "$before" ] && [ -z "$(ls -d "$G"/trust.* 2> /dev/null)" ]'
fi

if [[ units =~ $ONLY ]]; then
    n=$((n + 1))
    echo "== units"
    U="$DEPLOY/host/systemd"
    expect "the timer is daily and catches up a missed day" \
        'grep -qx "OnCalendar=daily" "$U/nodescale-update.timer" && grep -qx "Persistent=true" "$U/nodescale-update.timer"'
    expect "the timer's service runs scheduled, after any recovery" \
        'grep -qx "ExecStart=/usr/local/bin/nodescale-gateway update scheduled" "$U/nodescale-update.service" && grep -q "^After=.*nodescale-update-recover.service" "$U/nodescale-update.service"'
    expect "the timer's service is never started at boot by itself" '! grep -q "^\[Install\]" "$U/nodescale-update.service"'
    expect "recover runs at boot" \
        'grep -qx "ExecStart=/usr/local/bin/nodescale-gateway update recover" "$U/nodescale-update-recover.service" && grep -qx "WantedBy=multi-user.target" "$U/nodescale-update-recover.service"'
    expect "update.conf.example: no URL, and apply off" \
        'grep -qx "UPDATE_MANIFEST_URL=" "$DEPLOY/host/update.conf.example" && grep -qx "UPDATE_AUTO_APPLY=false" "$DEPLOY/host/update.conf.example"'
fi

echo "test_update: $n case(s), $fails failed"
[ "$fails" -eq 0 ]
