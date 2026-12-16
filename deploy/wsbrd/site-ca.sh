#!/usr/bin/env bash
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# site-ca.sh: a Wi-SUN network's own certificate authority: it makes the site CA and the border
# router's certificate, and signs each node's certificate request.
#
#   deploy/wsbrd/site-ca.sh CONFIG_DIR CA_DIR
#   deploy/wsbrd/site-ca.sh --sign-node CA_DIR --eui EUI64 [--force]
#   deploy/wsbrd/site-ca.sh --rotate CONFIG_DIR CA_DIR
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
# reply on standard input (the whole console output is fine, with exactly one `csr` line), checks
# the request (its signature, a P-256 key, and a subject of exactly CN=<the node's EUI-64 as 16
# hex digits>, which must be --eui's), signs it under the CA in CA_DIR, and prints on standard
# output the lines to type at the node's console: the CA and the certificate as
# `cred put ca|cert <offset> <base64>` pieces, then `cred apply`. The CA must be a self-signed CA
# certificate (the node trusts it as its only anchor), and each certificate at most 1024 bytes,
# the most a node stores. Each certificate it signs is recorded in issued.txt in CA_DIR (date,
# EUI-64, serial number, the SHA-256 of the node's public key) before the lines are printed. An
# EUI-64 the record already holds is refused without --force, so a second key for one node is
# never issued unnoticed.
#
# It signs only under a CA marked for per-node enrolment (per-node-only in CA_DIR, holding the
# CA certificate's SHA-256), which the first form writes into each CA it makes. A CA without it
# may be one that issued the device key every node of the network shared, built into their
# images (node/ in CA_DIR): that key stays valid under the CA, so any such image still joins.
# Rotate such a CA first (the third form), and enrol the nodes under the new one; an owner marks
# an authority of their own that never issued a shared key by writing its SHA-256 there.
#
# The third form rotates the network to a new site CA: it makes a new CA and border router
# certificate as the first form does, then moves CA_DIR, and the border router's three files
# from CONFIG_DIR, into CA_DIR.retired-<time> (0700), and puts the new ones in their place; a
# failure on the way puts the old ones back. wsbrd takes the new ones only when it restarts:
# until then it still trusts the old CA. Every node is then enrolled again, and the retired
# folder is deleted once none needs it. It refuses when CONFIG_DIR's ca_cert.pem is not CA_DIR's
# CA, or when CONFIG_DIR's wsbrd.conf names its own key, certificate or authority: that
# authority is someone's own.
#
# Exit 0 when done, 1 when refused or the CA is missing or unusable, 2 on a usage error.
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
  echo "       $PROG --sign-node CA_DIR --eui EUI64 [--force]" >&2
  echo "       $PROG --rotate CONFIG_DIR CA_DIR" >&2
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
# The file in CA_DIR that marks a CA as made for per-node enrolment only: one this script made,
# or an owner's own authority its owner has marked. It holds the SHA-256 of the CA certificate
# (DER) it marks, so a CA put in its place later is not marked. A CA without it is refused for
# signing nodes.
MARKER=per-node-only

# ca_sum CA_PEM: the SHA-256 of the certificate's DER, as the marker holds it.
ca_sum() { openssl x509 -in "$1" -outform DER 2> /dev/null | openssl dgst -sha256 -r | cut -d' ' -f1; }

say() { echo "$PROG: $*"; }
die() { echo "$PROG: $*" >&2; exit 1; }

work="$(mktemp -d)"
stage=""
trap 'rm -rf "$work" ${stage:+"$stage"}' EXIT

newkey() { openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out "$1" 2> /dev/null; }

# sign_leaf CA_DIR CSR USAGE HWTYPE HWSERIAL_HEX OUT: a leaf certificate in the FAN profile for
# the request CSR (PEM), with TLS usage USAGE (clientAuth or serverAuth), under the CA in CA_DIR.
# The subject is the request's own.
sign_leaf() {
  local ca_dir="$1" csr="$2" usage="$3" hwtype="$4" serial="$5" out="$6"
  cat > "$work/ext" <<EOF
basicConstraints = critical, CA:FALSE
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
    ca_sum "$ca_dir/ca.pem" > "$ca_dir/$MARKER"
    say "a new site CA: $ca_dir/ca.pem (its key, ca.key, stays in $ca_dir)"
  fi

  newkey "$work/br.key"
  openssl req -new -key "$work/br.key" -subj "/CN=NodeScale border router" -out "$work/br.csr" 2> /dev/null
  sign_leaf "$ca_dir" "$work/br.csr" serverAuth "$HW_TYPE_BR" "$(openssl rand -hex 8)" "$work/br.pem"

  install -m 600 "$work/br.key" "$config_dir/br_key.pem"
  install -m 644 "$work/br.pem" "$config_dir/br_cert.pem"
  install -m 644 "$ca_dir/ca.pem" "$config_dir/ca_cert.pem"
  say "the border router's credentials: $config_dir/br_key.pem, br_cert.pem, ca_cert.pem"
  say "nodes enrol under this CA with $PROG --sign-node $ca_dir --eui <EUI-64>"
}

