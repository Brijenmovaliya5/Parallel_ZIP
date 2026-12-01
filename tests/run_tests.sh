#!/usr/bin/env bash
#
# run_tests.sh - end-to-end tests for pzip.
#
# usage: tests/run_tests.sh [--quick]
#   --quick   skip the 200 MB+ input (used by the sanitizer builds)
#   PZIP / WZIP / UNZIP   binaries to test (default ./pzip ./wzip ./unzip);
#                         e.g. PZIP=./pzip-tsan tests/run_tests.sh --quick
#
# For every input set and every configuration ("variant") it checks
#   1. pzip exits with status 0,
#   2. pzip output == wzip output, byte for byte (cmp),
#   3. unzip(pzip output) == the original input(s) concatenated.
# Archive mode (-r) is checked by round trips of whole folders (diff -r),
# identical archives for every thread/chunk setting, and hand-made malicious
# archives that must be refused.
# Plus a few exact-byte checks that do not depend on wzip at all, the error
# behaviour (usage message, missing files, bad settings), and a repeated
# stress run with tiny chunks to shake out ordering bugs.
set -u
cd "$(dirname "$0")/.."
export LC_ALL=C

PZIP=${PZIP:-./pzip}
WZIP=${WZIP:-./wzip}
UNZIP=${UNZIP:-./unzip}
QUICK=0
[[ ${1:-} == --quick ]] && QUICK=1
D=tests/data

for b in "$PZIP" "$WZIP" "$UNZIP"; do
    [[ -x $b ]] || { echo "run_tests: $b not found - run 'make' first"; exit 2; }
done
if [[ $QUICK -eq 1 ]]; then tests/gen_data.sh --quick; else tests/gen_data.sh; fi || exit 2

