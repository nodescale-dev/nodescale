#!/usr/bin/env bash
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# site-ca.sh: a Wi-SUN network's own certificate authority: it makes the site CA and the border
# router's certificate, and signs each node's certificate request.
#
#   deploy/wsbrd/site-ca.sh CONFIG_DIR CA_DIR
#   deploy/wsbrd/site-ca.sh --sign-node CA_DIR [--eui EUI64]
#
# The first form gives a network its credentials. CONFIG_DIR is the folder wsbrd's -F file is in
# (wsbrd/config/ beside compose.yml); the entrypoint passes its br_key.pem, br_cert.pem and
# ca_cert.pem to wsbrd. CA_DIR keeps the CA's certificate (ca.pem) and private key (ca.key). Keep
# CA_DIR off the console's mounts: whoever holds ca.key can admit any node to the network.
#
# A network that already has all three files in CONFIG_DIR keeps them, so a re-run changes
# nothing. One with only some of them is refused (exit 1): those are someone's own, and mixing
# them with new ones would form a network no node trusts. With ca.key already in CA_DIR, a new
# border router certificate is issued under that CA, so the nodes keep trusting it.
#
# The second form enrols a node. A node makes its own key and never gives it out: its USB
# console's `cred csr` prints a certificate request, one line `csr <base64 DER>`. This reads that
# reply on standard input (the whole console output is fine; the last `csr` line counts), checks
# the request (its signature, a P-256 key, and a subject of exactly CN=<the node's EUI-64 as 16
# hex digits>, which --eui must match when given), signs it under the CA in CA_DIR, and prints on
# standard output the lines to type at the node's console: the CA and the certificate as
# `cred put ca|cert <offset> <base64>` pieces, then `cred apply`. The CA must be a self-signed CA
# certificate (the node trusts it as its only anchor), and each certificate at most 1024 bytes,
# the most a node stores. Each certificate it signs is recorded in issued.txt in CA_DIR (date,
# EUI-64, serial number) before the lines are printed. Exit 0 with the lines printed, 1 when the
# request is refused or the CA is missing or unusable, 2 on a usage error.
#
# The certificates follow the Wi-SUN FAN profile wsbrd and the node stack check: P-256 keys,
# ECDSA with SHA-256, the FAN extended key usage, and a critical hardware module name (RFC 4108)
# in the subject alternative name. A node's hardware serial number is its EUI-64.
#
# Prints one line per file it writes, and never a key.

set -euo pipefail

PROG=site-ca.sh
usage() {
  echo "usage: $PROG CONFIG_DIR CA_DIR" >&2
  echo "       $PROG --sign-node CA_DIR [--eui EUI64]" >&2
  exit 2
}

# No expiry a gateway outlives: nodes have no clock to renew by, and the profile's own example
# chain runs to the end of 9999.
DAYS=36500
# id-kp-wisun-fan-device, which the profile requires beside TLS's client or server usage.
FAN_EKU=1.3.6.1.4.1.45605.1
# The hardware module name's type, one for the border router and one for the nodes, as in
# wisun-br-linux's example chain.
HW_TYPE_BR=1.3.6.1.4.1.39873.1
HW_TYPE_NODE=1.3.6.1.4.1.39873.2
# The longest base64 piece a node's `cred put` takes: 288 bytes, so every piece starts at a
# multiple of 288.
PIECE_B64=384
# The largest certificate, and the largest CA certificate, a node stores (DER bytes).
NODE_DER_MAX=1024

say() { echo "$PROG: $*"; }
die() { echo "$PROG: $*" >&2; exit 1; }

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

newkey() { openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out "$1" 2> /dev/null; }