# names_own WSBRD_CONF: whether the configuration names its own key, certificate or authority,
# which wsbrd then uses in place of the config folder's files.
names_own() {
  [ -f "$1" ] && grep -Eq '^[[:space:]]*(key|certificate|authority)[[:space:]]*=' "$1"
}

# put_back WHY: undo a rotation part-way (rotate's config_dir, ca_dir, retired, moved and
# installing): once the new CA is being installed, it and any of its files in config_dir go; the
# old ones come back; and it dies saying so. The new CA has signed nothing, so nothing is lost
# with it. Each step is checked, never left to set -e, so it always says where things are.
put_back() {
  local g left=""
  if [ "$installing" = 1 ]; then
    # Every old file was moved out before installing began, so these are the new CA's.
    { rm -rf "$ca_dir" && rm -f "$config_dir/br_key.pem" "$config_dir/br_cert.pem" "$config_dir/ca_cert.pem"; } ||
      die "$1, nor remove the new CA's files: the old CA is in $retired; put it back by hand"
  fi
  for g in $moved; do mv "$retired/$g" "$config_dir/$g" || left="$left $g"; done
  [ -z "$left" ] && mv "$retired" "$ca_dir" ||
    die "$1, nor put everything back: the old CA is in $retired${left:+, with$left from $config_dir}; move them back by hand"
  die "$1; the old CA and border router credentials are back in place, nothing changed"
}

rotate() {
  local config_dir="$1" ca_dir="$2" retired f
  [ -r "$ca_dir/ca.pem" ] || die "no site CA in $ca_dir to rotate"
  [ -e "$config_dir/ca_cert.pem" ] && ! cmp -s "$config_dir/ca_cert.pem" "$ca_dir/ca.pem" &&
    die "$config_dir/ca_cert.pem is not the CA in $ca_dir: that authority is someone's own; rotate it yourself"
  names_own "$config_dir/wsbrd.conf" &&
    die "$config_dir/wsbrd.conf names its own key, certificate or authority, which wsbrd uses instead of $config_dir's: rotate that authority yourself"
  retired="$ca_dir.retired-$(date -u +%Y%m%dT%H%M%SZ)"
  [ ! -e "$retired" ] || die "$retired already exists"
  # The new CA and border router credentials are made first, so a failure changes nothing; beside
  # CA_DIR, so the new CA's key moves into place without leaving that filesystem.
  stage="$(mktemp -d "$(dirname "$ca_dir")/.site-ca-new.XXXXXX")" || die "could not make a folder beside $ca_dir; nothing changed"
  # (Called where set -e does not reach into it, so the result is checked, not the status.)
  make_network "$stage/config" "$stage/ca" > /dev/null || true
  [ -s "$stage/ca/ca.key" ] && [ -s "$stage/config/br_key.pem" ] &&
    cmp -s "$stage/config/ca_cert.pem" "$stage/ca/ca.pem" &&
    openssl verify -CAfile "$stage/ca/ca.pem" "$stage/config/br_cert.pem" > /dev/null 2>&1 ||
    die "could not make a new CA; nothing changed"
  # From the first move until the new CA is in place, a stop would leave neither CA where wsbrd
  # reads it, so signals wait; every step's failure puts the old ones back.
  trap '' HUP INT TERM PIPE
  mv "$ca_dir" "$retired" || die "could not move $ca_dir to $retired; nothing changed"
  chmod 700 "$retired" || say "could not make $retired 0700; it holds the old CA's key" >&2 || true
  local moved="" installing=0
  for f in br_key.pem br_cert.pem ca_cert.pem; do
    [ ! -e "$config_dir/$f" ] || { mv "$config_dir/$f" "$retired/$f" && moved="$moved $f"; } ||
      put_back "could not move $config_dir/$f to $retired"
  done
  installing=1
  mv "$stage/ca" "$ca_dir" &&
    install -m 600 "$stage/config/br_key.pem" "$config_dir/br_key.pem" &&
    install -m 644 "$stage/config/br_cert.pem" "$config_dir/br_cert.pem" &&
    install -m 644 "$stage/config/ca_cert.pem" "$config_dir/ca_cert.pem" ||
    put_back "could not install the new CA in $ca_dir and $config_dir"
  trap - HUP INT TERM PIPE
  say "the old CA and border router credentials: $retired (delete it once every node is enrolled under the new CA)" || true
  say "a new site CA: $ca_dir/ca.pem, and the border router's credentials under it in $config_dir" || true
  say "WARNING: the running border router still trusts the old CA, and keeps every node it admitted, until it restarts" >&2
  say "restart it when you choose (that re-forms the mesh, and clears the node keys it stored under the old CA), then enrol every node again" >&2
}

