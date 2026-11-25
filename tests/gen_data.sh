#!/usr/bin/env bash
#
# gen_data.sh - generate the test inputs in tests/data/.
#
# usage: tests/gen_data.sh [--quick]
#   --quick   only the small/medium inputs (skip the 200 MB+ large.bin)
#   LARGE_MB  size of large.bin in MB (default 210)
#
# Idempotent: inputs that already exist are not regenerated.
#
# Inputs and what each one is for
#   example.txt        "aaaabbb" - the example from the spec (exact bytes known)
#   empty*.txt         0-byte files: must contribute nothing
#   one_byte.txt       smallest non-empty input
#   small.txt          short text
#   source.txt         real text (this project's own source code)
#   repeated.txt       ONE character repeated: one run spanning every chunk
#                      boundary -> tests boundary merging
#   random.bin         random bytes: RLE worst case (5x larger), NUL/high bytes
#   runs.bin           long random runs (compressible)
#   short_runs.bin     very short runs (lots of records)
#   mib_*.bin          1 MiB - 1, 1 MiB, 1 MiB + 1: around the default chunk size
#   boundary_exact.txt a run that ends exactly on the 1 MiB chunk boundary
#   split_[a-d].txt    runs that continue from one FILE into the next
#   large.bin          200 MB+ mixed data (long runs, short runs, random)
set -euo pipefail
cd "$(dirname "$0")"
export LC_ALL=C          # byte semantics for awk/tr, no locale surprises

D=data
QUICK=0
[[ ${1:-} == --quick ]] && QUICK=1
LARGE_MB=${LARGE_MB:-210}
mkdir -p "$D"

# runs BYTES SEED MAXRUN: random-length runs (1..MAXRUN) of random letters.
# Deterministic for a given seed. Neighbouring runs may pick the same letter,
# which simply makes a longer run - good, that is realistic too.
runs() {
    awk -v n="$1" -v seed="$2" -v maxrun="$3" 'BEGIN {
        srand(seed)
        letters = "abcdefghijklmnopqrstuvwxyz"
        for (k = 1; k <= 26; k++) {            # one long string per letter
            s = substr(letters, k, 1)
            while (length(s) < maxrun) s = s s
            run[k] = s
        }
        total = 0
        while (total < n) {
            len = int(rand() * maxrun) + 1
            if (len > n - total) len = n - total
            printf "%s", substr(run[int(rand() * 26) + 1], 1, len)
            total += len
        }
    }'
}

# repeat_char CHAR COUNT: COUNT copies of CHAR.
repeat_char() {
    head -c "$2" /dev/zero | tr '\0' "$1"
}

if [[ ! -f $D/.small_done ]]; then
    echo "gen_data: generating small/medium inputs in tests/data/"
    : > "$D/empty.txt"
    : > "$D/empty2.txt"
    printf 'a' > "$D/one_byte.txt"
    printf 'aaaabbb' > "$D/example.txt"
    printf 'Hello, world!\nThis line has some runs: aaaa bbbb    cccccc!!!\n\n\n' > "$D/small.txt"
    cat ../src/*.c ../include/*.h ../tools/*.c > "$D/source.txt"

    repeat_char a 1100003 > "$D/repeated.txt"        # > 1 MiB: 2 default chunks
    head -c 1100000 /dev/urandom > "$D/random.bin"
    runs 1200000 1 2000 > "$D/runs.bin"
    runs 600000 2 6 > "$D/short_runs.bin"

    head -c 1048575 "$D/runs.bin" > "$D/mib_minus1.bin"
    head -c 1048576 "$D/runs.bin" > "$D/mib_exact.bin"
    head -c 1048577 "$D/runs.bin" > "$D/mib_plus1.bin"
    { repeat_char a 1048576; repeat_char b 10; } > "$D/boundary_exact.txt"

    # x-run: split_a -> split_b ; y-run: split_b -> (empty file) -> split_c -> split_d
    repeat_char x 300000 > "$D/split_a.txt"
    { repeat_char x 700; repeat_char y 300; } > "$D/split_b.txt"
    repeat_char y 400000 > "$D/split_c.txt"
    printf 'y' > "$D/split_d.txt"

    touch "$D/.small_done"
fi

if [[ $QUICK -eq 0 && ! -f $D/large.bin ]]; then
    echo "gen_data: generating large.bin (~${LARGE_MB} MB) ..."
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    runs 3000017 11 4096 > "$tmp/A"          # long runs (very compressible)
    runs 1000003 12 8 > "$tmp/B"             # short runs
    head -c 100003 /dev/urandom > "$tmp/C"   # incompressible
    block=$((3000017 + 1000003 + 100003))
    reps=$(((LARGE_MB * 1000000 + block - 1) / block))
    for ((i = 0; i < reps; i++)); do
        cat "$tmp/A" "$tmp/B" "$tmp/C"
    done > "$D/large.bin.part"
    mv "$D/large.bin.part" "$D/large.bin"
    echo "gen_data: large.bin is $(stat -c %s "$D/large.bin") bytes"
fi
