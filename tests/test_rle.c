/*
 * test_rle.c - unit tests for src/rle.c (single-threaded).
 *
 * Covers: the exact byte format, empty / 1-byte input, buffer growth past the
 * initial capacity, binary data (NUL and high bytes), and splitting runs
 * longer than INT_MAX - something the end-to-end tests cannot reach without
 * a > 2 GiB input file.
 */
#include "rle.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                     \
        }                                                                   \
    } while (0)

static void test_example_bytes(void)
{
    rle_buf_t b;
    rle_buf_init(&b);
    CHECK(rle_encode((const unsigned char *)"aaaabbb", 7, &b) == 0);
    CHECK(b.len == 10);
    CHECK(rle_num_records(&b) == 2);

    /* Build the expected bytes portably (native int, then the char). */
    unsigned char expect[10];
    int four = 4, three = 3;
    memcpy(expect, &four, 4);
    expect[4] = 'a';
    memcpy(expect + 5, &three, 4);
    expect[9] = 'b';
    CHECK(memcmp(b.data, expect, 10) == 0);

    rle_run_t r0 = rle_get_record(&b, 0), r1 = rle_get_record(&b, 1);
    CHECK(r0.ch == 'a' && r0.count == 4);
    CHECK(r1.ch == 'b' && r1.count == 3);
    rle_buf_free(&b);
    CHECK(b.data == NULL && b.len == 0 && b.cap == 0);
}

static void test_empty_and_single(void)
{
    rle_buf_t b;
    rle_buf_init(&b);
    CHECK(rle_encode((const unsigned char *)"", 0, &b) == 0);
    CHECK(rle_num_records(&b) == 0);
    CHECK(rle_encode((const unsigned char *)"x", 1, &b) == 0);
    CHECK(rle_num_records(&b) == 1);
    rle_run_t r = rle_get_record(&b, 0);
    CHECK(r.ch == 'x' && r.count == 1);
    rle_buf_free(&b);
}

static void test_growth_and_binary(void)
{
    /* 100000 alternating bytes, including NUL and 0xFF -> 100000 records,
     * far beyond the initial 4 KiB capacity. */
    size_t n = 100000;
    unsigned char *in = malloc(n);
    CHECK(in != NULL);
    if (in == NULL)
        return;
    for (size_t i = 0; i < n; i++)
        in[i] = (i % 2) ? 0xFF : 0x00;

    rle_buf_t b;
    rle_buf_init(&b);
    CHECK(rle_encode(in, n, &b) == 0);
    CHECK(rle_num_records(&b) == n);
    CHECK(b.cap >= b.len);
    int ok = 1;
    for (size_t i = 0; i < n; i++) {
        rle_run_t r = rle_get_record(&b, i);
        if (r.count != 1 || r.ch != in[i])
            ok = 0;
    }
    CHECK(ok);
    rle_buf_free(&b);
    free(in);
}

static void test_neighbours_differ(void)
{
    /* The invariant main.c relies on: adjacent records of one chunk always
     * hold different characters. */
    const char *s = "aabbbaaaacdddddddddddde";
    rle_buf_t b;
    rle_buf_init(&b);
    CHECK(rle_encode((const unsigned char *)s, strlen(s), &b) == 0);
    size_t total = 0;
    for (size_t i = 0; i < rle_num_records(&b); i++) {
        rle_run_t r = rle_get_record(&b, i);
        total += r.count;
        if (i > 0)
            CHECK(r.ch != rle_get_record(&b, i - 1).ch);
    }
    CHECK(total == strlen(s));
    rle_buf_free(&b);
}

static void test_write_run_split(void)
{
    /* A run of 2*INT_MAX + 5 must become 3 records: INT_MAX, INT_MAX, 5. */
    FILE *f = tmpfile();
    CHECK(f != NULL);
    if (f == NULL)
        return;
    rle_run_t big = { .ch = 'z', .count = 2ULL * INT_MAX + 5 };
    rle_run_t none = { .ch = 'q', .count = 0 };
    CHECK(rle_write_run(f, big) == 0);
    CHECK(rle_write_run(f, none) == 0);          /* writes nothing */
    CHECK(ftell(f) == (long)(3 * RLE_RECORD_SIZE));

    rewind(f);
    int expect[3] = { INT_MAX, INT_MAX, 5 };
    for (int k = 0; k < 3; k++) {
        int count = 0;
        unsigned char ch = 0;
        CHECK(fread(&count, sizeof count, 1, f) == 1);
        CHECK(fread(&ch, 1, 1, f) == 1);
        CHECK(count == expect[k] && ch == 'z');
    }
    fclose(f);
}

int main(void)
{
    test_example_bytes();
    test_empty_and_single();
    test_growth_and_binary();
    test_neighbours_differ();
    test_write_run_split();

    if (failures) {
        fprintf(stderr, "test_rle: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("test_rle: all tests passed\n");
    return 0;
}
