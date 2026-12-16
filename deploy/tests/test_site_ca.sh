#!/usr/bin/env bash
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# wsbrd/site-ca.sh: a Wi-SUN network's own credentials, and a node's enrolment, with openssl and
# no Docker.
#
#   - A new network gets a site CA and the border router's key and certificate under it, in the
#     Wi-SUN FAN profile (P-256, the FAN usage, a critical hardware module name); the keys are
#     0600 and the CA's folder 0700. No node key is made.
#   - No two runs make the same CA, and nothing it makes is the published example chain.
#   - A network with all three of its own files keeps them; one with only some is refused.
#   - With the CA kept, a new border router certificate chains to the same CA.
#   - --sign-node signs a node's own request in the FAN profile, with the node's EUI-64 as its
#     subject and hardware serial number, and prints `cred put` pieces a node can take (each at
#     most 384 base64 characters, at the offsets that follow on) that rebuild the CA and the
#     certificate exactly, then `cred apply`; it records the certificate in issued.txt with the
#     SHA-256 of the node's public key. The certificate is marked no CA.
#   - It refuses a request that does not verify, a key that is not P-256, a subject that is not an
#     EUI-64, an EUI-64 other than --eui's, input with no request or two, a CA it cannot read or a
#     node cannot take, a CA that once issued the device key every node shared (node/), a CA not
#     marked for per-node enrolment (per-node-only, holding that CA's SHA-256: missing, or
#     another CA's), an EUI-64 it already signed for (unless --force), and a certificate it
#     cannot record; --eui is required; it copies no extension a request asks for. A CA it makes
#     is marked; one it issues under but did not make is not.
#   - --rotate retires the CA, its record, node/ and the border router's files into one 0700
#     folder and makes a new, marked CA and border router certificate; a failure on the way puts
#     the old ones back; it refuses when wsbrd trusts another CA or wsbrd.conf names its own.
#   - nodescale-gateway enrol signs under the installed site CA, and refuses when the border
#     router trusts another, wsbrd.conf names its own credentials, or the CA is not marked;
#     rotate-ca rotates it, refusing as enrol does.
#   - No key is printed.
#
#     bash deploy/tests/test_site_ca.sh
# shellcheck disable=SC2016,SC2034
set -uo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CA_SH="$here/../wsbrd/site-ca.sh"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
fails=0
check() { if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; fails=$((fails + 1)); fi; }
mode() { stat -c '%a' "$1" 2> /dev/null || stat -f '%Lp' "$1"; }
ext() { openssl x509 -in "$1" -noout -ext "$2" 2> /dev/null; }
# der_ext <cert> <extension>: the extension's value as DER hex, after "critical " when it is.
# Read from the DER, not -text: OpenSSL 3.0 prints the FAN usage as a bare OID and the
# hardware module name as "<unsupported>", where later versions print their names.
der_ext() {
  openssl x509 -in "$1" -outform DER | openssl asn1parse -inform DER | awk -v n=":$2" '
    !f && substr($0, length($0) - length(n) + 1) == n { f = 1; next }
    f && /BOOLEAN *:255/ { printf "critical " ; next }
    f && /OCTET STRING/ { sub(/.*HEX DUMP\]:/, ""); print; exit }'
}
# The OIDs, DER-encoded: the FAN usage (1.3.6.1.4.1.45605.1), TLS server and client
# authentication, the hardware module name's type (RFC 4108), the P-256 curve.
FAN=06092B0601040182E42501 TLS_Server=06082B06010505070301 TLS_Client=06082B06010505070302
HMN=06082B06010505070804
# fan_leaf <cert> <Server|Client>: P-256, the FAN usage with that TLS usage, and a critical
# hardware module name.
fan_leaf() {
  local eku san want="TLS_$2"
  openssl x509 -in "$1" -outform DER | openssl asn1parse -inform DER | grep -q ":prime256v1" &&
    eku="$(der_ext "$1" "X509v3 Extended Key Usage")" && san="$(der_ext "$1" "X509v3 Subject Alternative Name")" &&
    [ "${eku#critical }" != "$eku" ] && [[ $eku == *$FAN* ]] && [[ $eku == *${!want}* ]] &&
    [ "${san#critical }" != "$san" ] && [[ $san == *$HMN* ]]
}

# ------------------------------------------------------------------ a network's credentials

C="$TMP/a/config" A="$TMP/a/ca"
mkdir -p "$C"
out="$(bash "$CA_SH" "$C" "$A" 2>&1)"; code=$?
check "a new network: exit 0" '[ "$code" = 0 ]'
check "the border router's certificate chains to the site CA" \
  'openssl verify -CAfile "$C/ca_cert.pem" "$C/br_cert.pem" > /dev/null'
check "the CA wsbrd trusts is the CA's own" 'cmp -s "$C/ca_cert.pem" "$A/ca.pem"'
check "the CA is a CA, and the border router's certificate is not" \
  'ext "$A/ca.pem" basicConstraints | grep -q "CA:TRUE" && ! ext "$C/br_cert.pem" basicConstraints | grep -q "CA:TRUE"'
