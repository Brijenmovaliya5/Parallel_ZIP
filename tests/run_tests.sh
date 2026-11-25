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

printf '\n%d passed, %d failed\n' "$PASS" "$FAIL"
[[ $FAIL -eq 0 ]]
