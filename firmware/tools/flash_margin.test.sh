#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright Firia, Inc. and NodeScale contributors
#
# Holds build.sh's flash margin check to its rules, with a stand-in objdump and
# map: it prints the bytes left in the FLASH region and the margin it holds;
# under the margin it fails; with a margin, an image it cannot measure fails;
# with none, it passes quietly; FLASH_MARGIN_MIN other than decimal digits
# fails. With --require-margin, a project with no margin, or a FLASH_MARGIN_MIN
# below its own (0 included), fails before the build, and so does a build whose
# check never held the margin: main runs here with the build stood in. Its
# errors then name no way past the check.
set -uo pipefail
unset FLASH_MARGIN_MIN   # the caller's would change every case
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
fails=0
check() { if (eval "$2") > "$tmp/last" 2>&1; then echo "ok   $1"; else echo "FAIL $1"; sed 's/^/     /' "$tmp/last"; fails=$((fails + 1)); fi; }

# A FLASH region of 0x10000 at 0x08000000. The image loads 0xe000 there (.text,
# and .data's copy stored in flash): 0x2000 (8192) left.
mkdir -p "$tmp/gcc/bin"
cat > "$tmp/app.map" <<'EOF'
Memory Configuration

Name             Origin             Length             Attributes
FLASH            0x08000000         0x00010000         xr
RAM              0x20000000         0x00008000         xrw
*default*        0x00000000         0xffffffff
EOF
cat > "$tmp/gcc/bin/arm-none-eabi-objdump" <<'EOF'
#!/bin/sh
cat <<'SECTIONS'

app.out:     file format elf32-littlearm

Sections:
Idx Name          Size      VMA       LMA       File off  Algn
  0 .text         0000d000  08000000  08000000  00010000  2**3
                  CONTENTS, ALLOC, LOAD, READONLY, CODE
  1 .data         00001000  20000000  0800d000  0001d000  2**2
                  CONTENTS, ALLOC, LOAD, DATA
  2 .bss          00004000  20001000  0800e000  0001e000  2**2
                  ALLOC
SECTIONS
EOF
chmod +x "$tmp/gcc/bin/arm-none-eabi-objdump"
: > "$tmp/app.out"

# build.sh, sourced: its functions, with main not run. In <commands>,
# `measure <project> [map]` checks the stand-in image against the map.
run() { # run -|--require-margin <commands>
  local require=false
  [[ "$1" == "--require-margin" ]] && require=true
  (
    # shellcheck source=../build.sh
    source "$here/../build.sh"
    set +e
    ARM_GCC_DIR="$tmp/gcc"
    require_margin=$require
    measure() { check_flash_margin "$1" "$tmp/app.out" "${2:-$tmp/app.map}"; }
    eval "$2"
  )
}

# passes <text> <run's arguments>: it succeeds, printing <text>.
# fails <text> <run's arguments>: it fails, saying <text>.
passes() { local out; out=$(run "$2" "$3" 2>&1) || return 1; grep -q -- "$1" <<<"$out"; }
fails() { local out; out=$(run "$2" "$3" 2>&1) && return 1; grep -q -- "$1" <<<"$out"; }

check "with a margin, the bytes left and the margin are printed" \
  'passes "flash *57344 of 65536, 8192 left (margin 2048)$" - "measure wp2_fg25_app"'
check "under the margin, the build fails" \
  'FLASH_MARGIN_MIN=8193 fails "under 8193 bytes of flash left" - "measure wp2_fg25_app"'
check "at the margin, it passes" \
  'FLASH_MARGIN_MIN=8192 passes "8192 left (margin 8192)$" - "measure wp2_fg25_app"'
check "with a margin, an image with no map fails" \
  'fails "flash margin not measured: no .*none.map" - "measure wp2_fg25_app \$tmp/none.map"'
check "with a margin, no objdump fails" \
  'fails "flash margin not measured: no objdump" - "ARM_GCC_DIR=\$tmp/none; measure wp2_fg25_app"'
check "with no margin (a dev kit's image), an image with no map passes" \
  'run - "measure dk_fg25_app \$tmp/none.map"'
check "FLASH_MARGIN_MIN=0 measures and passes" \
  'FLASH_MARGIN_MIN=0 passes "8192 left$" - "measure wp2_fg25_app"'
check "FLASH_MARGIN_MIN in hex fails, as every reader must read one number" \
  'FLASH_MARGIN_MIN=0x2001 fails "decimal digits, not .0x2001." - "measure wp2_fg25_app"'

# A superscript two and Arabic-Indic digits, which the range [0-9] takes in some
# locales. A host without such a locale cannot show it, so build.sh's own text
# is held to naming each digit too.
check "FLASH_MARGIN_MIN is matched against each digit by name, not a range" \
  'grep -q "FLASH_MARGIN_MIN\" =~ ^\[0123456789\]" "$here/../build.sh"'