check "br_cert.pem: P-256, the FAN usage with TLS Server, a critical hardware module name" 'fan_leaf "$C/br_cert.pem" Server'
check "the border router's key matches its certificate" \
  '[ "$(openssl pkey -in "$C/br_key.pem" -pubout)" = "$(openssl x509 -in "$C/br_cert.pem" -noout -pubkey)" ]'
check "no node key or shared node certificate is made, and the CA is marked for per-node enrolment" \
  '[ ! -e "$A/node" ] && [ "$(ls "$A")" = "$(printf "ca.key\nca.pem\nper-node-only")" ]'
check "the keys are 0600, the CA's folder 0700, wsbrd.conf's folder left readable" \
  '[ "$(mode "$C/br_key.pem")" = 600 ] && [ "$(mode "$A/ca.key")" = 600 ] && [ "$(mode "$A")" = 700 ] && [ "$(mode "$C")" != 700 ]'
check "no key is printed, and it says how nodes enrol" '! grep -q "PRIVATE KEY" <<< "$out" && grep -q -- "--sign-node $A" <<< "$out"'

mkdir -p "$TMP/b/config"
bash "$CA_SH" "$TMP/b/config" "$TMP/b/ca" > /dev/null 2>&1
check "two networks get two CAs" '! cmp -s "$A/ca.pem" "$TMP/b/ca/ca.pem"'
names="$(for f in "$C"/*.pem "$A"/*.pem; do openssl x509 -in "$f" -noout -subject -issuer 2> /dev/null; done)"
check "nothing it makes is the example chain's: no Wi-SUN Demo subject or issuer" \
  'grep -q "NodeScale site CA" <<< "$names" && ! grep -q "Wi-SUN Demo" <<< "$names"'

before="$(cat "$C/br_cert.pem")"
out="$(bash "$CA_SH" "$C" "$A" 2>&1)"; code=$?
check "all three present: exit 0, kept unchanged" '[ "$code" = 0 ] && [ "$(cat "$C/br_cert.pem")" = "$before" ] && grep -q "kept" <<< "$out"'

ca="$(cat "$A/ca.pem")"
rm "$C/br_key.pem" "$C/br_cert.pem" "$C/ca_cert.pem"
mv "$A/per-node-only" "$TMP/marker" # as an unmarked CA from before the marker
bash "$CA_SH" "$C" "$A" > /dev/null 2>&1; code=$?
check "with the CA kept: a new border router certificate under the same CA, and no marker written" \
  '[ "$code" = 0 ] && [ "$(cat "$A/ca.pem")" = "$ca" ] && [ "$(cat "$C/br_cert.pem")" != "$before" ] &&
   openssl verify -CAfile "$A/ca.pem" "$C/br_cert.pem" > /dev/null && [ ! -e "$A/per-node-only" ]'
mv "$TMP/marker" "$A/per-node-only"

rm "$C/br_key.pem"
key_before="$(cat "$C/br_cert.pem")"
out="$(bash "$CA_SH" "$C" "$A" 2>&1)"; code=$?
check "only some present: exit 1, saying so, nothing written" \
  '[ "$code" = 1 ] && grep -q "some of br_key.pem" <<< "$out" && [ ! -e "$C/br_key.pem" ] && [ "$(cat "$C/br_cert.pem")" = "$key_before" ]'

out="$(bash "$CA_SH" 2>&1)"; code=$?
check "no arguments: a usage error" '[ "$code" = 2 ] && grep -q "usage" <<< "$out"'

# ------------------------------------------------------------------ a node's enrolment

# node_csr <key> <CN> [openssl genpkey curve]: what a node's `cred csr` prints for its key.
node_csr() {
  [ -e "$1" ] || openssl genpkey -algorithm EC -pkeyopt "ec_paramgen_curve:${3:-P-256}" -out "$1" 2> /dev/null
  printf 'csr %s\n' "$(openssl req -new -key "$1" -subj "/CN=$2" -outform DER 2> /dev/null | openssl base64 -A)"
}
# rebuild <ca|cert> <lines> <out.der>: what a node stages from the `cred put` lines, checking
# that each piece follows on and is at most 384 base64 characters, as the node's console does.
rebuild() {
  local what="$1" off=0 have=0 o b64
  : > "$3"
  while read -r c p w o b64; do
    [ "$c $p $w" = "cred put $what" ] || continue
    [ "$o" = "$have" ] && [ "${#b64}" -le 384 ] || return 1
    printf '%s' "$b64" | openssl base64 -d -A >> "$3" || return 1
    have=$(wc -c < "$3" | tr -d ' ')
  done <<< "$2"
  [ "$have" -gt 0 ]
}

EUI=0011aabbccddeeff
N="$TMP/node"
mkdir -p "$N"
good="$(node_csr "$N/key" "$EUI")"
fpr="$(openssl pkey -in "$N/key" -pubout -outform DER | openssl dgst -sha256 -r | cut -d' ' -f1)"
reply="$(printf 'node> cred csr\r\n%s\r\nnode> ' "$good")"
out="$(bash "$CA_SH" --sign-node "$A" --eui "$EUI" <<< "$reply" 2> "$TMP/err")"; code=$?
err="$(cat "$TMP/err")"
check "a node's request, read from its console output: exit 0, saying whose it signed" \
  '[ "$code" = 0 ] && grep -q "signed $EUI" <<< "$err"'
