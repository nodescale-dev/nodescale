#!/usr/bin/env bash
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

#
# secure_build.test.sh: secure_build.sh against a fake build.sh, in seconds.
#
# A copy of secure_build.sh runs in a temporary firmware folder whose build.sh
# writes a fake image: with the marker the profile asks for, with another
# profile's marker, or with none (a dev image). Only the first may pass. A
# fake sign.py records how it is called: an application is signed with the
# key given, a bootloader is not, and a missing key fails before any build.
#
# Runs on bash 3.2 (macOS's /bin/bash).
set -uo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
fails=0

fw="$tmp/firmware"
mkdir -p "$fw/tools" "$fw/demo_app/demo_app_cmake" "$fw/demo_boot_app/demo_boot_app_cmake" "$fw/python/tools"
cp "$here/secure_build.sh" "$here/bootloader_caps.py" "$fw/tools/"
# Its `fingerprint` calls a key denylisted when the key file says so, as sign.py does for a
# key on signing-denylist.txt.
printf '%s\n' 'import sys' \
    'print(" ".join(sys.argv[1:]), file=open(__file__.replace("sign.py", "sign-args"), "a"))' \
    'if sys.argv[1] == "fingerprint" and "denylisted" in open(sys.argv[2]).read(): print("0123  denylisted: a test key")' \
    > "$fw/python/tools/sign.py"
# secure_build.sh runs sign.py under python3 when it has the cryptography package, and through
# `uv run --with-requirements python/tools/requirements.txt` when it does not. The fake signer
# needs no package, so its list is empty: the test passes on either kind of host.
printf '# the fake sign.py needs no package\n' > "$fw/python/tools/requirements.txt"
key="$tmp/dev.pem"
printf 'a key' > "$key"
export NODESCALE_SIGNING_KEY="$key" SIGN_PY="$fw/python/tools/sign.py" CHECK_CREDS_PY="$here/check_no_default_creds.py"
# The Wi-SUN demo chain the scan refuses comes from the SDK, which a host test may not have:
# a stand-in block (any 32 bytes, as one PEM certificate) joins it (tools/wisun_credentials.py).
demo_der="$tmp/demo.der"
printf 'stand-in demo chain block 0123\x00\x01' > "$demo_der"
{ echo "-----BEGIN CERTIFICATE-----"; base64 < "$demo_der"; echo "-----END CERTIFICATE-----"; } > "$tmp/demo.pem"
export NODESCALE_WISUN_DEMO_CHAIN="$tmp/demo.pem" DEMO_DER="$demo_der"
# MODE: marker (the profile asked for), other (the other profile's), none,
# dirty (the marker, and the framework's default Thread key's bytes), product
# (the marker, and the bytes of a product's key, which the generated
# coproc_link_thread_key.h in the build folder names, as cmake/thread_key.cmake writes it).
cat > "$fw/build.sh" <<'EOF'
#!/usr/bin/env bash
echo "$*" > "$(dirname "$0")/args"
echo "${NODESCALE_SIGNING_KEY_HEADER:-}" > "$(dirname "$0")/header"
out="$(dirname "$0")/$1/$1_cmake/build/release"
mkdir -p "$out"
case "$MODE" in
    marker) m="NODESCALE-SECURE-PROFILE:${NODESCALE_SECURE_BUILD}" ;;
    other)  m="NODESCALE-SECURE-PROFILE:test-key" ;;
    none)   m="" ;;
    dirty|product|wisun) m="NODESCALE-SECURE-PROFILE:${NODESCALE_SECURE_BUILD}" ;;
esac
printf '\x00\x01image%s\x00\x02' "$m" > "$out/$1.bin"
[[ "$MODE" != wisun ]] || cat "$DEMO_DER" >> "$out/$1.bin"
[[ "$MODE" != dirty ]] || printf '\x6b\xa0\x78\x5e\xfb\xf6\xc9\xa9\x15\x6e\x2d\x15\x3b\xa2\xfa\xab' >> "$out/$1.bin"
if [[ "$MODE" == product ]]; then
    mkdir -p "$out/../nodescale_thread_key"
    printf '#define COPROC_LINK_THREAD_DEFAULT_KEY \\\n  { 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f }\n' \
        > "$out/../nodescale_thread_key/coproc_link_thread_key.h"
    printf '0123456789:;<=>?' >> "$out/$1.bin"
else
    rm -rf "$out/../nodescale_thread_key"
fi
printf 'S0030000FC\n' > "$out/$1.s37"
EOF
chmod +x "$fw/build.sh"

expect() { # <want-exit> <name> <command...>
    local want="$1" name="$2"; shift 2
    local out got
    out=$("$@" 2>&1); got=$?
    if [[ "$got" -eq "$want" ]]; then
        echo "  ok: $name"
    else
        echo "  FAIL: $name (exit $got, want $want): $out"
        fails=$((fails + 1))
    fi
}

echo "secure_build:"
expect 0 "an image with the asked profile's marker passes" \
    env MODE=marker "$fw/tools/secure_build.sh" demo_app --profile production
