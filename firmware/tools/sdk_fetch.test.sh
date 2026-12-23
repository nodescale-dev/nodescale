#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright Firia, Inc. and NodeScale contributors
#
# Holds tools/sdk_fetch.sh to its rules with a stand-in slt: it reads pkg.slt's
# pins; it keeps a variable already set and never calls slt then; it asks slt
# for the pinned version; it installs only when slt has nothing, once, with no
# input and --non-interactive; a failed install (a prompt it cannot answer)
# fails with slt's own words; a tool's folder is found and the tool made
# executable, as slt's packages leave some without the bit; and with no slt it
# downloads the pinned installer (from a stand-in curl), uses it only when its
# SHA-256 matches, and names the installer to fetch for a platform it has no
# checksum for.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
fails=0
pass() { echo "ok   $1"; }
fail() { echo "FAIL $1"; fails=$((fails + 1)); }
check() { if eval "$2"; then pass "$1"; else fail "$1"; fi; }

# The SDK as slt installs it: simplicity_sdk.slcs at its root, and its folders
# split by package (platform_core/platform/...), with no platform/ at the top.
fw="$tmp/fw"; mkdir -p "$fw" "$tmp/sdk/platform_core/platform" "$tmp/slc" "$tmp/notsdk/platform"
: > "$tmp/sdk/simplicity_sdk.slcs"
# Like slc, it reads a pkg.slt in its folder as its SDK setting and then refuses --sdk,
# unless --ignore-slt.
printf '#!/bin/sh\necho "slc $*" >> "%s/calls"\n[ ! -f "%s/distrust" ] || exit 1\ncase " $* " in *" --sdk "*) case " $* " in *" --ignore-slt "*) ;; *) [ ! -f pkg.slt ] || exit 1 ;; esac ;; esac\n' "$tmp" "$tmp" > "$tmp/slc/slc"; chmod +x "$tmp/slc/slc"
cat > "$fw/pkg.slt" <<'EOF'
version = "0"
[dependency]
# simplicity-sdk = "1999.1.1"
simplicity-sdk = "2026.6.1"   # the SDK
slc-cli = "6.0.25"
cmake = "3.30.2"
ninja = "1.12.1"
slt-cli = "1.2.0-94"
EOF
# The stand-in: `where` answers once $tmp/installed exists; `install` creates it
# unless $tmp/refuse names what it asks for, first running $tmp/relock (in the
# folder it installs in) when there is one. Every call goes to $tmp/calls.
cat > "$tmp/slt" <<EOF
#!/bin/sh
echo "\$*" >> "$tmp/calls"
case "\$1" in
  where)
    [ -f "$tmp/installed" ] || exit 1
    case "\$2" in
      simplicity-sdk/2026.6.1) echo "$tmp/sdk" ;;
      slc-cli/6.0.25) echo "$tmp/slc" ;;
      cmake/3.30.2) echo "$tmp/cmake" ;;
      ninja/1.12.1) echo "$tmp/ninja" ;;
      *) exit 1 ;;
    esac ;;
  install)
    if [ -t 0 ]; then echo "stdin is a terminal" >> "$tmp/calls"; fi
    if [ -f "$tmp/refuse" ]; then cat "$tmp/refuse"; exit 3; fi
    if [ -f "$tmp/relock" ]; then sh "$tmp/relock"; fi
    touch "$tmp/installed"; echo "installed in \$PWD" ;;
esac
EOF
chmod +x "$tmp/slt"

fresh() {   # a new shell's view: nothing set, nothing fetched
    unset SIMPLICITY_SDK_DIR SLC_CLI _SDK_FETCHED _SDK_FROM_FETCH _SDK_TRUSTED
    rm -f "$tmp/calls" "$tmp/installed" "$tmp/refuse" "$tmp/distrust" "$tmp/relock" "$fw/pkg.lock"; : > "$tmp/calls"
    SDK_FETCH_DIR=$fw SDK_FETCH_SLT=$tmp/slt
    # shellcheck source=sdk_fetch.sh
    . "$here/sdk_fetch.sh"
}