check "the lines: the CA in pieces, then the certificate in pieces, then cred apply, and nothing else" \
  '[ "$(tail -n 1 <<< "$out")" = "cred apply" ] &&
   [ "$(grep -cv "^cred put \(ca\|cert\) [0-9][0-9]* [A-Za-z0-9+/=]*$" <<< "$out")" = 1 ] &&
   [ "$(grep -n "^cred put ca" <<< "$out" | tail -n 1 | cut -d: -f1)" -lt "$(grep -n "^cred put cert" <<< "$out" | head -n 1 | cut -d: -f1)" ]'
check "every line fits a node's console line (527 characters)" '! awk "length > 527" <<< "$out" | grep -q .'
rebuild ca "$out" "$N/ca.der" && rebuild cert "$out" "$N/cert.der"; code=$?
check "the pieces follow on, at most 384 base64 characters each, and rebuild both" '[ "$code" = 0 ]'
openssl x509 -inform DER -in "$N/cert.der" -out "$N/cert.pem" 2> /dev/null
check "the CA the node gets is the site CA, byte for byte" \
  '[ "$(openssl x509 -in "$A/ca.pem" -outform DER | openssl base64 -A)" = "$(openssl base64 -A -in "$N/ca.der")" ]'
check "the certificate chains to the site CA and is for the node's own key" \
  'openssl verify -CAfile "$A/ca.pem" "$N/cert.pem" > /dev/null &&
   [ "$(openssl pkey -in "$N/key" -pubout)" = "$(openssl x509 -in "$N/cert.pem" -noout -pubkey)" ]'
check "its subject is the EUI-64" '[ "$(openssl x509 -in "$N/cert.pem" -noout -subject -nameopt RFC2253)" = "subject=CN=$EUI" ]'
check "it says it is no CA: a critical basic constraint, CA:FALSE" \
  'ext "$N/cert.pem" basicConstraints | grep -q "critical" && ext "$N/cert.pem" basicConstraints | grep -q "CA:FALSE"'
check "the certificate: P-256, the FAN usage with TLS Client, a critical hardware module name" 'fan_leaf "$N/cert.pem" Client'
check "its hardware serial number is the EUI-64" \
  '[[ "$(der_ext "$N/cert.pem" "X509v3 Subject Alternative Name")" == *0408${EUI^^}* ]]'
serial="$(openssl x509 -in "$N/cert.pem" -noout -serial | sed 's/^serial=//')"
check "issued.txt records it: the date, the EUI-64, the serial number, the SHA-256 of the node's public key; 0600" \
  '[[ "$fpr" =~ ^[0-9a-f]{64}$ ]] && grep -Eq "^[0-9TZ:-]+ $EUI $serial $fpr$" "$A/issued.txt" &&
   [ "$(wc -l < "$A/issued.txt")" = 1 ] && [ "$(mode "$A/issued.txt")" = 600 ]'
check "no key is printed" '! grep -q "PRIVATE KEY" <<< "$out$err"'

# A node the record already holds: refused, unless --force.
out="$(bash "$CA_SH" --sign-node "$A" --eui "$EUI" <<< "$good" 2>&1)"; code=$?
check "an EUI-64 already recorded: refused, saying so, nothing printed or recorded" \
  '[ "$code" = 1 ] && grep -q "$EUI already has a certificate" <<< "$out" && ! grep -q "^cred" <<< "$out" &&
   [ "$(wc -l < "$A/issued.txt")" = 1 ]'
out="$(bash "$CA_SH" --sign-node "$A" --eui "$EUI" --force <<< "$good" 2> /dev/null)"; code=$?
check "with --force: signed, and recorded again" \
  '[ "$code" = 0 ] && [ "$(tail -n 1 <<< "$out")" = "cred apply" ] && [ "$(grep -c " $EUI " "$A/issued.txt")" = 2 ]'

out="$(node_csr "$N/key" "$EUI" | bash "$CA_SH" --sign-node "$A" --eui 0011AABBCCDDEEFF --force 2> /dev/null)"; code=$?
check "--eui matching the request (in either case): signed" '[ "$code" = 0 ] && grep -q "^cred apply$" <<< "$out"'
check "an upper-case EUI-64 subject is signed too" \
  'node_csr "$N/key" 0011AABBCCDDEEFF | bash "$CA_SH" --sign-node "$A" --eui "$EUI" --force > /dev/null 2>&1'
check "console text naming cred csr (the node's own \"cred csr first\") is not a request" \
  'printf "error: no device key (cred csr first)\r\nnode> cred csr\r\n%s\r\n" "$good" |
   bash "$CA_SH" --sign-node "$A" --eui "$EUI" --force 2> /dev/null | grep -q "^cred apply$"'
check "a reply with bare CR line ends: signed" \
  'printf "node> cred csr\r%s\rnode> " "$good" | bash "$CA_SH" --sign-node "$A" --eui "$EUI" --force 2> /dev/null | grep -q "^cred apply$"'
asks="csr $(openssl req -new -key "$N/key" -subj "/CN=$EUI" -addext "basicConstraints = critical, CA:TRUE" \
  -addext "keyUsage = critical, keyCertSign" -outform DER 2> /dev/null | openssl base64 -A)"
