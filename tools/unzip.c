/*
 * unzip.c - decompressor for the pzip / wzip RLE format.
 *
 * Reads records of the form
 *     [4-byte native-endian int count][1 byte character]
 * from each input file in turn and writes `count` copies of the character to
 * stdout. The tests use it to prove the round trip:
 *     unzip(pzip(x)) == x
 *
 * Note: always run it as ./unzip - the system's /usr/bin/unzip is an
 * unrelated program for .zip archives.
 *
 * Usage: ./unzip file1.z [file2.z ...] > original
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define RECORD_SIZE   (sizeof(int) + 1)        /* 5 bytes                     */
#define IN_RECORDS    8192                     /* records per fread           */
#define OUT_BLOCK     (1 << 16)                /* bytes per fwrite for a run  */
#define OUT_BUF_SIZE  (1 << 20)

/* Read buffer: room for IN_RECORDS records plus a partial record that was
 * split across two fread calls and carried over to the next read. */
static unsigned char in_buf[RECORD_SIZE * IN_RECORDS + RECORD_SIZE];
static unsigned char block[OUT_BLOCK];
static char out_buf[OUT_BUF_SIZE];

/* Write `count` copies of `ch` to stdout. Returns 0 on success, -1 on error. */
static int emit_run(unsigned char ch, int count)
{
    if (count == 1)                            /* common case: no memset */
        return putchar(ch) == EOF ? -1 : 0;

    size_t remaining = (size_t)count;
    size_t fill = remaining < sizeof block ? remaining : sizeof block;
    memset(block, ch, fill);
    while (remaining > 0) {
        size_t n = remaining < fill ? remaining : fill;
        if (fwrite(block, 1, n, stdout) != n)
            return -1;
        remaining -= n;
    }
    return 0;
}

/* Decode one compressed file. Returns 0 on success, 1 on any error. */
static int decode_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        fprintf(stderr, "unzip: cannot open file '%s': %s\n", path,
                strerror(errno));
        return 1;
    }

    size_t have = 0;   /* bytes currently in in_buf (always < RECORD_SIZE
                          between iterations: the carried-over partial record) */
    size_t n;
    while ((n = fread(in_buf + have, 1, sizeof in_buf - have, f)) > 0) {
        have += n;
        size_t whole = have - have % RECORD_SIZE;   /* complete records only */

        for (size_t off = 0; off < whole; off += RECORD_SIZE) {
            int count;
            memcpy(&count, in_buf + off, sizeof count); /* may be unaligned */
            unsigned char ch = in_buf[off + sizeof count];
            if (count <= 0) {
                fprintf(stderr, "unzip: '%s': corrupt record (count %d)\n",
                        path, count);
                fclose(f);
                return 1;
            }
            if (emit_run(ch, count) != 0) {
                fprintf(stderr, "unzip: write error: %s\n", strerror(errno));
                fclose(f);
                return 1;
            }
        }
        /* Move the trailing partial record (0..4 bytes) to the front. */
        memmove(in_buf, in_buf + whole, have - whole);
        have -= whole;
    }

    int status = 0;
    if (ferror(f)) {
        fprintf(stderr, "unzip: error reading '%s': %s\n", path, strerror(errno));
        status = 1;
    } else if (have != 0) {
        fprintf(stderr, "unzip: '%s': truncated input (%zu stray bytes)\n",
                path, have);
        status = 1;
    }
    fclose(f);
    return status;
}

int main(int argc, char *argv[])
{
    if (argc < 2) {
        printf("unzip: file1 [file2 ...]\n");
        return 1;
    }
    setvbuf(stdout, out_buf, _IOFBF, sizeof out_buf);

    for (int i = 1; i < argc; i++)
        if (decode_file(argv[i]) != 0)
            return 1;

    if (fflush(stdout) != 0) {
        fprintf(stderr, "unzip: write error: %s\n", strerror(errno));
        return 1;
    }
    return 0;
}