if [[ "$(cat "$fw/args")" == "demo_app --clean --release" ]]; then
    echo "  ok: build.sh is called clean and release"
else
    echo "  FAIL: build.sh was called with '$(cat "$fw/args")'"
    fails=$((fails + 1))
fi
rel="$fw/demo_app/demo_app_cmake/build/release"
hdr="$(cat "$fw/header")"
want="pubkey --key $key --profile production --out $hdr
sign $rel/demo_app.s37 --key $key --profile production --out $rel/demo_app-production.gbl"
if [[ "$(cat "$fw/python/tools/sign-args" 2>/dev/null)" == "$want" ]]; then
    echo "  ok: the signer's public key is written for the build, and the application is signed beside its image"
else
    echo "  FAIL: sign.py was called with '$(cat "$fw/python/tools/sign-args" 2>/dev/null)'"
    fails=$((fails + 1))
fi
case "$hdr" in
    */nodescale_signing_key.h) echo "  ok: build.sh is given the key header in NODESCALE_SIGNING_KEY_HEADER" ;;
    *) echo "  FAIL: build.sh was given NODESCALE_SIGNING_KEY_HEADER='$hdr'"; fails=$((fails + 1)) ;;
esac
rm -f "$fw/python/tools/sign-args" "$fw/args" "$fw/header"
expect 1 "a missing signing key fails" \
    env MODE=marker "$fw/tools/secure_build.sh" demo_app --profile test-key --key "$tmp/none.pem"
if [[ -e "$fw/args" ]]; then
    echo "  FAIL: build.sh ran with no signing key"
    fails=$((fails + 1))
else
    echo "  ok: nothing is built without a signing key"
fi
# A bootloader: its fake image carries the marker and a table enforcing both.
python3 -c 'import struct, sys; open(sys.argv[1], "wb").write(b"\0" * 64 + struct.pack("<7I", 0x5ECDB007, 2, 0x02000000, 0x6000, 0x08006000, 0x081E0000, 0x00010475) + b"NODESCALE-SECURE-PROFILE:test-key")' "$tmp/boot.bin"
boot_out="$fw/demo_boot_app/demo_boot_app_cmake/build/release"
printf '%s\n' '#!/usr/bin/env bash' "mkdir -p \"$boot_out\"" "cp \"$tmp/boot.bin\" \"$boot_out/demo_boot_app.bin\"" \
    > "$tmp/boot-build.sh"
chmod +x "$tmp/boot-build.sh"
expect 0 "a bootloader needs no signing key" \
    env BUILD_SH="$tmp/boot-build.sh" NODESCALE_SIGNING_KEY="$tmp/none.pem" \
    "$fw/tools/secure_build.sh" demo_boot_app --profile test-key
if [[ -e "$fw/python/tools/sign-args" ]]; then
    echo "  FAIL: a bootloader was signed"
    fails=$((fails + 1))
else
    echo "  ok: a bootloader is not signed"
fi
# --no-sign: built for a public key, with no signer anywhere (the key named does not exist).
printf 'a public key' > "$tmp/signer.pub.pem"
expect 0 "--no-sign builds for a public key and needs no signer" \
    env MODE=marker NODESCALE_SIGNING_KEY="$tmp/none.pem" \
    "$fw/tools/secure_build.sh" demo_app --profile test-key --no-sign --public-key "$tmp/signer.pub.pem"
hdr="$(cat "$fw/header")"
if [[ "$(cat "$fw/python/tools/sign-args" 2>/dev/null)" == "pubkey --public $tmp/signer.pub.pem --out $hdr" ]]; then
    echo "  ok: --no-sign writes the key header from the public key, and signs nothing"
else
    echo "  FAIL: with --no-sign, sign.py was called with '$(cat "$fw/python/tools/sign-args" 2>/dev/null)'"
    fails=$((fails + 1))
fi
rm -f "$fw/python/tools/sign-args" "$fw/args" "$fw/header"
expect 2 "--no-sign needs --public-key" \
    env MODE=marker "$fw/tools/secure_build.sh" demo_app --profile test-key --no-sign
expect 1 "--no-sign with a missing public key fails" \
    env MODE=marker "$fw/tools/secure_build.sh" demo_app --profile test-key --no-sign --public-key "$tmp/none.pub.pem"
if [[ -e "$fw/args" ]]; then
    echo "  FAIL: build.sh ran with no public key"
    fails=$((fails + 1))
fi
printf 'a denylisted public key' > "$tmp/denied.pub.pem"
expect 1 "--no-sign in the production profile refuses a denylisted public key" \
    env MODE=marker "$fw/tools/secure_build.sh" demo_app --profile production --no-sign --public-key "$tmp/denied.pub.pem"
if [[ -e "$fw/args" ]]; then
    echo "  FAIL: build.sh ran for a denylisted public key"
    fails=$((fails + 1))
else
    echo "  ok: nothing is built for a denylisted public key"
fi
expect 0 "--no-sign in the test-key profile takes a denylisted public key" \
    env MODE=marker "$fw/tools/secure_build.sh" demo_app --profile test-key --no-sign --public-key "$tmp/denied.pub.pem"