out="$(bash "$CA_SH" --sign-node "$A" --eui "$EUI" --force <<< "$asks" 2> /dev/null)"
rebuild cert "$out" "$N/asks.der" && openssl x509 -inform DER -in "$N/asks.der" -out "$N/asks.pem" 2> /dev/null
check "extensions a request asks for are not copied: no CA, no certificate signing" \
  '! ext "$N/asks.pem" basicConstraints | grep -q "CA:TRUE" && ! ext "$N/asks.pem" keyUsage | grep -q "Certificate Sign" &&
   fan_leaf "$N/asks.pem" Client'

# refused <name> <expected stderr> <stdin> [args...]: exit 1, saying why, printing nothing.
refused() {
  local name="$1" want="$2" in="$3" o e c
  shift 3
  o="$(bash "$CA_SH" --sign-node "$@" <<< "$in" 2> "$TMP/err")"; c=$?
  e="$(cat "$TMP/err")"
  check "$name: refused, saying so" '[ "$c" = 1 ] && [ -z "$o" ] && grep -q "$want" <<< "$e"'
}
lines_before="$(wc -l < "$A/issued.txt")"
OTHER=0011aabbccdd0001
other="$(node_csr "$N/other" "$OTHER")"
refused "another node's EUI-64 than --eui" "not 0011aabbccddee00" "$(node_csr "$N/key" "$EUI")" "$A" --eui 0011aabbccddee00
refused "two csr lines, from two nodes" "more than one 'csr' line" "$(printf '%s\r\nnode> \r%s\rnode> ' "$good" "$other")" "$A" --eui "$OTHER"
refused "a subject that is not an EUI-64" "not CN=<EUI-64" "$(node_csr "$N/key" "NodeScale node")" "$A" --eui "$OTHER"
refused "a subject one digit short" "not CN=<EUI-64" "$(node_csr "$N/key" "0011aabbccddeef")" "$A" --eui "$OTHER"
refused "a P-384 key" "not P-256" "$(node_csr "$N/p384" "$OTHER" P-384)" "$A" --eui "$OTHER"
tampered="$(printf '%s' "${other#csr }" | openssl base64 -d -A | xxd -p | tr -d '\n' |
  sed 's/\(..\)$/00/' | xxd -r -p | openssl base64 -A)"
