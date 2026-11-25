/*
 * rle.h - run-length encoding of one chunk into a growable memory buffer.
 *
 * Output format, one RECORD per run:
 *
 *     +----------------------------+-----------+
 *     | count: native int (4 bytes)| char (1 B)|
 *     +----------------------------+-----------+
 *
 *     "aaaabbb"  ->  [4]['a'][3]['b']   (10 bytes)
 *
 * The worker threads call rle_encode() on their chunk IN PARALLEL; the result
 * sits in a private rle_buf_t until it is that chunk's turn to be written.
 */
#ifndef PZIP_RLE_H
#define PZIP_RLE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Bytes in one record: sizeof(int) + 1 = 5 on every mainstream platform. */
#define RLE_RECORD_SIZE (sizeof(int) + 1)

/*
 * Largest input rle_encode() accepts (1 GiB). Because a chunk is smaller than
 * INT_MAX, every run INSIDE a chunk fits in one record. That gives an
 * invariant main.c relies on when merging chunk boundaries:
 *
 *     two neighbouring records of one chunk never hold the same character.
 */
#define RLE_MAX_CHUNK ((size_t)1 << 30)

/* Growable output buffer for one chunk. len is always a multiple of
 * RLE_RECORD_SIZE. */
typedef struct {
    unsigned char *data;
    size_t len;          /* bytes used      */
    size_t cap;          /* bytes allocated */
} rle_buf_t;

/*
 * A single run held in memory (not yet encoded). count is 64-bit because the
 * run carried between chunks can keep growing across many chunks/files and
 * exceed INT_MAX; rle_write_run() splits it when writing.
 */
typedef struct {
    unsigned char ch;
    uint64_t count;      /* 0 means "no run" */
} rle_run_t;

/* Initialise an empty buffer (no allocation yet). */
void rle_buf_init(rle_buf_t *b);

/* Release the buffer's memory and reset it to empty. */
void rle_buf_free(rle_buf_t *b);

/*
 * Append the RLE encoding of in[0..n) to `out`, growing it as needed.
 * Requires n <= RLE_MAX_CHUNK. Returns 0 on success, -1 on failure
 * (out of memory, or n too large).
 */
int rle_encode(const unsigned char *in, size_t n, rle_buf_t *out);

/* Number of records stored in the buffer. */
size_t rle_num_records(const rle_buf_t *b);

/* Decode record number i (0-based) of the buffer into a run. */
rle_run_t rle_get_record(const rle_buf_t *b, size_t i);

/*
 * Write one run to `out` as one or more records (runs longer than INT_MAX are
 * split into INT_MAX-sized pieces, exactly like the reference wzip).
 * Writing a run with count == 0 is a no-op. Returns 0 on success, -1 on a
 * write error.
 */
int rle_write_run(FILE *out, rle_run_t run);

#endif /* PZIP_RLE_H */