in_range() { LC_ALL=$1 bash -c '[[ "$1" =~ ^[0-9]+$ ]]' _ "$2" 2>/dev/null; }
for locale in C.UTF-8 en_US.UTF-8; do
  for digits in $'2048\xc2\xb2' $'\xd9\xa4\xd9\xa0'; do
    in_range "$locale" "$digits" || { echo "skip FLASH_MARGIN_MIN=$digits: [0-9] does not take it here ($locale)"; continue; }
    check "FLASH_MARGIN_MIN in digits not 0 to 9 fails ($locale)" \
      'LC_ALL=$locale FLASH_MARGIN_MIN=$digits fails "decimal digits" - "measure wp2_fg25_app"'
  done
done

check "--require-margin: the project's margin held passes" \
  'passes "8192 left (margin 2048)$" --require-margin "measure wp2_fg25_app && margin_required_held wp2_fg25_app"'
check "--require-margin: FLASH_MARGIN_MIN above the project's margin passes" \
  'FLASH_MARGIN_MIN=4096 passes "8192 left (margin 4096)$" --require-margin "measure wp2_fg25_app"'
check "--require-margin: FLASH_MARGIN_MIN=0 fails" \
  'FLASH_MARGIN_MIN=0 fails "FLASH_MARGIN_MIN=0 is below the project.s margin of 2048" --require-margin "measure wp2_fg25_app"'
check "--require-margin: FLASH_MARGIN_MIN=1 fails" \
  'FLASH_MARGIN_MIN=1 fails "FLASH_MARGIN_MIN=1 is below" --require-margin "measure wp2_fg25_app"'
check "without it, a failed check names FLASH_MARGIN_MIN=0 as the way past" \
  'FLASH_MARGIN_MIN=8193 fails "FLASH_MARGIN_MIN=0 to build anyway" - "measure wp2_fg25_app"'
check "without it, an image it cannot measure names FLASH_MARGIN_MIN=0 as the way past" \
  'fails "not measured: .*FLASH_MARGIN_MIN=0 to build anyway" - "measure wp2_fg25_app \$tmp/none.map"'
check "--require-margin: under the margin, the error names no way past" \
  '! out=$(FLASH_MARGIN_MIN=8193 run --require-margin "measure wp2_fg25_app" 2>&1) && grep -q "under 8193 bytes" <<<"$out" && ! grep -q "to build anyway" <<<"$out"'
check "--require-margin: an image it cannot measure names no way past" \
  '! out=$(run --require-margin "measure wp2_fg25_app \$tmp/none.map" 2>&1) && grep -q "not measured" <<<"$out" && ! grep -q "to build anyway" <<<"$out"'
check "--require-margin: a project with no margin fails" \
  'fails "holds no flash margin" --require-margin "measure dk_fg25_app"'
check "--require-margin: a build that never ran the check fails" \
  'fails "never measured and held" --require-margin "margin_required_held wp2_fg25_app"'
check "without it, a build that never ran the check passes" \
  'run - "margin_required_held wp2_fg25_app"'

# main, with the toolchain check and the build stood in: build_project notes
# that it ran, then runs $BUILT (measure, or nothing).
main_with() { # main_with <BUILT> <main's arguments...>
  local built="${1:-:}"; shift
  run - "check_prerequisites() { :; }
    build_project() { echo ran >> \"\$tmp/built\"; $built; }
    main $*"
}
built_never() { [[ ! -s "$tmp/built" ]]; }
: > "$tmp/built"
check "main: --require-margin with 'all' is refused" \
  '! out=$(main_with "" all --require-margin 2>&1) && grep -q "takes one project" <<<"$out" && built_never'
check "main: --require-margin with a build that measures passes" \
  'main_with "measure wp2_fg25_app" wp2_fg25_app --require-margin'
: > "$tmp/built"
check "main: --require-margin with a build that never measures fails" \
  '! out=$(main_with "" wp2_fg25_app --require-margin 2>&1) && grep -q "never measured and held" <<<"$out"'
: > "$tmp/built"
check "main: --require-margin for a project with no margin fails before the build" \
  '! out=$(main_with "" dk_fg25_app --require-margin 2>&1) && grep -q "holds no flash margin" <<<"$out" && built_never'
check "main: FLASH_MARGIN_MIN below the margin fails before the build" \
  '! out=$(FLASH_MARGIN_MIN=1 main_with "" wp2_fg25_app --require-margin 2>&1) && grep -q "is below" <<<"$out" && built_never'
check "main: FLASH_MARGIN_MIN in hex fails before the build" \
  '! out=$(FLASH_MARGIN_MIN=0x800 main_with "" wp2_fg25_app 2>&1) && grep -q "decimal digits" <<<"$out" && built_never'
check "main: without the flag, a build that never measures passes" \
  'main_with "" wp2_fg25_app'

if (( fails > 0 )); then
  echo "flash_margin.test.sh: $fails failed"
  exit 1
fi
echo "flash_margin.test.sh: ok"