# key_fingerprint CSR: the SHA-256 of the request's public key (DER SubjectPublicKeyInfo).
key_fingerprint() {
  openssl req -in "$1" -noout -pubkey | openssl pkey -pubin -outform DER | openssl dgst -sha256 -r | cut -d' ' -f1
}

sign_node() {
  local ca_dir="$1" want="$2" force="$3" lines line b64 subject eui pub fpr
  [ -r "$ca_dir/ca.pem" ] && [ -r "$ca_dir/ca.key" ] || die "no site CA readable in $ca_dir (ca.pem and ca.key)"
  [ ! -e "$ca_dir/node" ] ||
    die "$ca_dir/node holds the device key this CA once gave every node; images built with it still join under this CA. Rotate the CA first ($PROG --rotate CONFIG_DIR $ca_dir), then enrol each node under the new one"
  case "$want" in [0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F]) ;;
    *) die "--eui takes 16 hex digits" ;; esac
  want="$(tr 'A-F' 'a-f' <<< "$want")"
  openssl x509 -in "$ca_dir/ca.pem" -outform DER -out "$work/ca.der" 2> /dev/null || die "$ca_dir/ca.pem is not a certificate"
  openssl x509 -in "$ca_dir/ca.pem" -noout -ext basicConstraints 2> /dev/null | grep -q "CA:TRUE" &&
    openssl verify -CAfile "$ca_dir/ca.pem" "$ca_dir/ca.pem" > /dev/null 2>&1 ||
    die "$ca_dir/ca.pem is not a self-signed CA certificate, the only anchor a node takes"
  [ "$(wc -c < "$work/ca.der")" -le "$NODE_DER_MAX" ] || die "$ca_dir/ca.pem is larger than the $NODE_DER_MAX bytes a node stores"
  [ -f "$ca_dir/$MARKER" ] && [ "$(head -n 1 "$ca_dir/$MARKER")" = "$(ca_sum "$ca_dir/ca.pem")" ] ||
    die "$ca_dir/$MARKER does not mark this CA: it was not made for per-node enrolment, and may validate a device key nodes shared. Rotate it ($PROG --rotate CONFIG_DIR $ca_dir); for an authority of your own that never issued a shared key, write its SHA-256 there yourself (deploy/README.md)"

  # A whole line: the node prints its reply on a line of its own, and other console text (its
  # own "cred csr first", say) is not a request.
  lines="$(tr '\r' '\n' | sed -En 's|^[[:space:]]*(csr [A-Za-z0-9+/]+={0,2})[[:space:]]*$|\1|p')"
  [ -n "$lines" ] || die "no 'csr <base64>' line on standard input (the node's reply to cred csr)"
  [ "$(wc -l <<< "$lines")" -eq 1 ] || die "more than one 'csr' line on standard input: give only the node's latest reply"
  line="$lines"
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
  [ "$eui" = "$want" ] || die "the request is for $eui, not $want: refused"
  fpr="$(key_fingerprint "$work/csr.pem")"
  if [ -f "$ca_dir/issued.txt" ] && awk -v e="$eui" '$2 == e { f = 1 } END { exit !f }' "$ca_dir/issued.txt"; then
    [ "$force" = 1 ] ||
      die "$eui already has a certificate under this CA (issued.txt); with --force it gets another, and the old one stays valid"
  fi

  sign_leaf "$ca_dir" "$work/csr.pem" clientAuth "$HW_TYPE_NODE" "$eui" "$work/node.pem" || die "openssl refused to sign the request"
  openssl x509 -in "$work/node.pem" -outform DER -out "$work/node.der"
  [ "$(wc -c < "$work/node.der")" -le "$NODE_DER_MAX" ] || die "the certificate is larger than the $NODE_DER_MAX bytes a node stores"
  # Recorded before it is printed, so no certificate leaves unrecorded.
  (umask 077 && printf '%s %s %s %s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$eui" \
    "$(openssl x509 -in "$work/node.pem" -noout -serial | sed 's/^serial=//')" "$fpr" >> "$ca_dir/issued.txt") ||
    die "could not record the certificate in $ca_dir/issued.txt; nothing printed"
  pieces ca "$work/ca.der"
  pieces cert "$work/node.der"
  echo "cred apply"
  say "signed $eui under $(openssl x509 -in "$ca_dir/ca.pem" -noout -subject -nameopt RFC2253 | sed 's/^subject=//'); type the lines above at the node's USB console" >&2
}

case "${1:-}" in
  --sign-node)
    { [ $# = 4 ] || { [ $# = 5 ] && [ "$5" = --force ]; }; } && [ "$3" = --eui ] || usage
    sign_node "$2" "$4" "$([ $# = 5 ] && echo 1 || echo 0)" ;;
  --rotate)
    [ $# = 3 ] || usage
    rotate "$2" "$3" ;;
  -*) usage ;;
  *)
    [ $# = 2 ] || usage
    make_network "$1" "$2" ;;
esac