rm -f "$fw/python/tools/sign-args" "$fw/args" "$fw/header"
# The real sign.py and its denylist: the test signer's public key is refused in production, so
# no production image is ever built to trust it, and taken in the test-key profile.
# On a host whose python3 lacks cryptography, secure_build.sh runs it through uv with the
# requirements beside it: the real ones, for these cases.
real_sign="$here/../python/tools/sign.py"
cp "$here/../python/tools/requirements.txt" "$fw/python/tools/requirements.txt"
signer_pub="$here/../python/tests/vectors/test-signer.pub.pem"
out=$(env MODE=marker SIGN_PY="$real_sign" "$fw/tools/secure_build.sh" demo_app --profile production \
    --no-sign --public-key "$signer_pub" 2>&1); got=$?
if [[ "$got" -eq 1 && "$out" == *"production profile refuses this key"* && ! -e "$fw/args" ]]; then
    echo "  ok: the production profile refuses the test signer's public key, before any build"
else
    echo "  FAIL: production with the test signer's public key (exit $got, build ran: $([[ -e "$fw/args" ]] && echo yes || echo no)): $out"
    fails=$((fails + 1))
fi
expect 0 "the test-key profile takes the test signer's public key" \
    env MODE=marker SIGN_PY="$real_sign" "$fw/tools/secure_build.sh" demo_app --profile test-key \
    --no-sign --public-key "$signer_pub"
rm -f "$fw/python/tools/sign-args" "$fw/args" "$fw/header"
# The same for a signer given with --key: the production profile refuses a denylisted signer
# (the committed test key) before anything is built to trust it.
denied_key="$here/../python/tests/vectors/gbl/test-key.pem"
out=$(env MODE=marker SIGN_PY="$real_sign" "$fw/tools/secure_build.sh" demo_app --profile production \
    --key "$denied_key" 2>&1); got=$?
if [[ "$got" -eq 1 && "$out" == *"production profile refuses this key"* && ! -e "$fw/args" ]]; then
    echo "  ok: the production profile refuses a denylisted --key signer, before any build"
else
    echo "  FAIL: production with a denylisted --key signer (exit $got, build ran: $([[ -e "$fw/args" ]] && echo yes || echo no)): $out"
    fails=$((fails + 1))
fi
rm -f "$fw/python/tools/sign-args" "$fw/args" "$fw/header"
printf '# the fake sign.py needs no package\n' > "$fw/python/tools/requirements.txt"
expect 1 "a dev image (no marker) is refused" \
    env MODE=none "$fw/tools/secure_build.sh" demo_app --profile test-key
expect 1 "a secure image holding the default Thread key is refused" \
    env MODE=dirty "$fw/tools/secure_build.sh" demo_app --profile test-key
expect 1 "a secure image holding the product's Thread key from its build is refused" \
    env MODE=product "$fw/tools/secure_build.sh" demo_app --profile test-key
expect 1 "a secure image holding a block of the Wi-SUN demo chain is refused" \
    env MODE=wisun "$fw/tools/secure_build.sh" demo_app --profile test-key
expect 1 "another profile's marker is refused" \
    env MODE=other "$fw/tools/secure_build.sh" demo_app --profile production
printf 'plain dev image' > "$tmp/dev.bin"
expect 1 "--check refuses an image with no marker" \
    "$fw/tools/secure_build.sh" --check "$tmp/dev.bin" --profile test-key
expect 2 "a dev profile is not a secure profile" \
    "$fw/tools/secure_build.sh" demo_app --profile dev

# bootloader_caps.py on a synthetic main bootloader table: magic, layout 2,
# version, size, app start, app end, capabilities.
caps_image() { # <file> <capabilities>
    python3 -c 'import struct, sys; open(sys.argv[1], "wb").write(b"\0" * 64 + struct.pack("<7I", 0x5ECDB007, 2, 0x02000000, 0x6000, 0x08006000, 0x081E0000, int(sys.argv[2], 0)) + b"\0" * 32)' "$1" "$2"
}
caps_image "$tmp/secure.bin" 0x00010475
caps_image "$tmp/plain.bin" 0x00010470
caps_image "$tmp/certs.bin" 0x00010575
echo "bootloader_caps:"
expect 0 "a bootloader enforcing signed upgrade and secure boot matches production" \
    python3 "$here/bootloader_caps.py" "$tmp/secure.bin" --profile production
expect 1 "a bootloader enforcing nothing does not match test-key" \
    python3 "$here/bootloader_caps.py" "$tmp/plain.bin" --profile test-key
expect 0 "a bootloader enforcing nothing matches dev" \
    python3 "$here/bootloader_caps.py" "$tmp/plain.bin" --profile dev
expect 1 "certificate secure boot on does not match test-key" \
    python3 "$here/bootloader_caps.py" "$tmp/certs.bin" --profile test-key
expect 1 "an image with no bootloader table fails" \
    python3 "$here/bootloader_caps.py" "$tmp/dev.bin" --profile dev

[[ "$fails" -eq 0 ]] || { echo "secure_build.test.sh: $fails failed"; exit 1; }