TMP=$(mktemp -d "${TMPDIR:-/tmp}/pzip_tests.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

PASS=0
FAIL=0
pass() { PASS=$((PASS + 1)); printf '  PASS  %s\n' "$1"; }
fail() { FAIL=$((FAIL + 1)); printf '  FAIL  %s\n' "$1"; }
section() { printf '\n== %s\n' "$1"; }

# Hex dump of a file (no addresses, no line breaks) for exact-byte checks.
hex() { od -An -v -tx1 "$1" | tr -d ' \n'; }

# Little-endian 4-byte int as hex (the record count on x86/ARM).
le32() { printf '%02x%02x%02x%02x' $(($1 & 255)) $(($1 >> 8 & 255)) $(($1 >> 16 & 255)) $(($1 >> 24 & 255)); }

# check NAME "VARIANTS" FILE...
#   VARIANTS is a '|'-separated list of environment settings; an empty entry
#   means "defaults". wzip's output is the reference and is computed once.
check() {
    local name=$1 variants=$2
    shift 2
    local ref=$TMP/ref.z out=$TMP/out.z
    if ! "$WZIP" "$@" > "$ref"; then
        fail "$name: wzip failed"
        return
    fi
    local v
    IFS='|' read -r -a vlist <<< "$variants"
    [[ $variants == *'|' || -z $variants ]] && vlist+=("")  # read drops a trailing empty field
    for v in "${vlist[@]}"; do
        local label="$name [${v:-defaults}]"
        # shellcheck disable=SC2086  # $v is deliberately word-split
        env $v "$PZIP" "$@" > "$out" 2> "$TMP/err"
        local st=$?
        if [[ $st -ne 0 ]]; then
            fail "$label: pzip exit status $st: $(head -c 300 "$TMP/err")"
        elif ! cmp -s "$out" "$ref"; then
            fail "$label: output differs from wzip ($(cmp "$out" "$ref" 2>&1 | head -1))"
        elif ! "$UNZIP" "$out" | cmp -s - <(cat "$@"); then
            fail "$label: unzip(pzip) != original input"
        else
            pass "$label"
        fi
    done
}

# Configurations. PZIP_CHUNK=7 makes thousands of tiny jobs, so most chunk
# boundaries fall inside runs and the workers finish wildly out of order.
TINY="|PZIP_THREADS=1|PZIP_THREADS=2|PZIP_CHUNK=1|PZIP_CHUNK=2 PZIP_THREADS=3|PZIP_CHUNK=7|PZIP_CHUNK=7 PZIP_THREADS=16"
MEDIUM="|PZIP_THREADS=1|PZIP_THREADS=3|PZIP_CHUNK=7 PZIP_THREADS=4|PZIP_CHUNK=4099"
BOUNDARY="|PZIP_THREADS=1|PZIP_CHUNK=4099|PZIP_CHUNK=1048575"

section "exact output bytes (independent of wzip)"
"$PZIP" "$D/example.txt" > "$TMP/o.z"
want="$(le32 4)61$(le32 3)62"
[[ $(hex "$TMP/o.z") == "$want" ]] && pass "aaaabbb -> [4]a[3]b (10 bytes)" \
    || fail "aaaabbb: got $(hex "$TMP/o.z"), want $want"

want="$(le32 1100003)61"
"$PZIP" "$D/repeated.txt" > "$TMP/o.z"
[[ $(hex "$TMP/o.z") == "$want" ]] && pass "1,100,003 x 'a' over 2 chunks -> ONE record" \
    || fail "repeated.txt: got $(hex "$TMP/o.z"), want $want"
PZIP_CHUNK=7 "$PZIP" "$D/repeated.txt" > "$TMP/o.z"
[[ $(hex "$TMP/o.z") == "$want" ]] && pass "1,100,003 x 'a' over 157,144 chunks of 7 bytes -> ONE record" \
    || fail "repeated.txt (PZIP_CHUNK=7): got $(hex "$TMP/o.z"), want $want"

PZIP_CHUNK=7 "$PZIP" "$D/split_a.txt" "$D/split_b.txt" "$D/empty.txt" \
    "$D/split_c.txt" "$D/split_d.txt" > "$TMP/o.z"
want="$(le32 300700)78$(le32 400301)79"
[[ $(hex "$TMP/o.z") == "$want" ]] && pass "runs merged across 5 files (incl. an empty one)" \
    || fail "split files: got $(hex "$TMP/o.z"), want $want"

"$PZIP" "$D/empty.txt" > "$TMP/o.z"
[[ ! -s $TMP/o.z ]] && pass "empty file -> empty output" || fail "empty file: output not empty"

section "tiny inputs"
check "example"      "$TINY" "$D/example.txt"
check "one byte"     "$TINY" "$D/one_byte.txt"
check "small text"   "$TINY" "$D/small.txt"
check "source text"  "$TINY" "$D/source.txt"
check "two empties"  ""      "$D/empty.txt" "$D/empty2.txt"
check "100 x 1 byte" "|PZIP_THREADS=1|PZIP_THREADS=7" $(for _ in $(seq 100); do echo "$D/one_byte.txt"; done)

section "medium inputs (default 1 MiB chunks and tiny chunks)"
check "repeated char"  "$MEDIUM" "$D/repeated.txt"
check "random bytes"   "$MEDIUM" "$D/random.bin"
check "long runs"      "$MEDIUM" "$D/runs.bin"
check "short runs"     "$MEDIUM" "$D/short_runs.bin"
check "split files"    "$MEDIUM" "$D/split_a.txt" "$D/split_b.txt" "$D/empty.txt" \
                                 "$D/split_c.txt" "$D/split_d.txt"

section "chunk-boundary sizes"
check "1 MiB - 1"      "$BOUNDARY" "$D/mib_minus1.bin"
check "1 MiB"          "$BOUNDARY" "$D/mib_exact.bin"
check "1 MiB + 1"      "$BOUNDARY" "$D/mib_plus1.bin"
check "run ends on chunk boundary" "$BOUNDARY" "$D/boundary_exact.txt"

section "many files at once"
check "mixed 15 files" "|PZIP_THREADS=1|PZIP_THREADS=5|PZIP_CHUNK=4099|PZIP_CHUNK=65537" \
    "$D/example.txt" "$D/empty.txt" "$D/one_byte.txt" "$D/repeated.txt" \
    "$D/random.bin" "$D/runs.bin" "$D/empty2.txt" "$D/short_runs.bin" \
    "$D/small.txt" "$D/source.txt" "$D/split_a.txt" "$D/split_b.txt" \
    "$D/split_c.txt" "$D/split_d.txt" "$D/boundary_exact.txt"
check "same file 3x (run spans files)" "|PZIP_CHUNK=4099" \
    "$D/repeated.txt" "$D/repeated.txt" "$D/repeated.txt"

if [[ $QUICK -eq 0 ]]; then
    section "large input ($(($(stat -c %s "$D/large.bin") / 1000000)) MB)"
    check "large.bin" "|PZIP_THREADS=1|PZIP_THREADS=4|PZIP_CHUNK=65536" "$D/large.bin"
    check "large.bin + repeated + large.bin" "" "$D/large.bin" "$D/repeated.txt" "$D/large.bin"
fi

section "stress: 20 runs with 11-byte chunks and 16 threads"
"$WZIP" "$D/source.txt" "$D/split_b.txt" "$D/example.txt" "$D/one_byte.txt" > "$TMP/ref.z"
bad=0
for i in $(seq 20); do
    PZIP_CHUNK=11 PZIP_THREADS=16 "$PZIP" "$D/source.txt" "$D/split_b.txt" \
        "$D/example.txt" "$D/one_byte.txt" > "$TMP/o.z" || bad=1
    cmp -s "$TMP/o.z" "$TMP/ref.z" || bad=1
done
[[ $bad -eq 0 ]] && pass "20/20 identical" || fail "stress: some runs differed"

section "-t flag"
"$WZIP" "$D/runs.bin" > "$TMP/ref.z"
for t in 1 3 8; do
    PZIP_CHUNK=1000 "$PZIP" -t "$t" "$D/runs.bin" > "$TMP/o.z" && cmp -s "$TMP/o.z" "$TMP/ref.z" \
        && pass "-t $t" || fail "-t $t"
done

section "error handling"
# expect_status NAME EXPECTED_STATUS COMMAND...: the exit status must match.
# stdout/stderr are kept in $TMP/out and $TMP/err for follow-up checks.
expect_status() {
    local name=$1 want=$2
    shift 2
    "$@" > "$TMP/out" 2> "$TMP/err"
    local st=$?
    if [[ $st -ne $want ]]; then
        fail "$name: exit status $st, expected $want"
    else
        pass "$name (exit $st)"
    fi
}
"$PZIP" > "$TMP/out" 2> /dev/null
st=$?
[[ $st -eq 1 && $(cat "$TMP/out") == "pzip: file1 [file2 ...]" ]] \
    && pass "no arguments -> usage on stdout (exit 1)" \
    || fail "no arguments: status $st, stdout '$(cat "$TMP/out")'"

expect_status "missing file" 1 "$PZIP" /nonexistent/file
[[ -s $TMP/err ]] && pass "missing file -> message on stderr" || fail "missing file: no stderr message"
expect_status "missing file after a valid one" 1 "$PZIP" "$D/runs.bin" /nonexistent/file
[[ ! -s $TMP/out ]] && pass "missing file -> no partial output" || fail "missing file: partial output written"
expect_status "directory as input" 1 "$PZIP" "$D"
if [[ $(id -u) -ne 0 ]]; then
    cp "$D/small.txt" "$TMP/noread.txt" && chmod 000 "$TMP/noread.txt"
    expect_status "unreadable file" 1 "$PZIP" "$TMP/noread.txt"
fi
expect_status "PZIP_CHUNK=0"        1 env PZIP_CHUNK=0 "$PZIP" "$D/small.txt"
expect_status "PZIP_CHUNK=abc"      1 env PZIP_CHUNK=abc "$PZIP" "$D/small.txt"
expect_status "PZIP_THREADS=-3"     1 env PZIP_THREADS=-3 "$PZIP" "$D/small.txt"
expect_status "-t 0"                1 "$PZIP" -t 0 "$D/small.txt"
expect_status "only empty files"    0 "$PZIP" "$D/empty.txt" "$D/empty2.txt"

section "archive mode (-r): folders and separate files"
A=$TMP/arc
mkdir -p "$A/src/myfolder/sub/deeper" "$A/src/myfolder/empty_dir" "$A/other"
cp "$D/small.txt" "$D/empty.txt" "$A/src/myfolder/"
cp "$D/random.bin" "$A/src/myfolder/sub/"
cp "$D/runs.bin" "$D/repeated.txt" "$A/src/myfolder/sub/deeper/"
printf 'xxxx' > "$A/src/myfolder/sub/a.txt"     # a run that continues into the
printf 'xxyy' > "$A/src/myfolder/sub/b.txt"     # next file must NOT be merged
printf 'hi'   > "$A/src/myfolder/name with spaces.txt"
printf '#!/bin/sh\necho hi\n' > "$A/src/myfolder/run.sh" && chmod 755 "$A/src/myfolder/run.sh"
printf 'other' > "$A/other/a.txt"

# exact bytes for one small file: magic, version, header, records, end marker
"$PZIP" -r "$D/example.txt" > "$TMP/o.pz"
mode=$((8#$(stat -c %a "$D/example.txt")))
want="000000005"0"5a415201"46$(le32 $mode)0b00$(printf 'example.txt' | od -An -tx1 | tr -d ' \n')"0700000000000000$(le32 4)61$(le32 3)62"45
[[ $(hex "$TMP/o.pz") == "$want" ]] && pass "archive bytes for example.txt" \
    || fail "archive bytes: got $(hex "$TMP/o.pz"), want $want"

# Round trip of a whole folder; every variant must give the SAME archive.
first=""
for v in "" "PZIP_THREADS=1" "PZIP_CHUNK=7 PZIP_THREADS=16" "PZIP_CHUNK=4099 PZIP_THREADS=3"; do
    label="folder round trip [${v:-defaults}]"
    rm -rf "$A/out" && mkdir "$A/out"
    # shellcheck disable=SC2086
    if ! env $v "$PZIP" -r "$A/src/myfolder" > "$A/t.pz" 2> "$TMP/err"; then
        fail "$label: pzip -r failed: $(head -c 300 "$TMP/err")"
    elif ! "$UNZIP" -d "$A/out" "$A/t.pz" > /dev/null 2> "$TMP/err"; then
        fail "$label: unzip failed: $(head -c 300 "$TMP/err")"
    elif ! diff -r "$A/src/myfolder" "$A/out/myfolder" > "$TMP/diff" 2>&1; then
        fail "$label: extracted folder differs: $(head -3 "$TMP/diff")"
    elif [[ -n $first ]] && ! cmp -s "$A/t.pz" "$first"; then
        fail "$label: archive differs from the default run"
    else
        pass "$label"
    fi
    [[ -z $first ]] && cp "$A/t.pz" "$A/first.pz" && first=$A/first.pz
done
[[ -x $A/out/myfolder/run.sh ]] && pass "permissions kept (run.sh executable)" \
    || fail "run.sh lost its executable bit"
[[ -d $A/out/myfolder/empty_dir ]] && pass "empty folder restored" || fail "empty folder missing"

# Several files -> one archive -> separate files again
rm -rf "$A/out2"
if "$PZIP" -r "$A/src/myfolder/sub/a.txt" "$A/src/myfolder/sub/b.txt" "$D/random.bin" > "$A/f.pz" \
    && "$UNZIP" -d "$A/out2" "$A/f.pz" > /dev/null \
    && cmp -s "$A/out2/a.txt" "$A/src/myfolder/sub/a.txt" \
    && cmp -s "$A/out2/b.txt" "$A/src/myfolder/sub/b.txt" \
    && cmp -s "$A/out2/random.bin" "$D/random.bin"; then
    pass "3 files -> 1 archive -> 3 separate files"
else
    fail "separate files round trip"
fi

if [[ $QUICK -eq 0 ]]; then
    rm -rf "$A/out3"
    "$PZIP" -r "$D/large.bin" "$D/repeated.txt" > "$A/big.pz" && "$UNZIP" -d "$A/out3" "$A/big.pz" > /dev/null \
        && cmp -s "$A/out3/large.bin" "$D/large.bin" && cmp -s "$A/out3/repeated.txt" "$D/repeated.txt" \
        && pass "large.bin + repeated.txt archive round trip" || fail "large archive round trip"
fi

"$UNZIP" -l "$A/first.pz" > "$TMP/list"
grep -q '  myfolder/sub/deeper/runs.bin$' "$TMP/list" && grep -q '  myfolder/empty_dir/$' "$TMP/list" \
    && pass "-l lists files and folders" || fail "-l output: $(head -5 "$TMP/list")"
expect_status "-l on a plain stream" 1 "$UNZIP" -l "$TMP/o.z"

# Overwriting needs -o
expect_status "existing file is not overwritten" 1 "$UNZIP" -d "$A/out" "$A/first.pz"
grep -q 'already exists' "$TMP/err" && pass "... and says why" || fail "no 'already exists' message"
expect_status "-o overwrites" 0 "$UNZIP" -o -d "$A/out" "$A/first.pz"

# "." stores the folder's contents without a prefix and never the archive itself
(cd "$A/src/myfolder/sub" && "$OLDPWD/$PZIP" -r . > self.pz 2> "$TMP/err")
"$UNZIP" -l "$A/src/myfolder/sub/self.pz" > "$TMP/list"
grep -q '  a.txt$' "$TMP/list" && ! grep -q 'self.pz' "$TMP/list" && grep -q 'archive being written' "$TMP/err" \
    && pass "'pzip -r . > x.pz' skips x.pz" || fail "self-archive: $(cat "$TMP/err")"
rm -f "$A/src/myfolder/sub/self.pz"

# Symbolic links inside a folder are skipped with a warning
mkdir -p "$A/links" && printf 'data' > "$A/links/real.txt" && ln -sf /etc/passwd "$A/links/link"
"$PZIP" -r "$A/links" > "$A/l.pz" 2> "$TMP/err"
"$UNZIP" -l "$A/l.pz" > "$TMP/list"
grep -q 'skipping' "$TMP/err" && ! grep -q 'links/link' "$TMP/list" && grep -q 'links/real.txt' "$TMP/list" \
    && pass "symbolic link skipped with a warning" || fail "symlink handling"

expect_status "two inputs with the same name" 1 "$PZIP" -r "$A/src/myfolder/sub/a.txt" "$A/other/a.txt"
expect_status "missing input in -r mode" 1 "$PZIP" -r "$A/src/myfolder" /nonexistent
[[ ! -s $TMP/out ]] && pass "-r: no partial output on error" || fail "-r: partial output written"
head -c -3 "$A/first.pz" > "$A/trunc.pz"
expect_status "truncated archive" 1 "$UNZIP" -d "$A/out_t" "$A/trunc.pz"

# Crafted archives: names that try to escape the destination folder
craft() {   # craft NAME OUT: one 'F' entry called NAME holding "x"
    { printf '\0\0\0\0PZAR\1F\244\1\0\0'
      printf "\\$(printf %03o ${#1})\\0"
      printf '%s' "$1"
      printf '\1\0\0\0\0\0\0\0\1\0\0\0xE'; } > "$2"
}
mkdir -p "$A/jail"
craft "ok.txt" "$A/ok.pz"
"$UNZIP" -d "$A/jail" "$A/ok.pz" > /dev/null && [[ $(cat "$A/jail/ok.txt") == x ]] \
    && pass "hand-made archive extracts (the crafting helper is correct)" || fail "crafted ok.pz"
for evil in "../evil.txt" "a/../../evil.txt" "$A/evil_abs.txt" "./x" "a//b"; do
    craft "$evil" "$A/evil.pz"
    expect_status "refuses name '$evil'" 1 "$UNZIP" -d "$A/jail" "$A/evil.pz"
done
[[ ! -e $A/evil.txt && ! -e $A/evil_abs.txt ]] && pass "nothing written outside the folder" \
    || fail "a file escaped the destination folder"
mkdir -p "$A/victim" "$A/out4" && ln -sfn "$A/victim" "$A/out4/myfolder"
expect_status "does not write through a symlinked folder" 1 "$UNZIP" -d "$A/out4" "$A/first.pz"
[[ -z $(ls -A "$A/victim") ]] && pass "symlink target left untouched" || fail "wrote through a symlink"

printf '\n%d passed, %d failed\n' "$PASS" "$FAIL"
[[ $FAIL -eq 0 ]]
