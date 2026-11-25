/*
 * wzip.c - simple single-threaded reference RLE compressor.
 *
 * WHY THIS EXISTS
 *   This is the "known good" baseline. pzip's output must be byte-for-byte
 *   identical to wzip's output for the same input files, and the test suite
 *   checks exactly that with `cmp`.
 *
 *   It is deliberately self-contained: it shares NO code with pzip and even
 *   reads its input differently (stdio fread instead of mmap). A bug in pzip's
 *   RLE code therefore cannot hide by also being present in the reference.
 *
 * OUTPUT FORMAT (one record per run)
 *   [4-byte native-endian int: run length][1 byte: the character]
 *   "aaaabbb"  ->  [4]['a'][3]['b']   (10 bytes)
 *
 * MULTIPLE FILES
 *   All input files are treated as ONE continuous stream, exactly as if you
 *   ran `cat f1 f2 | wzip`. A run that continues from the end of f1 into the
 *   start of f2 is therefore written as a single record.
 *
 * VERY LONG RUNS
 *   The count field is a signed int, so a run longer than INT_MAX
 *   (2,147,483,647 bytes) is written as several records of at most INT_MAX
 *   each. pzip uses exactly the same rule, so outputs still match.
 *
 * Usage: ./wzip file1 [file2 ...] > out.z
 */
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define IN_BUF_SIZE  (1 << 16) /* 64 KiB read buffer                      */
#define OUT_BUF_SIZE (1 << 20) /* 1 MiB stdout buffer (fewer write calls) */

static unsigned char in_buf[IN_BUF_SIZE];
static char out_buf[OUT_BUF_SIZE];

/*
 * Write one run as one or more records. Returns 0 on success, -1 on a write
 * error. `count` is 64-bit because a run can span many files and exceed
 * INT_MAX in total; it is split into INT_MAX-sized pieces.
 */
static int write_run(unsigned char ch, uint64_t count)
{
    while (count > 0) {
        int piece = count > (uint64_t)INT_MAX ? INT_MAX : (int)count;
        if (fwrite(&piece, sizeof piece, 1, stdout) != 1 ||
            fwrite(&ch, 1, 1, stdout) != 1)
            return -1;
        count -= (uint64_t)piece;
    }
    return 0;
}

int main(int argc, char *argv[])
{
    if (argc < 2) {
        printf("wzip: file1 [file2 ...]\n");
        return 1;
    }
    setvbuf(stdout, out_buf, _IOFBF, sizeof out_buf);

    /* The run currently being counted. count == 0 means "no run yet".
     * This state deliberately survives from one file to the next. */
    unsigned char cur = 0;
    uint64_t count = 0;

    for (int i = 1; i < argc; i++) {
        FILE *f = fopen(argv[i], "rb");
        if (f == NULL) {
            fprintf(stderr, "wzip: cannot open file '%s': %s\n", argv[i],
                    strerror(errno));
            return 1;
        }

        size_t n;
        while ((n = fread(in_buf, 1, sizeof in_buf, f)) > 0) {
            for (size_t k = 0; k < n; k++) {
                if (count > 0 && in_buf[k] == cur) {
                    count++;                    /* run continues */
                } else {
                    if (count > 0 && write_run(cur, count) != 0)
                        goto write_error;
                    cur = in_buf[k];            /* start a new run */
                    count = 1;
                }
            }
        }
        if (ferror(f)) {                        /* e.g. argv[i] is a directory */
            fprintf(stderr, "wzip: error reading '%s': %s\n", argv[i],
                    strerror(errno));
            fclose(f);
            return 1;
        }
        fclose(f);
    }

    /* Flush the final run (it never saw a different character after it). */
    if (count > 0 && write_run(cur, count) != 0)
        goto write_error;
    if (fflush(stdout) != 0)
        goto write_error;
    return 0;

write_error:
    fprintf(stderr, "wzip: write error: %s\n", strerror(errno));
    return 1;
}
