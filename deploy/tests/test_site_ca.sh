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
#     certificate exactly, then `cred apply`; it records the certificate in issued.txt.
#   - It refuses a request that does not verify, a key that is not P-256, a subject that is not an
#     EUI-64, an EUI-64 other than --eui's, input with no request, a CA it cannot read or a node
#     cannot take, and a certificate it cannot record; it copies no extension a request asks for.
#   - nodescale-gateway enrol signs under the installed site CA, and refuses when the border
#     router trusts another.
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
check "no node key or shared node certificate is made" '[ ! -e "$A/node" ] && [ "$(ls "$A")" = "$(printf "ca.key\nca.pem")" ]'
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
bash "$CA_SH" "$C" "$A" > /dev/null 2>&1; code=$?
check "with the CA kept: a new border router certificate under the same CA" \
  '[ "$code" = 0 ] && [ "$(cat "$A/ca.pem")" = "$ca" ] && [ "$(cat "$C/br_cert.pem")" != "$before" ] &&
   openssl verify -CAfile "$A/ca.pem" "$C/br_cert.pem" > /dev/null'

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
reply="$(printf 'node> cred csr\r\n%s\r\nnode> ' "$good")"
out="$(bash "$CA_SH" --sign-node "$A" <<< "$reply" 2> "$TMP/err")"; code=$?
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
check "its subject is the EUI-64, and it is no CA" \
  '[ "$(openssl x509 -in "$N/cert.pem" -noout -subject -nameopt RFC2253)" = "subject=CN=$EUI" ] &&
   ! ext "$N/cert.pem" basicConstraints | grep -q "CA:TRUE"'
check "the certificate: P-256, the FAN usage with TLS Client, a critical hardware module name" 'fan_leaf "$N/cert.pem" Client'
check "its hardware serial number is the EUI-64" \
  '[[ "$(der_ext "$N/cert.pem" "X509v3 Subject Alternative Name")" == *0408${EUI^^}* ]]'
check "issued.txt records it, 0600" \
  'grep -Eq "^[0-9TZ:-]+ $EUI [0-9A-F]+$" "$A/issued.txt" && [ "$(mode "$A/issued.txt")" = 600 ]'
check "no key is printed" '! grep -q "PRIVATE KEY" <<< "$out$err"'

out="$(node_csr "$N/key" "$EUI" | bash "$CA_SH" --sign-node "$A" --eui 0011AABBCCDDEEFF 2> /dev/null)"; code=$?
check "--eui matching the request (in either case): signed" '[ "$code" = 0 ] && grep -q "^cred apply$" <<< "$out"'
check "an upper-case EUI-64 subject is signed too" \
  'node_csr "$N/key" 0011AABBCCDDEEFF | bash "$CA_SH" --sign-node "$A" > /dev/null 2>&1'
other="$(node_csr "$N/other" 0011aabbccdd0001)"
out="$(printf '%s\r\nnode> \r%s\rnode> ' "$good" "$other" | bash "$CA_SH" --sign-node "$A" 2> /dev/null)"
rebuild cert "$out" "$N/last.der"
check "of two csr lines, bare CR line ends included, the last is signed" \
  '[ "$(openssl x509 -inform DER -in "$N/last.der" -noout -subject -nameopt RFC2253)" = "subject=CN=0011aabbccdd0001" ]'
asks="csr $(openssl req -new -key "$N/key" -subj "/CN=$EUI" -addext "basicConstraints = critical, CA:TRUE" \
  -addext "keyUsage = critical, keyCertSign" -outform DER 2> /dev/null | openssl base64 -A)"
out="$(bash "$CA_SH" --sign-node "$A" <<< "$asks" 2> /dev/null)"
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
refused "another node's EUI-64 than --eui" "not 0011aabbccddee00" "$(node_csr "$N/key" "$EUI")" "$A" --eui 0011aabbccddee00
refused "a subject that is not an EUI-64" "not CN=<EUI-64" "$(node_csr "$N/key" "NodeScale node")" "$A"
refused "a subject one digit short" "not CN=<EUI-64" "$(node_csr "$N/key" "0011aabbccddeef")" "$A"
refused "a P-384 key" "not P-256" "$(node_csr "$N/p384" "$EUI" P-384)" "$A"
tampered="$(printf '%s' "${good#csr }" | openssl base64 -d -A | xxd -p | tr -d '\n' |
  sed 's/\(..\)$/00/' | xxd -r -p | openssl base64 -A)"