fresh
check "reads a pin, skipping comments" '[ "$(sdk_pin simplicity-sdk)" = 2026.6.1 ]'
check "reads the slt pin" '[ "$(sdk_pin slt-cli)" = 1.2.0-94 ]'
check "a missing pin fails" '! sdk_pin commander >/dev/null'

fresh; export SIMPLICITY_SDK_DIR=$tmp/sdk
check "a set SDK is kept" 'sdk_resolve && [ "$SIMPLICITY_SDK_DIR" = "$tmp/sdk" ]'
check "and slt is never called" '[ ! -s "$tmp/calls" ]'

fresh; export SIMPLICITY_SDK_DIR=$tmp/nowhere
check "a set SDK that is not one fails" '! sdk_resolve 2>/dev/null'

fresh; export SIMPLICITY_SDK_DIR=$tmp/notsdk
check "a folder without simplicity_sdk.slcs is not an SDK" '! sdk_resolve 2>/dev/null'

fresh; touch "$tmp/installed"
check "an installed SDK resolves" 'sdk_resolve && [ "$SIMPLICITY_SDK_DIR" = "$tmp/sdk" ]'
check "at the pinned version" 'grep -q "^where simplicity-sdk/2026.6.1" "$tmp/calls"'
check "with no install" '! grep -q "^install" "$tmp/calls"'

fresh
check "a missing SDK is fetched" 'sdk_resolve 2>/dev/null && [ "$SIMPLICITY_SDK_DIR" = "$tmp/sdk" ]'
check "non-interactively" 'grep -q "^install --non-interactive$" "$tmp/calls"'
check "with no terminal on its input" '! grep -q "stdin is a terminal" "$tmp/calls"'
check "and then slc-cli needs no second install" 'slc_resolve && [ "$SLC_CLI" = "$tmp/slc/slc" ] && [ "$(grep -c "^install" "$tmp/calls")" -eq 1 ]'

# slt rewrites pkg.lock as it installs. Only its [dependency] table's lines
# reordered (blank lines and trailing spaces aside) are put back as they were,
# so the build leaves the tree unchanged; any other rewrite is kept.
cat > "$tmp/lock.fixture" <<'EOF'
version = "0"

[dependency]
  cmake = [{version = "3.30.2"}]
  ninja = [{version = "1.12.1"}]
  slc-cli = [{version = "6.0.25"}]

[engine]
  conan-repos = [
    "https://a.example",
    "https://b.example",
  ]

[settings]
  dependency-check = "true"
EOF
# relocked <awk program>: an install that rewrites pkg.lock through the program;
# afterwards $tmp/lock.after is what slt wrote, and pkg.lock what the fetch left.
relocked() {
    fresh; cp "$tmp/lock.fixture" "$fw/pkg.lock"
    printf "awk '%s' pkg.lock > pkg.lock.new && cp pkg.lock.new %s && mv pkg.lock.new pkg.lock\n" "$1" "$tmp/lock.after" > "$tmp/relock"
    sdk_resolve 2>/dev/null
}
relocked 'NR==4 { a = $0; next } NR==6 { print; print a; next } { print }'
check "an install that only reorders [dependency] leaves pkg.lock as it was" \
  '! cmp -s "$tmp/lock.after" "$tmp/lock.fixture" && cmp -s "$fw/pkg.lock" "$tmp/lock.fixture"'
relocked 'NR==4 { a = $0; next } NR==6 { print; print a; next } NR==1 { print $0 " "; next } { print } END { print "" }'
check "and one that also adds a trailing space and a blank line" 'cmp -s "$fw/pkg.lock" "$tmp/lock.fixture"'
relocked '{ sub(/1\.12\.1/, "1.12.2"); print }'
check "an install that changes a line of pkg.lock keeps its change" 'grep -q "1.12.2" "$fw/pkg.lock"'
relocked 'NR==5 { m = $0; next } { print } END { print m }'
check "one that moves a line out of [dependency] keeps it" 'cmp -s "$fw/pkg.lock" "$tmp/lock.after"'
relocked '/a\.example/ { a = $0; next } /b\.example/ { print; print a; next } { print }'
check "one that reorders conan-repos keeps it" 'cmp -s "$fw/pkg.lock" "$tmp/lock.after"'
# An entry can span lines: whole entries in another order are put back, values
# that move between entries are not.
cp "$tmp/lock.fixture" "$tmp/lock.oneline"
cat > "$tmp/lock.fixture" <<'EOF'
version = "0"