[ "csr $tampered" != "$other" ] || tampered="$(printf '%s' "${other#csr }" | openssl base64 -d -A | xxd -p | tr -d '\n' | sed 's/\(..\)$/01/' | xxd -r -p | openssl base64 -A)"
refused "a request whose signature does not verify" "does not verify" "csr $tampered" "$A" --eui "$OTHER"
refused "no csr line" "no 'csr <base64>' line" "node> cred csr" "$A" --eui "$OTHER"
refused "a csr line that is no request" "not a certificate request" "csr AAAA" "$A" --eui "$OTHER"
refused "no CA in the folder" "no site CA readable" "$other" "$TMP/none" --eui "$OTHER"
check "nothing refused is recorded" '[ "$(wc -l < "$A/issued.txt")" = "$lines_before" ]'

# A CA that once issued the device key every node shared: that key still joins under it.
S="$TMP/shared"
cp -Rp "$A" "$S"
mkdir "$S/node"
refused "a CA folder holding node/ (the shared device key)" "Rotate the CA first" "$other" "$S" --eui "$OTHER"
# A CA not marked for per-node enrolment: node/ deleted, or a CA from before the marker.
U="$TMP/unmarked"
cp -Rp "$A" "$U"
rm "$U/per-node-only"
refused "a CA not marked for per-node enrolment (no node/ either)" "does not mark this CA" "$other" "$U" --eui "$OTHER"
echo "an authority of my own that never issued a shared key" > "$U/per-node-only"
refused "a marker that does not hold the CA's SHA-256" "does not mark this CA" "$other" "$U" --eui "$OTHER"
cp -Rp "$A" "$TMP/swapped"
cp "$TMP/b/ca/ca.pem" "$TMP/swapped/ca.pem"; cp "$TMP/b/ca/ca.key" "$TMP/swapped/ca.key"
refused "another CA put in a marked folder (the marker is the old CA's)" "does not mark this CA" "$other" "$TMP/swapped" --eui "$OTHER"
openssl x509 -in "$U/ca.pem" -outform DER | openssl dgst -sha256 -r | cut -d' ' -f1 > "$U/per-node-only"
check "the owner's own authority, once they mark it with its SHA-256 (the README's command): signed" \
  'bash "$CA_SH" --sign-node "$U" --eui "$OTHER" <<< "$other" 2> /dev/null | grep -q "^cred apply$"'

# A CA a node cannot take: an intermediate (not self-signed), and one over the 1024 bytes a node
# stores.
I="$TMP/inter"
mkdir -p "$I"
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out "$I/ca.key" 2> /dev/null
openssl req -new -key "$I/ca.key" -subj "/CN=intermediate" -out "$I/ca.csr" 2> /dev/null
printf 'basicConstraints = critical, CA:TRUE\nkeyUsage = critical, keyCertSign\n' > "$I/ext"
openssl x509 -req -in "$I/ca.csr" -CA "$A/ca.pem" -CAkey "$A/ca.key" -set_serial 7 -days 1 -extfile "$I/ext" \
  -out "$I/ca.pem" 2> /dev/null
refused "an intermediate CA" "not a self-signed CA" "$other" "$I" --eui "$OTHER"
B="$TMP/big"
mkdir -p "$B"
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out "$B/ca.key" 2> /dev/null
openssl req -x509 -new -key "$B/ca.key" -subj "/CN=big/O=$(printf 'x%.0s' $(seq 1 60))/OU=$(printf 'y%.0s' $(seq 1 60))" \
  -days 1 -addext "basicConstraints = critical, CA:TRUE" -addext "nsComment = $(printf 'z%.0s' $(seq 1 900))" \
  -out "$B/ca.pem" 2> /dev/null
check "(the oversized CA is over 1024 bytes)" '[ "$(openssl x509 -in "$B/ca.pem" -outform DER | wc -c)" -gt 1024 ]'
refused "a CA over 1024 bytes" "larger than the 1024 bytes" "$other" "$B" --eui "$OTHER"
R="$TMP/ro"
cp -Rp "$A" "$R"
chmod 400 "$R/issued.txt"
out="$(bash "$CA_SH" --sign-node "$R" --eui "$OTHER" <<< "$other" 2> /dev/null)"; code=$?
check "a record that cannot be written: exit 1 and nothing printed" '[ "$code" = 1 ] && [ -z "$out" ]'
out="$(bash "$CA_SH" --sign-node "$A" --eui 12345 <<< "$other" 2>&1)"; code=$?
check "--eui that is not 16 hex digits: refused" '[ "$code" = 1 ] && grep -q "16 hex digits" <<< "$out"'
out="$(bash "$CA_SH" --sign-node "$A" <<< "$other" 2>&1)"; code=$?
check "--sign-node with no --eui: a usage error, nothing signed" \
  '[ "$code" = 2 ] && grep -q "usage" <<< "$out" && ! grep -q "^cred" <<< "$out" && [ "$(wc -l < "$A/issued.txt")" = "$lines_before" ]'
out="$(bash "$CA_SH" --sign-node "$A" --force --eui "$OTHER" <<< "$other" 2>&1)"; code=$?
check "--force anywhere but last: a usage error" '[ "$code" = 2 ]'
out="$(bash "$CA_SH" --sign-node 2>&1 < /dev/null)"; code=$?
check "--sign-node with no folder: a usage error" '[ "$code" = 2 ] && grep -q "usage" <<< "$out"'

# ------------------------------------------------------------------ rotating the site CA

X="$TMP/rot"
mkdir -p "$X/config"
bash "$CA_SH" "$X/config" "$X/ca" > /dev/null 2>&1
bash "$CA_SH" --sign-node "$X/ca" --eui "$EUI" <<< "$good" > "$X/lines" 2> /dev/null
rebuild cert "$(cat "$X/lines")" "$X/old.der" && openssl x509 -inform DER -in "$X/old.der" -out "$X/old.pem" 2> /dev/null
mkdir "$X/ca/node" && echo shared > "$X/ca/node/device.pem"
old_ca="$(cat "$X/ca/ca.pem")" old_br="$(cat "$X/config/br_cert.pem")"
out="$(bash "$CA_SH" --rotate "$X/config" "$X/ca" 2>&1)"; code=$?
retired="$(ls -d "$X"/ca.retired-* 2> /dev/null)"
check "--rotate: exit 0, a new CA, and wsbrd's CA is the new one" \
  '[ "$code" = 0 ] && [ "$(cat "$X/ca/ca.pem")" != "$old_ca" ] && cmp -s "$X/config/ca_cert.pem" "$X/ca/ca.pem"'
check "a new border router certificate under the new CA, and not under the old" \
  '[ "$(cat "$X/config/br_cert.pem")" != "$old_br" ] && openssl verify -CAfile "$X/ca/ca.pem" "$X/config/br_cert.pem" > /dev/null &&
   ! printf "%s\n" "$old_ca" | openssl verify -CAfile /dev/stdin "$X/config/br_cert.pem" > /dev/null 2>&1'
check "a node certificate from the old CA does not verify under the new" \
  'printf "%s\n" "$old_ca" | openssl verify -CAfile /dev/stdin "$X/old.pem" > /dev/null &&
   ! openssl verify -CAfile "$X/ca/ca.pem" "$X/old.pem" > /dev/null 2>&1'
check "the old CA, its record, node/ and the border router's old files in one retired folder, 0700" \
  '[ -n "$retired" ] && [ "$(mode "$retired")" = 700 ] && [ "$(cat "$retired/ca.pem")" = "$old_ca" ] &&
   [ -e "$retired/ca.key" ] && [ -e "$retired/issued.txt" ] && [ -e "$retired/node/device.pem" ] &&
   [ "$(cat "$retired/br_cert.pem")" = "$old_br" ] && [ -e "$retired/br_key.pem" ] && [ -e "$retired/ca_cert.pem" ]'
check "the new CA folder: no node/, no record, marked for per-node enrolment, 0700, and the keys 0600" \
  '[ ! -e "$X/ca/node" ] && [ ! -e "$X/ca/issued.txt" ] && [ -f "$X/ca/per-node-only" ] && [ "$(mode "$X/ca")" = 700 ] &&
   [ "$(mode "$X/ca/ca.key")" = 600 ] && [ "$(mode "$X/config/br_key.pem")" = 600 ]'
check "it says where the old CA is, and to restart the border router and enrol every node" \
  'grep -q "$retired" <<< "$out" && grep -q "WARNING: the running border router still trusts the old CA" <<< "$out" &&
   grep -q "enrol every node again" <<< "$out" && ! grep -q "PRIVATE KEY" <<< "$out"'
out="$(bash "$CA_SH" --sign-node "$X/ca" --eui "$EUI" <<< "$good" 2> /dev/null)"; code=$?
rebuild cert "$out" "$X/new.der" && openssl x509 -inform DER -in "$X/new.der" -out "$X/new.pem" 2> /dev/null
check "the node enrols again under the new CA, without --force" \
  '[ "$code" = 0 ] && openssl verify -CAfile "$X/ca/ca.pem" "$X/new.pem" > /dev/null'

# A rotation that cannot make the new CA changes nothing.
F="$TMP/fail"
mkdir -p "$F/config" "$F/bin"
bash "$CA_SH" "$F/config" "$F/ca" > /dev/null 2>&1
real_openssl="$(command -v openssl)"
printf '#!/bin/sh\n[ "$1" = genpkey ] && exit 1\nexec "%s" "$@"\n' "$real_openssl" > "$F/bin/openssl"
chmod +x "$F/bin/openssl"
before="$(cd "$F" && find . -type f -exec cksum {} + | sort)"
out="$(PATH="$F/bin:$PATH" bash "$CA_SH" --rotate "$F/config" "$F/ca" 2>&1)"; code=$?
check "--rotate when a new key cannot be made: exit 1, saying nothing changed, the CA and config as they were" \
  '[ "$code" = 1 ] && grep -q "nothing changed" <<< "$out" && [ -z "$(ls -A "$F" | grep -v "^bin$\|^ca$\|^config$")" ] &&
   [ "$(cd "$F" && find . -type f ! -path "./bin/*" -exec cksum {} + | sort)" = "$(grep -v "./bin/" <<< "$before")" ] &&
   [ -z "$(ls -d "$F"/ca.retired-* 2> /dev/null)" ]'

# One whose old files cannot be moved says where everything is, rather than stopping silently.
M="$TMP/stuck"
mkdir -p "$M/config"
bash "$CA_SH" "$M/config" "$M/ca" > /dev/null 2>&1
before="$(cd "$M" && find . -type f -exec cksum {} + | sort)"
if [ "$(id -u)" != 0 ]; then # root moves files out of a read-only folder
  chmod 500 "$M/config"
  out="$(bash "$CA_SH" --rotate "$M/config" "$M/ca" 2>&1)"; code=$?
  chmod 700 "$M/config"
  check "--rotate when the config folder's files cannot be moved: exit 1, everything put back, and it can run again" \
    '[ "$code" = 1 ] && grep -q "could not move $M/config/br_key.pem.*nothing changed" <<< "$out" &&
     [ "$(cd "$M" && find . -type f -exec cksum {} + | sort)" = "$before" ] && [ -z "$(ls -d "$M"/ca.retired-* 2> /dev/null)" ] &&
     bash "$CA_SH" --rotate "$M/config" "$M/ca" > /dev/null 2>&1'
fi

# A rotation whose last step (installing the new files) fails puts the old CA back, working.
L="$TMP/last"
mkdir -p "$L/config" "$L/bin"
bash "$CA_SH" "$L/config" "$L/ca" > /dev/null 2>&1
real_install="$(command -v install)"
printf '#!/bin/sh\nfor a; do case "$a" in "%s"/config/br_cert.pem) exit 1 ;; esac; done\nexec "%s" "$@"\n' "$L" "$real_install" > "$L/bin/install"
chmod +x "$L/bin/install"
before="$(cd "$L" && find . -type f ! -path "./bin/*" -exec cksum {} + | sort)"
out="$(PATH="$L/bin:$PATH" bash "$CA_SH" --rotate "$L/config" "$L/ca" 2>&1)"; code=$?
check "--rotate when the new files cannot be installed: exit 1, the old CA and border router files back, working" \
  '[ "$code" = 1 ] && grep -q "could not install the new CA.*back in place, nothing changed" <<< "$out" &&
   [ "$(cd "$L" && find . -type f ! -path "./bin/*" -exec cksum {} + | sort)" = "$before" ] &&
   [ -z "$(ls -d "$L"/ca.retired-* "$L"/.site-ca-new.* 2> /dev/null)" ] &&
   openssl verify -CAfile "$L/ca/ca.pem" "$L/config/br_cert.pem" > /dev/null'

# A stop signal while the new CA goes in waits until it is in place, so the gateway always has one.
K="$TMP/sig"
mkdir -p "$K/config" "$K/bin"
bash "$CA_SH" "$K/config" "$K/ca" > /dev/null 2>&1
printf '#!/bin/sh\nfor a; do case "$a" in "%s"/config/br_key.pem) kill -HUP "$PPID"; kill -TERM "$PPID" ;; esac; done\nexec "%s" "$@"\n' "$K" "$real_install" > "$K/bin/install"
chmod +x "$K/bin/install"
PATH="$K/bin:$PATH" bash "$CA_SH" --rotate "$K/config" "$K/ca" > /dev/null 2>&1
check "--rotate sent HUP and TERM while installing the new CA: finishes, a CA and border router credentials in place" \
  '[ -f "$K/ca/ca.pem" ] && [ -f "$K/ca/per-node-only" ] && cmp -s "$K/config/ca_cert.pem" "$K/ca/ca.pem" &&
   openssl verify -CAfile "$K/ca/ca.pem" "$K/config/br_cert.pem" > /dev/null'

# A configuration that names its own authority: rotating the site CA would change nothing wsbrd checks.
W="$TMP/named"
mkdir -p "$W/config"
bash "$CA_SH" "$W/config" "$W/ca" > /dev/null 2>&1
echo "authority = /etc/site/ca.pem" > "$W/config/wsbrd.conf"
before="$(ls -R "$W")"
out="$(bash "$CA_SH" --rotate "$W/config" "$W/ca" 2>&1)"; code=$?
check "--rotate when wsbrd.conf names its own authority: refused, saying so, nothing moved" \
  '[ "$code" = 1 ] && grep -q "names its own key, certificate or authority" <<< "$out" && [ "$(ls -R "$W")" = "$before" ]'

# A CA from before the marker rotates, and the new one is marked.
V="$TMP/old"
mkdir -p "$V/config"
bash "$CA_SH" "$V/config" "$V/ca" > /dev/null 2>&1
rm "$V/ca/per-node-only"
check "a CA from before the marker: rotated to a marked one" \
  'bash "$CA_SH" --rotate "$V/config" "$V/ca" > /dev/null 2>&1 && [ -f "$V/ca/per-node-only" ] &&
   bash "$CA_SH" --sign-node "$V/ca" --eui "$EUI" <<< "$good" 2> /dev/null | grep -q "^cred apply$"'

Y="$TMP/own"
mkdir -p "$Y/config"
bash "$CA_SH" "$Y/config" "$Y/ca" > /dev/null 2>&1
cp "$TMP/b/ca/ca.pem" "$Y/config/ca_cert.pem"
before="$(ls -R "$Y")"
out="$(bash "$CA_SH" --rotate "$Y/config" "$Y/ca" 2>&1)"; code=$?
check "--rotate when wsbrd trusts another CA: refused, saying so, nothing moved" \
  '[ "$code" = 1 ] && grep -q "is not the CA in" <<< "$out" && [ "$(ls -R "$Y")" = "$before" ] && [ -z "$(ls -d "$Y"/ca.retired-* 2> /dev/null)" ]'
out="$(bash "$CA_SH" --rotate "$TMP/none/config" "$TMP/none/ca" 2>&1)"; code=$?
check "--rotate with no CA: refused, saying so" '[ "$code" = 1 ] && grep -q "no site CA in" <<< "$out"'
out="$(bash "$CA_SH" --rotate "$X/config" 2>&1)"; code=$?
check "--rotate with one folder: a usage error" '[ "$code" = 2 ] && grep -q "usage" <<< "$out"'

# ------------------------------------------------------------------ nodescale-gateway enrol, rotate-ca

GW_CMD="$here/../host/nodescale-gateway"
G="$TMP/gw"
mkdir -p "$G/wsbrd"
cp "$CA_SH" "$G/wsbrd/site-ca.sh"
cp -Rp "$A" "$G/wsbrd/site-ca"
rm -f "$G/wsbrd/site-ca/issued.txt"
mkdir -p "$G/wsbrd/config"
cp "$TMP/b/ca/ca.pem" "$G/wsbrd/config/ca_cert.pem"
out="$(NODESCALE_DIR="$G" bash "$GW_CMD" enrol --eui "$EUI" <<< "$good" 2>&1)"; code=$?
check "nodescale-gateway enrol when the border router trusts another CA: refused, saying so" \
  '[ "$code" = 1 ] && grep -q "not the one the border router trusts" <<< "$out" && ! grep -q "^cred" <<< "$out"'
cp "$A/ca.pem" "$G/wsbrd/config/ca_cert.pem"
out="$(NODESCALE_DIR="$G" bash "$GW_CMD" enrol <<< "$good" 2>&1)"; code=$?
check "nodescale-gateway enrol with no --eui: a usage error, nothing signed" \
  '[ "$code" = 2 ] && ! grep -q "^cred" <<< "$out" && [ ! -e "$G/wsbrd/site-ca/issued.txt" ]'
out="$(NODESCALE_DIR="$G" bash "$GW_CMD" enrol --eui "$EUI" <<< "$good" 2> /dev/null)"; code=$?
rebuild cert "$out" "$N/gw.der" && openssl x509 -inform DER -in "$N/gw.der" -out "$N/gw.pem" 2> /dev/null
check "nodescale-gateway enrol: signed under the gateway's site CA, the lines on standard output" \
  '[ "$code" = 0 ] && [ "$(tail -n 1 <<< "$out")" = "cred apply" ] && openssl verify -CAfile "$A/ca.pem" "$N/gw.pem" > /dev/null'
out="$(NODESCALE_DIR="$G" bash "$GW_CMD" enrol --eui "$EUI" <<< "$good" 2>&1)"; code=$?
check "nodescale-gateway enrol again: refused" '[ "$code" = 1 ] && grep -q "already has a certificate" <<< "$out"'
out="$(NODESCALE_DIR="$G" bash "$GW_CMD" enrol --eui "$EUI" --force <<< "$good" 2> /dev/null)"; code=$?
check "nodescale-gateway enrol --force: signed again" '[ "$code" = 0 ] && [ "$(tail -n 1 <<< "$out")" = "cred apply" ]'
out="$(NODESCALE_DIR="$G" bash "$GW_CMD" enrol --eui 0011aabbccddee00 <<< "$good" 2>&1)"; code=$?
check "nodescale-gateway enrol --eui for another node: refused" '[ "$code" = 1 ] && grep -q "not 0011aabbccddee00" <<< "$out"'
out="$(NODESCALE_DIR="$TMP/none" bash "$GW_CMD" enrol --eui "$EUI" <<< "$good" 2>&1)"; code=$?
check "nodescale-gateway enrol with no site CA installed: exit 2, saying so" '[ "$code" = 2 ] && grep -q "no Wi-SUN site CA" <<< "$out"'
out="$(NODESCALE_DIR="$G" bash "$GW_CMD" enrol --eui < /dev/null 2>&1)"; code=$?
check "nodescale-gateway enrol --eui with no value: a usage error" '[ "$code" = 2 ]'

echo "certificate = /etc/site/cert.pem" > "$G/wsbrd/config/wsbrd.conf"
out="$(NODESCALE_DIR="$G" bash "$GW_CMD" enrol --eui "$OTHER" <<< "$other" 2>&1)"; code=$?
check "nodescale-gateway enrol when wsbrd.conf names its own credentials: refused, saying so" \
  '[ "$code" = 1 ] && grep -q "names its own key, certificate or authority" <<< "$out" && ! grep -q "^cred" <<< "$out"'
out="$(NODESCALE_DIR="$G" bash "$GW_CMD" rotate-ca 2>&1)"; code=$?
check "nodescale-gateway rotate-ca when wsbrd.conf names its own credentials: refused, nothing rotated" \
  '[ "$code" = 1 ] && grep -q "names its own key, certificate or authority" <<< "$out" && cmp -s "$G/wsbrd/site-ca/ca.pem" "$A/ca.pem"'
echo "# certificate = /etc/site/cert.pem" > "$G/wsbrd/config/wsbrd.conf"

mkdir "$G/wsbrd/site-ca/node"
lines_before="$(wc -l < "$G/wsbrd/site-ca/issued.txt")"
out="$(NODESCALE_DIR="$G" bash "$GW_CMD" enrol --eui "$OTHER" <<< "$other" 2>&1)"; code=$?
check "nodescale-gateway enrol under a CA that issued the shared device key: refused, naming rotate-ca" \
  '[ "$code" = 1 ] && grep -q "rotate-ca first" <<< "$out" && ! grep -q "^cred" <<< "$out" &&
   [ "$(wc -l < "$G/wsbrd/site-ca/issued.txt")" = "$lines_before" ]'
out="$(NODESCALE_DIR="$G" bash "$GW_CMD" rotate-ca 2>&1)"; code=$?
check "nodescale-gateway rotate-ca: a new CA wsbrd trusts, the old one retired, and it says to restart wisun-br" \
  '[ "$code" = 0 ] && ! cmp -s "$G/wsbrd/site-ca/ca.pem" "$A/ca.pem" && cmp -s "$G/wsbrd/site-ca/ca.pem" "$G/wsbrd/config/ca_cert.pem" &&
   [ ! -e "$G/wsbrd/site-ca/node" ] && [ -e "$(ls -d "$G"/wsbrd/site-ca.retired-*)/node" ] &&
   [ -z "$(ls -d "$G"/wsbrd/.site-ca-new.* 2> /dev/null)" ] && [ -f "$G/wsbrd/site-ca/per-node-only" ] &&
   grep -q "WARNING: the running border router still trusts the old CA" <<< "$out" &&
   grep -q "docker compose restart wisun-br" <<< "$out"'
out="$(NODESCALE_DIR="$G" bash "$GW_CMD" enrol --eui "$OTHER" <<< "$other" 2> /dev/null)"; code=$?
rebuild cert "$out" "$N/gw2.der" && openssl x509 -inform DER -in "$N/gw2.der" -out "$N/gw2.pem" 2> /dev/null
check "then nodescale-gateway enrol signs under the new CA" \
  '[ "$code" = 0 ] && openssl verify -CAfile "$G/wsbrd/config/ca_cert.pem" "$N/gw2.pem" > /dev/null'
out="$(NODESCALE_DIR="$G" bash "$GW_CMD" rotate-ca extra 2>&1)"; code=$?
check "nodescale-gateway rotate-ca with an argument: a usage error" '[ "$code" = 2 ]'
out="$(NODESCALE_DIR="$TMP/none" bash "$GW_CMD" rotate-ca 2>&1)"; code=$?
check "nodescale-gateway rotate-ca with no site CA installed: exit 2, saying so" '[ "$code" = 2 ] && grep -q "no Wi-SUN site CA" <<< "$out"'

echo "test_site_ca: $fails failed"
[ "$fails" -eq 0 ]