[ "csr $tampered" != "$good" ] || tampered="$(printf '%s' "${good#csr }" | openssl base64 -d -A | xxd -p | tr -d '\n' | sed 's/\(..\)$/01/' | xxd -r -p | openssl base64 -A)"
refused "a request whose signature does not verify" "does not verify" "csr $tampered" "$A"
refused "no csr line" "no 'csr <base64>' line" "node> cred csr" "$A"
refused "a csr line that is no request" "not a certificate request" "csr AAAA" "$A"
refused "no CA in the folder" "no site CA readable" "$good" "$TMP/none"
check "nothing refused is recorded" '[ "$(wc -l < "$A/issued.txt")" = "$lines_before" ]'

# A CA a node cannot take: an intermediate (not self-signed), and one over the 1024 bytes a node
# stores.
I="$TMP/inter"
mkdir -p "$I"
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out "$I/ca.key" 2> /dev/null
openssl req -new -key "$I/ca.key" -subj "/CN=intermediate" -out "$I/ca.csr" 2> /dev/null
printf 'basicConstraints = critical, CA:TRUE\nkeyUsage = critical, keyCertSign\n' > "$I/ext"
openssl x509 -req -in "$I/ca.csr" -CA "$A/ca.pem" -CAkey "$A/ca.key" -set_serial 7 -days 1 -extfile "$I/ext" \
  -out "$I/ca.pem" 2> /dev/null
refused "an intermediate CA" "not a self-signed CA" "$good" "$I"
B="$TMP/big"
mkdir -p "$B"
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out "$B/ca.key" 2> /dev/null
openssl req -x509 -new -key "$B/ca.key" -subj "/CN=big/O=$(printf 'x%.0s' $(seq 1 60))/OU=$(printf 'y%.0s' $(seq 1 60))" \
  -days 1 -addext "basicConstraints = critical, CA:TRUE" -addext "nsComment = $(printf 'z%.0s' $(seq 1 900))" \
  -out "$B/ca.pem" 2> /dev/null
check "(the oversized CA is over 1024 bytes)" '[ "$(openssl x509 -in "$B/ca.pem" -outform DER | wc -c)" -gt 1024 ]'
refused "a CA over 1024 bytes" "larger than the 1024 bytes" "$good" "$B"
R="$TMP/ro"
cp -Rp "$A" "$R"
chmod 400 "$R/issued.txt"
out="$(bash "$CA_SH" --sign-node "$R" <<< "$good" 2> /dev/null)"; code=$?
check "a record that cannot be written: exit 1 and nothing printed" '[ "$code" = 1 ] && [ -z "$out" ]'
out="$(bash "$CA_SH" --sign-node "$A" --eui 12345 <<< "$good" 2>&1)"; code=$?
check "--eui that is not 16 hex digits: refused" '[ "$code" = 1 ] && grep -q "16 hex digits" <<< "$out"'
out="$(bash "$CA_SH" --sign-node 2>&1 < /dev/null)"; code=$?
check "--sign-node with no folder: a usage error" '[ "$code" = 2 ] && grep -q "usage" <<< "$out"'

# ------------------------------------------------------------------ nodescale-gateway enrol

GW_CMD="$here/../host/nodescale-gateway"
G="$TMP/gw"
mkdir -p "$G/wsbrd"
cp "$CA_SH" "$G/wsbrd/site-ca.sh"
cp -Rp "$A" "$G/wsbrd/site-ca"
mkdir -p "$G/wsbrd/config"
cp "$TMP/b/ca/ca.pem" "$G/wsbrd/config/ca_cert.pem"
out="$(NODESCALE_DIR="$G" bash "$GW_CMD" enrol <<< "$good" 2>&1)"; code=$?
check "nodescale-gateway enrol when the border router trusts another CA: refused, saying so" \
  '[ "$code" = 1 ] && grep -q "not the one the border router trusts" <<< "$out" && ! grep -q "^cred" <<< "$out"'
cp "$A/ca.pem" "$G/wsbrd/config/ca_cert.pem"
out="$(NODESCALE_DIR="$G" bash "$GW_CMD" enrol <<< "$good" 2> /dev/null)"; code=$?
rebuild cert "$out" "$N/gw.der" && openssl x509 -inform DER -in "$N/gw.der" -out "$N/gw.pem" 2> /dev/null
check "nodescale-gateway enrol: signed under the gateway's site CA, the lines on standard output" \
  '[ "$code" = 0 ] && [ "$(tail -n 1 <<< "$out")" = "cred apply" ] && openssl verify -CAfile "$A/ca.pem" "$N/gw.pem" > /dev/null'
out="$(NODESCALE_DIR="$G" bash "$GW_CMD" enrol --eui 0011aabbccddee00 <<< "$good" 2>&1)"; code=$?
check "nodescale-gateway enrol --eui for another node: refused" '[ "$code" = 1 ] && grep -q "not 0011aabbccddee00" <<< "$out"'
out="$(NODESCALE_DIR="$TMP/none" bash "$GW_CMD" enrol <<< "$good" 2>&1)"; code=$?
check "nodescale-gateway enrol with no site CA installed: exit 2, saying so" '[ "$code" = 2 ] && grep -q "no Wi-SUN site CA" <<< "$out"'
out="$(NODESCALE_DIR="$G" bash "$GW_CMD" enrol --eui < /dev/null 2>&1)"; code=$?
check "nodescale-gateway enrol --eui with no value: a usage error" '[ "$code" = 2 ]'

echo "test_site_ca: $fails failed"
[ "$fails" -eq 0 ]