[dependency]
  cmake = [
    {version = "3.30.2"},
  ]
  ninja = [
    {version = "1.12.1"},
  ]

[settings]
  dependency-check = "true"
EOF
relocked 'NR>=4 && NR<=6 { a = a $0 "\n"; next } { print } NR==9 { printf "%s", a }'
check "whole entries of several lines reordered leave pkg.lock as it was" \
  '! cmp -s "$tmp/lock.after" "$tmp/lock.fixture" && cmp -s "$fw/pkg.lock" "$tmp/lock.fixture"'
relocked '/3\.30\.2/ { sub(/3\.30\.2/, "1.12.1"); print; next } /1\.12\.1/ { sub(/1\.12\.1/, "3.30.2") } { print }'
check "one that swaps two entries' values keeps it" \
  '! cmp -s "$tmp/lock.after" "$tmp/lock.fixture" && cmp -s "$fw/pkg.lock" "$tmp/lock.after"'
# A bracket in a comment or a string opens and closes nothing.
for odd in '  # closes ]' '  odd = "a \"]"' "  odd = 'a ]'"; do
  cp "$tmp/lock.fixture" "$tmp/lock.plain"
  odd=$odd awk '{ print } $0 == "[dependency]" { print ENVIRON["odd"] }' "$tmp/lock.plain" > "$tmp/lock.fixture"
  relocked '/3\.30\.2/ { sub(/3\.30\.2/, "1.12.1"); print; next } /1\.12\.1/ { sub(/1\.12\.1/, "3.30.2") } { print }'
  check "and so does one after a line such as:$odd" \
    'grep -qxF -- "$odd" "$fw/pkg.lock" && ! cmp -s "$tmp/lock.after" "$tmp/lock.fixture" && cmp -s "$fw/pkg.lock" "$tmp/lock.after"'
  mv "$tmp/lock.plain" "$tmp/lock.fixture"
done
mv "$tmp/lock.oneline" "$tmp/lock.fixture"
# A restore that cannot move its file over pkg.lock leaves none behind.
mv() { case "$*" in *.restore.*) return 1 ;; esac; command mv "$@"; }
relocked 'NR==4 { a = $0; next } NR==6 { print; print a; next } { print }'
check "a restore that fails keeps slt's rewrite and leaves no file beside it" \
  'cmp -s "$fw/pkg.lock" "$tmp/lock.after" && [ -z "$(ls "$fw" | grep restore)" ]'
unset -f mv
fresh
printf 'printf "version = \\"0\\"\\n" > pkg.lock\n' > "$tmp/relock"
sdk_resolve 2>/dev/null
check "an install that writes a pkg.lock where there was none keeps it" '[ "$(cat "$fw/pkg.lock")" = "version = \"0\"" ]'

# slc refuses an SDK it has not been told to trust. The SDK this run fetched
# itself, at the pinned version, is trusted once; one someone supplied never is.
fresh; sdk_resolve 2>/dev/null
check "the SDK this run fetched is trusted" 'sdk_trust_fetched && grep -q -x "slc signature trust --ignore-slt --sdk $tmp/sdk" "$tmp/calls"'
check "once" 'sdk_trust_fetched && [ "$(grep -c "signature trust" "$tmp/calls")" -eq 1 ]'
fresh; sdk_resolve 2>/dev/null
check "from build.sh's folder, beside pkg.slt" '(cd "$fw" && sdk_trust_fetched)'
fresh; touch "$tmp/installed"; sdk_resolve
check "an SDK already installed is not trusted for its owner" 'sdk_trust_fetched && ! grep -q "signature trust" "$tmp/calls"'
fresh; export SIMPLICITY_SDK_DIR=$tmp/sdk; sdk_resolve
check "nor a set SDK" 'sdk_trust_fetched && ! grep -q "signature trust" "$tmp/calls"'
fresh; sdk_resolve 2>/dev/null; touch "$tmp/distrust"
check "a trust slc refuses fails" '! sdk_trust_fetched 2>/dev/null'

