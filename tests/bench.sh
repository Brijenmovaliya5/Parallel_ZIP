#!/usr/bin/env bash
#
# bench.sh - time wzip (single-threaded reference) against pzip with
#            1, 2, 4, 8, ... threads, and pzip with different chunk sizes.
#
# usage: tests/bench.sh [FILE] [RUNS]
#   FILE     input file (default tests/data/large.bin, generated if missing)
#   RUNS     repetitions per configuration; the BEST (minimum) wall time is
#            reported, which filters out noise from other processes (default 5)
#   THREADS  thread counts to try (default "1 2 4 8 <nproc>")
#
# Output goes to /dev/null so we measure compression, not disk speed. The
# input is read once before timing so every run hits the page cache.
set -euo pipefail
cd "$(dirname "$0")/.."
export LC_ALL=C

FILE=${1:-tests/data/large.bin}
RUNS=${2:-5}
NPROC=$(nproc)
THREADS=${THREADS:-$(printf '%s\n' 1 2 4 8 "$NPROC" | sort -nu | tr '\n' ' ')}

[[ -x ./pzip && -x ./wzip ]] || { echo "bench: run 'make' first"; exit 2; }
[[ -f $FILE ]] || tests/gen_data.sh

# Sanity check before timing anything: the outputs must be identical.
if ! cmp -s <(./pzip "$FILE") <(./wzip "$FILE"); then
    echo "bench: pzip and wzip outputs differ - not benchmarking a broken build"
    exit 1
fi

# best_ns CMD...: best wall-clock time in nanoseconds over RUNS runs.
best_ns() {
    local best="" t0 t1
    for ((r = 0; r < RUNS; r++)); do
        t0=$(date +%s%N)
        "$@" > /dev/null
        t1=$(date +%s%N)
        if [[ -z $best || $((t1 - t0)) -lt $best ]]; then best=$((t1 - t0)); fi
    done
    echo "$best"
}

size=$(stat -c %s "$FILE")
out_size=$(./pzip "$FILE" | wc -c)
cpu=$(lscpu 2>/dev/null | sed -n 's/^Model name: *//p' | head -1)
cat "$FILE" > /dev/null                      # warm the page cache

echo "Input : $FILE ($size bytes -> $out_size bytes compressed, ratio $(awk -v a="$out_size" -v b="$size" 'BEGIN{printf "%.3f", a/b}'))"
echo "CPU   : ${cpu:-unknown}, $NPROC logical CPUs (get_nprocs)"
echo "Runs  : best of $RUNS, output to /dev/null"
echo

base=$(best_ns ./wzip "$FILE")             # reference: single-threaded wzip
one=$(best_ns ./pzip -t 1 "$FILE")          # pzip with ONE thread

# "vs wzip" = total gain; "vs pzip -t 1" = gain from parallelism alone
# (pzip -t 1 already beats wzip because of mmap + a tighter inner loop).
row() {  # row PROGRAM THREADS NS
    awk -v p="$1" -v t="$2" -v ns="$3" -v base="$base" -v one="$one" -v size="$size" 'BEGIN {
        s = ns / 1e9
        printf "| %-16s | %7s | %8.3f | %6.0f | %6.2fx | %11.2fx |\n", p, t, s, size / 1e6 / s, base / ns, one / ns
    }'
}
header() {
    echo "| Program          | $1 | Time (s) |   MB/s | vs wzip | vs pzip -t 1 |"
    echo "|------------------|---------|----------|--------|---------|--------------|"
}
header "Threads"
row "wzip (reference)" 1 "$base"
for t in $THREADS; do
    if [[ $t -eq 1 ]]; then ns=$one; else ns=$(best_ns ./pzip -t "$t" "$FILE"); fi
    row "pzip" "$t" "$ns"
done

echo
echo "Chunk-size trade-off (pzip, $NPROC threads):"
echo
header "Chunk  "
for c in 4096 65536 1048576 16777216; do
    label=$(awk -v c="$c" 'BEGIN { if (c >= 1048576) printf "%d MiB", c / 1048576; else printf "%d KiB", c / 1024 }')
    row "pzip" "$label" "$(best_ns env PZIP_CHUNK="$c" ./pzip "$FILE")"
done
