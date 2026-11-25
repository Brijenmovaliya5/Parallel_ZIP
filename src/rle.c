/*
 * rle.c - run-length encoding of one chunk into a dynamically growing buffer.
 *
 * This is the CPU-heavy part of pzip and the part that runs in parallel:
 * every worker thread calls rle_encode() on its own chunk, writing into its
 * own private buffer, so no locking is needed here at all.
 */
#include "rle.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

/* First allocation size. The buffer then doubles whenever it fills up, so
 * appending a record costs amortised O(1) and repetitive (highly compressible)
 * chunks never pay for the 5x worst case up front. */
#define RLE_INITIAL_CAP 4096

void rle_buf_init(rle_buf_t *b)
{
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

void rle_buf_free(rle_buf_t *b)
{
    free(b->data);
    rle_buf_init(b);
}

/* Make sure at least `extra` more bytes fit. Returns 0 or -1 (out of memory). */
static int buf_reserve(rle_buf_t *b, size_t extra)
{
    if (b->cap - b->len >= extra)
        return 0;

    size_t new_cap = b->cap ? b->cap : RLE_INITIAL_CAP;
    while (new_cap - b->len < extra)
        new_cap *= 2;      /* cannot overflow: sizes are bounded by 5 GiB */

    unsigned char *p = realloc(b->data, new_cap);
    if (p == NULL)
        return -1;         /* old buffer is still valid and still owned by b */
    b->data = p;
    b->cap = new_cap;
    return 0;
}

/* Store one record at the end of the buffer (capacity already reserved). */
static void put_record(rle_buf_t *b, int count, unsigned char ch)
{
    /* memcpy, not *(int *)p = count: records are 5 bytes, so the int is
     * usually not 4-byte aligned and a direct store would be undefined
     * behaviour. Compilers turn this memcpy into a single mov anyway. */
    memcpy(b->data + b->len, &count, sizeof count);
    b->data[b->len + sizeof count] = ch;
    b->len += RLE_RECORD_SIZE;
}

int rle_encode(const unsigned char *in, size_t n, rle_buf_t *out)
{
    if (n > RLE_MAX_CHUNK) {
        errno = EINVAL;
        return -1;
    }

    size_t i = 0;
    while (i < n) {
        unsigned char ch = in[i];

        /* Scan forward to the end of this run. */
        size_t j = i + 1;
        while (j < n && in[j] == ch)
            j++;

        if (buf_reserve(out, RLE_RECORD_SIZE) != 0)
            return -1;
        /* j - i <= n <= RLE_MAX_CHUNK < INT_MAX, so the cast is safe and the
         * whole run always fits in a single record. */
        put_record(out, (int)(j - i), ch);

        i = j;                                    /* next run starts here */
    }
    return 0;
}

size_t rle_num_records(const rle_buf_t *b)
{
    return b->len / RLE_RECORD_SIZE;
}

rle_run_t rle_get_record(const rle_buf_t *b, size_t i)
{
    const unsigned char *p = b->data + i * RLE_RECORD_SIZE;
    int count;
    memcpy(&count, p, sizeof count);
    rle_run_t run = { .ch = p[sizeof count], .count = (uint64_t)count };
    return run;
}

int rle_write_run(FILE *out, rle_run_t run)
{
    while (run.count > 0) {
        int piece = run.count > (uint64_t)INT_MAX ? INT_MAX : (int)run.count;
        if (fwrite(&piece, sizeof piece, 1, out) != 1 ||
            fwrite(&run.ch, 1, 1, out) != 1)
            return -1;
        run.count -= (uint64_t)piece;
    }
    return 0;
}