fresh; echo "Do you accept the licence terms? [y/N]" > "$tmp/refuse"
out=$(sdk_resolve 2>&1); rc=$?
check "a prompt fails the fetch" '[ "$rc" -ne 0 ]'
if printf '%s' "$out" | grep -q "Do you accept the licence terms"; then pass "with slt's own words"; else fail "with slt's own words"; fi
if grep -q -i -E 'accept|--yes|(^| )-y( |$)' "$tmp/calls"; then fail "and no accept flag"; else pass "and no accept flag"; fi

# slt can unpack the cmake and ninja packages without their execute bits: a
# tool's folder is its bin/, its root or its macOS bundle's, and the tool comes
# back executable.
mode() { stat -c %a "$1" 2>/dev/null || stat -f %Lp "$1"; }
tools() {   # cmake in bin/, ninja at the root, both as slt can leave them
    fresh; touch "$tmp/installed"; rm -rf "$tmp/cmake" "$tmp/ninja"
    mkdir -p "$tmp/cmake/bin" "$tmp/ninja"
    printf '#!/bin/sh\necho cmake\n' > "$tmp/cmake/bin/cmake"; chmod 644 "$tmp/cmake/bin/cmake"
    printf '#!/bin/sh\necho ninja\n' > "$tmp/ninja/ninja"; chmod 644 "$tmp/ninja/ninja"
}
tools
check "a tool in bin/ is found there" '[ "$(sdk_tool_dir cmake)" = "$tmp/cmake/bin" ]'
check "at the pinned version" 'grep -q "^where cmake/3.30.2" "$tmp/calls"'
check "and made executable" '[ "$("$tmp/cmake/bin/cmake")" = cmake ]'
check "a tool at the root is found there, executable" '[ "$(sdk_tool_dir ninja)" = "$tmp/ninja" ] && [ "$("$tmp/ninja/ninja")" = ninja ]'
tools
check "for every user of the install, whatever the umask" '(umask 077; sdk_tool_dir cmake >/dev/null) && [ "$(mode "$tmp/cmake/bin/cmake")" = 755 ]'
put() { mkdir -p "$(dirname "$1")"; printf '#!/bin/sh\n' > "$1"; chmod 644 "$1"; }   # <path>
# Each layout the packages list, found in this order: bin/, the root, then the
# macOS bundles.
tools; put "$tmp/cmake/cmake"
check "bin/ is taken before the root" '[ "$(sdk_tool_dir cmake)" = "$tmp/cmake/bin" ]'
tools; rm "$tmp/cmake/bin/cmake"; put "$tmp/cmake/cmake"; put "$tmp/cmake/CMake.app/Contents/bin/cmake"
check "the root before a bundle" '[ "$(sdk_tool_dir cmake)" = "$tmp/cmake" ]'
tools; rm "$tmp/cmake/bin/cmake"; put "$tmp/cmake/CMake.app/Contents/bin/cmake"
check "a tool in the macOS bundle is found there" '[ "$(sdk_tool_dir cmake)" = "$tmp/cmake/CMake.app/Contents/bin" ]'
tools; rm "$tmp/cmake/bin/cmake"; put "$tmp/cmake/macosx/CMake.app/Contents/bin/cmake"
check "or in its macosx/ folder" '[ "$(sdk_tool_dir cmake)" = "$tmp/cmake/macosx/CMake.app/Contents/bin" ]'
tools; rm "$tmp/ninja/ninja"; put "$tmp/ninja/macosx/ninja"
check "a tool in macosx/ is found there" '[ "$(sdk_tool_dir ninja)" = "$tmp/ninja/macosx" ]'
# A chmod that refuses stands in for an install another user owns, which a
# tool already executable there must never need.
tools; chmod 755 "$tmp/cmake/bin/cmake"
out=$(chmod() { return 1; }; sdk_tool_dir cmake 2>&1); rc=$?
check "an executable tool is left as it is" '[ "$rc" -eq 0 ] && [ "$out" = "$tmp/cmake/bin" ]'
tools; rm "$tmp/ninja/ninja"
out=$(sdk_tool_dir ninja 2>&1); rc=$?
check "an install without the tool fails, saying so" '[ "$rc" -ne 0 ] && printf "%s\n" "$out" | grep -q "holds no ninja"'
fresh
out=$(sdk_tool_dir cmake 2>&1); rc=$?
check "a tool slt has not installed fails quietly, installing nothing" '[ "$rc" -ne 0 ] && [ -z "$out" ] && ! grep -q "^install" "$tmp/calls"'
tools
out=$(chmod() { return 1; }; sdk_tool_dir ninja 2>&1); rc=$?
check "a tool it cannot make executable fails, naming it" '[ "$rc" -ne 0 ] && printf "%s\n" "$out" | grep -q "$tmp/ninja/ninja is not executable"'
# The programs beside a tool in bin/ get the bit too (cmake's ctest and cpack),
# even when an earlier fetch left the tool itself executable; a package root
# keeps its licences and documents as they are.
tools; put "$tmp/cmake/bin/ctest"; put "$tmp/cmake/bin/cpack"
check "the programs beside a tool in bin/ are made executable" 'sdk_tool_dir cmake >/dev/null && [ -x "$tmp/cmake/bin/ctest" ] && [ -x "$tmp/cmake/bin/cpack" ]'
tools; chmod 755 "$tmp/cmake/bin/cmake"; put "$tmp/cmake/bin/ctest"
check "even when the tool was executable already" 'sdk_tool_dir cmake >/dev/null && [ -x "$tmp/cmake/bin/ctest" ]'
tools; rm "$tmp/cmake/bin/cmake"; put "$tmp/cmake/CMake.app/Contents/bin/cmake"; put "$tmp/cmake/CMake.app/Contents/bin/ctest"
check "and beside one in the macOS bundle" 'sdk_tool_dir cmake >/dev/null && [ -x "$tmp/cmake/CMake.app/Contents/bin/ctest" ]'
tools; put "$tmp/ninja/LICENSE"; put "$tmp/cmake/bin/ctest"
check "a package root's other files are left as they are" 'sdk_tool_dir ninja >/dev/null && [ "$(mode "$tmp/ninja/LICENSE")" = 644 ] && [ "$(mode "$tmp/cmake/bin/ctest")" = 644 ]'
tools; rm "$tmp/ninja/ninja"; put "$tmp/ninja/macosx/ninja"; put "$tmp/ninja/macosx/README"
check "and a macosx/ folder's" 'sdk_tool_dir ninja >/dev/null && [ "$(mode "$tmp/ninja/macosx/README")" = 644 ]'
tools; put "$tmp/cmake/bin/ctest"; mkdir -p "$tmp/cmake/bin/share"; chmod 600 "$tmp/cmake/bin/share"
put "$tmp/cmake/doc/real"; ln -s ../doc/real "$tmp/cmake/bin/link"
check "a folder or a link in bin/ is left as it is" 'sdk_tool_dir cmake >/dev/null && [ -x "$tmp/cmake/bin/ctest" ] && [ "$(mode "$tmp/cmake/bin/share")" = 600 ] && [ "$(mode "$tmp/cmake/doc/real")" = 644 ]'
chmod 700 "$tmp/cmake/bin/share"
# One this user may not change (another user's install) fails nothing: the
# build runs none of them.
tools; chmod 755 "$tmp/cmake/bin/cmake"; put "$tmp/cmake/bin/ctest"
out=$(set -e; chmod() { return 1; }; sdk_tool_dir cmake 2>&1); rc=$?
check "and one it cannot change fails nothing, quietly" '[ "$rc" -eq 0 ] && [ "$out" = "$tmp/cmake/bin" ]'