# sign_leaf CA_DIR CSR USAGE HWTYPE HWSERIAL_HEX OUT: a leaf certificate in the FAN profile for
# the request CSR (PEM), with TLS usage USAGE (clientAuth or serverAuth), under the CA in CA_DIR.
# The subject is the request's own.
sign_leaf() {
  local ca_dir="$1" csr="$2" usage="$3" hwtype="$4" serial="$5" out="$6"
  cat > "$work/ext" <<EOF
keyUsage = critical, digitalSignature, keyAgreement
extendedKeyUsage = critical, $FAN_EKU, $usage
subjectAltName = critical, otherName:1.3.6.1.5.5.7.8.4;SEQUENCE:hmn
authorityKeyIdentifier = keyid
[hmn]
hwType = OID:$hwtype
hwSerialNum = FORMAT:HEX,OCTETSTRING:$serial
EOF
  openssl x509 -req -in "$csr" -CA "$ca_dir/ca.pem" -CAkey "$ca_dir/ca.key" \
    -set_serial "0x$(openssl rand -hex 16)" -days "$DAYS" -sha256 \
    -extfile "$work/ext" -out "$out" 2> /dev/null
}

# pieces NAME DER_FILE: the `cred put NAME <offset> <base64>` lines that write DER_FILE.
pieces() {
  local b64 off=0 i
  b64="$(openssl base64 -A -in "$2")"
  for ((i = 0; i < ${#b64}; i += PIECE_B64)); do
    echo "cred put $1 $off ${b64:i:PIECE_B64}"
    off=$((off + PIECE_B64 * 3 / 4))
  done
}

make_network() {
  local config_dir="$1" ca_dir="$2" have=0 f
  for f in br_key.pem br_cert.pem ca_cert.pem; do [ ! -e "$config_dir/$f" ] || have=$((have + 1)); done
  if [ "$have" = 3 ]; then
    say "$config_dir has the network's own br_key.pem, br_cert.pem and ca_cert.pem; kept"
    return 0
  fi
  if [ "$have" != 0 ]; then
    say "$config_dir has some of br_key.pem, br_cert.pem and ca_cert.pem but not all; add the rest from the same CA, or remove them for a new one" >&2
    return 1
  fi

  # CONFIG_DIR is the console's to read too (wsbrd.conf); only the keys written into it are 0600.
  mkdir -p "$config_dir"
  umask 077
  mkdir -p "$ca_dir"
  chmod 700 "$ca_dir"

  if [ -e "$ca_dir/ca.key" ] && [ -e "$ca_dir/ca.pem" ]; then
    say "issuing under the CA in $ca_dir"
  else
    newkey "$ca_dir/ca.key"
    openssl req -x509 -new -key "$ca_dir/ca.key" -subj "/CN=NodeScale site CA $(openssl rand -hex 4)" \
      -days "$DAYS" -sha256 -set_serial "0x$(openssl rand -hex 16)" \
      -addext "basicConstraints = critical, CA:TRUE, pathlen:0" \
      -addext "keyUsage = critical, keyCertSign, cRLSign" \
      -out "$ca_dir/ca.pem" 2> /dev/null
    say "a new site CA: $ca_dir/ca.pem (its key, ca.key, stays in $ca_dir)"
  fi

  newkey "$work/br.key"
  openssl req -new -key "$work/br.key" -subj "/CN=NodeScale border router" -out "$work/br.csr" 2> /dev/null
  sign_leaf "$ca_dir" "$work/br.csr" serverAuth "$HW_TYPE_BR" "$(openssl rand -hex 8)" "$work/br.pem"

  install -m 600 "$work/br.key" "$config_dir/br_key.pem"
  install -m 644 "$work/br.pem" "$config_dir/br_cert.pem"
  install -m 644 "$ca_dir/ca.pem" "$config_dir/ca_cert.pem"
  say "the border router's credentials: $config_dir/br_key.pem, br_cert.pem, ca_cert.pem"
  say "nodes enrol under this CA with $PROG --sign-node $ca_dir"
}

sign_node() {
  local ca_dir="$1" want="$2" line b64 subject eui pub
  [ -r "$ca_dir/ca.pem" ] && [ -r "$ca_dir/ca.key" ] || die "no site CA readable in $ca_dir (ca.pem and ca.key)"
  case "$want" in "" | [0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F]) ;;
    *) die "--eui takes 16 hex digits" ;; esac
  want="$(tr 'A-F' 'a-f' <<< "$want")"
  openssl x509 -in "$ca_dir/ca.pem" -outform DER -out "$work/ca.der" 2> /dev/null || die "$ca_dir/ca.pem is not a certificate"
  openssl x509 -in "$ca_dir/ca.pem" -noout -ext basicConstraints 2> /dev/null | grep -q "CA:TRUE" &&
    openssl verify -CAfile "$ca_dir/ca.pem" "$ca_dir/ca.pem" > /dev/null 2>&1 ||
    die "$ca_dir/ca.pem is not a self-signed CA certificate, the only anchor a node takes"
  [ "$(wc -c < "$work/ca.der")" -le "$NODE_DER_MAX" ] || die "$ca_dir/ca.pem is larger than the $NODE_DER_MAX bytes a node stores"

  line="$(tr '\r' '\n' | grep -Eo 'csr [A-Za-z0-9+/]+={0,2}' | tail -n 1 || true)"
  [ -n "$line" ] || die "no 'csr <base64>' line on standard input (the node's reply to cred csr)"
  b64="${line#csr }"
  printf '%s' "$b64" | openssl base64 -d -A -out "$work/csr.der" 2> /dev/null && [ -s "$work/csr.der" ] ||
    die "the csr line is not base64"
  openssl req -inform DER -in "$work/csr.der" -out "$work/csr.pem" 2> /dev/null || die "the csr line is not a certificate request"
  openssl req -in "$work/csr.pem" -noout -verify > /dev/null 2>&1 || die "the request's signature does not verify"
  pub="$(openssl req -in "$work/csr.pem" -noout -pubkey 2> /dev/null | openssl asn1parse 2> /dev/null || true)"
  grep -q ':id-ecPublicKey' <<< "$pub" && grep -q ':prime256v1' <<< "$pub" || die "the request's key is not P-256"
  subject="$(openssl req -in "$work/csr.pem" -noout -subject -nameopt RFC2253 2> /dev/null)"
  subject="${subject#subject=}"
  [[ "$subject" =~ ^CN=[0-9a-fA-F]{16}$ ]] || die "the request's subject is '$subject', not CN=<EUI-64 as 16 hex digits>"
  eui="$(tr 'A-F' 'a-f' <<< "${subject#CN=}")"
  [ -z "$want" ] || [ "$eui" = "$want" ] || die "the request is for $eui, not $want: refused"

  sign_leaf "$ca_dir" "$work/csr.pem" clientAuth "$HW_TYPE_NODE" "$eui" "$work/node.pem" || die "openssl refused to sign the request"
  openssl x509 -in "$work/node.pem" -outform DER -out "$work/node.der"
  [ "$(wc -c < "$work/node.der")" -le "$NODE_DER_MAX" ] || die "the certificate is larger than the $NODE_DER_MAX bytes a node stores"
  # Recorded before it is printed, so no certificate leaves unrecorded.
  (umask 077 && printf '%s %s %s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$eui" \
    "$(openssl x509 -in "$work/node.pem" -noout -serial | sed 's/^serial=//')" >> "$ca_dir/issued.txt") ||
    die "could not record the certificate in $ca_dir/issued.txt; nothing printed"
  pieces ca "$work/ca.der"
  pieces cert "$work/node.der"
  echo "cred apply"
  say "signed $eui under $(openssl x509 -in "$ca_dir/ca.pem" -noout -subject -nameopt RFC2253 | sed 's/^subject=//'); type the lines above at the node's USB console" >&2
}

case "${1:-}" in
  --sign-node)
    [ $# = 2 ] || { [ $# = 4 ] && [ "$3" = --eui ]; } || usage
    sign_node "$2" "${4:-}" ;;
  -*) usage ;;
  *)
    [ $# = 2 ] || usage
    make_network "$1" "$2" ;;
esac