# With no slt: a stand-in curl serves $tmp/slt.zip (holding the stand-in slt)
# for any URL, and logs the URL. Python's zipfile makes the zip, and unpacks it
# as a stand-in unzip, so the test needs neither zip nor unzip (CI's slim images
# have neither). zipfile keeps no file modes: the installer comes out without
# its execute bit, which sdk_fetch.sh must set itself.
mkdir -p "$tmp/zipsrc" "$tmp/bin"; cp "$tmp/slt" "$tmp/zipsrc/slt"
(cd "$tmp/zipsrc" && python3 -m zipfile -c "$tmp/slt.zip" slt)
cat > "$tmp/bin/unzip" <<'EOF'
#!/bin/sh
zip=""; dir="."
while [ $# -gt 0 ]; do case "$1" in -d) dir=$2; shift ;; -*) ;; *) zip=$1 ;; esac; shift; done
exec python3 -m zipfile -e "$zip" "$dir"
EOF
chmod +x "$tmp/bin/unzip"
cat > "$tmp/bin/curl" <<EOF
#!/bin/sh
out=""; url=""
while [ \$# -gt 0 ]; do case "\$1" in -o) out=\$2; shift ;; -*) ;; *) url=\$1 ;; esac; shift; done
echo "\$url" >> "$tmp/curls"; cp "$tmp/slt.zip" "\$out"
EOF
chmod +x "$tmp/bin/curl"
sum=$(shasum -a 256 "$tmp/slt.zip" | cut -d' ' -f1)
noslt() {   # <checksum line>
    fresh; rm -rf "$fw/.slt" "$tmp/curls"; : > "$tmp/curls"
    SDK_FETCH_SLT=$tmp/no-such-slt SDK_FETCH_PLATFORM=linux-x64 SDK_FETCH_SUMS=$fw/sums
    printf '# v p sum\n%s\n' "$1" > "$fw/sums"
}

noslt "1.2.0-94 linux-x64 $sum"
out=$(PATH="$tmp/bin:$PATH"; sdk_resolve 2>&1 && echo "SDK=$SIMPLICITY_SDK_DIR"); rc=$?
check "no slt: the pinned installer is downloaded and used" '[ "$rc" -eq 0 ] && printf "%s\n" "$out" | grep -q -x "SDK=$tmp/sdk"'
check "from the URL without the build number" '[ "$(cat "$tmp/curls")" = "https://www.silabs.com/documents/public/software/slt-cli-1.2.0-linux-x64.zip" ]'
check "into .slt/ beside pkg.slt" '[ -x "$fw/.slt/slt" ] && grep -q "^install --non-interactive$" "$tmp/calls"'

noslt "1.2.0-94 linux-x64 0000000000000000000000000000000000000000000000000000000000000000"
out=$(PATH="$tmp/bin:$PATH"; sdk_resolve 2>&1); rc=$?
check "a download with another checksum fails" '[ "$rc" -ne 0 ] && printf "%s\n" "$out" | grep -q "not using it"'
check "and is never run or kept" '[ ! -e "$fw/.slt/slt" ] && ! grep -q "^install" "$tmp/calls"'

noslt "1.2.0-94 mac-arm64 $sum"
out=$(PATH="$tmp/bin:$PATH"; sdk_resolve 2>&1); rc=$?
check "a platform with no checksum fails, downloading nothing" '[ "$rc" -ne 0 ] && [ ! -s "$tmp/curls" ]'
if printf '%s\n' "$out" | grep -q 'slt-cli-1.2.0-linux-x64.zip'; then pass "naming the installer to fetch"; else fail "naming the installer to fetch"; fi

echo "sdk_fetch.test: $fails failure(s)"
[ "$fails" -eq 0 ]
