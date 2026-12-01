/*
 * unzip.c - decompressor for pzip / wzip output.
 *
 * It accepts two kinds of input and tells them apart by the first bytes
 * (see include/archive.h):
 *
 *   plain stream  (pzip, wzip)   records [4-byte native int count][1 char];
 *                                the original bytes are written to stdout.
 *   archive       (pzip -r)      the files and folders are re-created on disk.
 *
 * Usage:
 *   ./unzip file1.z [file2.z ...] > original    plain streams
 *   ./unzip [-o] [-d DIR] backup.pz             extract an archive (into DIR)
 *   ./unzip -l backup.pz                        list an archive's contents
 *     -o  overwrite files that already exist (default: refuse)
 *
 * The plain decoder is still independent of pzip's code; the tests use it to
 * prove unzip(pzip(x)) == x. Only the archive format constants are shared.
 *
 * SAFETY WHEN EXTRACTING (an archive may come from someone else)
 *   - Names must be relative and must not contain "", "." or ".." parts, so
 *     nothing can be written outside the destination folder ("zip slip").
 *   - Existing symbolic links are never followed: folders are checked with
 *     fstatat(AT_SYMLINK_NOFOLLOW) and files are opened with O_NOFOLLOW.
 *   - Existing files are not overwritten unless -o is given.
 *
 * Note: always run it as ./unzip - the system's /usr/bin/unzip is an
 * unrelated program for .zip archives.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "archive.h"   /* format constants only: no code is shared with pzip */

#define RECORD_SIZE   (sizeof(int) + 1)        /* 5 bytes                     */
#define IN_RECORDS    8192                     /* records per fread           */
#define OUT_BLOCK     (1 << 16)                /* bytes per fwrite for a run  */
#define OUT_BUF_SIZE  (1 << 20)

/* Read buffer: room for IN_RECORDS records plus a partial record that was
 * split across two fread calls and carried over to the next read. */
static unsigned char in_buf[RECORD_SIZE * IN_RECORDS + RECORD_SIZE];
static unsigned char block[OUT_BLOCK];
static char out_buf[OUT_BUF_SIZE];
static char file_buf[OUT_BUF_SIZE];            /* for files being extracted   */
static char arc_buf[OUT_BUF_SIZE];             /* for reading an archive      */

/* Options. */
static int list_only;                          /* -l                          */
static int overwrite;                          /* -o                          */
static int dest_fd = AT_FDCWD;                 /* -d DIR (default: current)   */

/* Write `count` copies of `ch` to `out`. Returns 0 on success, -1 on error. */
static int emit_run(FILE *out, unsigned char ch, int count)
{
    if (count == 1)                            /* common case: no memset */
        return putc(ch, out) == EOF ? -1 : 0;

    size_t remaining = (size_t)count;
    size_t fill = remaining < sizeof block ? remaining : sizeof block;
    memset(block, ch, fill);
    while (remaining > 0) {
        size_t n = remaining < fill ? remaining : fill;
        if (fwrite(block, 1, n, out) != n)
            return -1;
        remaining -= n;
    }
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Plain stream -> stdout                                                    */
/* ------------------------------------------------------------------------ */

/* Decode a plain stream. The first `npre` bytes were already read (to check
 * for the archive magic) and are passed in `pre`. Returns 0 or 1 (error). */
static int decode_plain(FILE *f, const char *path, const unsigned char *pre, size_t npre)
{
    memcpy(in_buf, pre, npre);
    size_t have = npre; /* bytes in in_buf (< RECORD_SIZE between iterations,
                           apart from the pre-read bytes at the start)      */
    for (;;) {
        size_t n = fread(in_buf + have, 1, sizeof in_buf - have, f);
        have += n;
        size_t whole = have - have % RECORD_SIZE;   /* complete records only */

        for (size_t off = 0; off < whole; off += RECORD_SIZE) {
            int count;
            memcpy(&count, in_buf + off, sizeof count); /* may be unaligned */
            unsigned char ch = in_buf[off + sizeof count];
            if (count <= 0) {
                fprintf(stderr, "unzip: '%s': corrupt record (count %d)\n",
                        path, count);
                return 1;
            }
            if (emit_run(stdout, ch, count) != 0) {
                fprintf(stderr, "unzip: write error: %s\n", strerror(errno));
                return 1;
            }
        }
        /* Move the trailing partial record (0..4 bytes) to the front. */
        memmove(in_buf, in_buf + whole, have - whole);
        have -= whole;
        if (n == 0)
            break;
    }

    if (ferror(f)) {
        fprintf(stderr, "unzip: error reading '%s': %s\n", path, strerror(errno));
        return 1;
    }
    if (have != 0) {
        fprintf(stderr, "unzip: '%s': truncated input (%zu stray bytes)\n",
                path, have);
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Archive -> files and folders                                              */
/* ------------------------------------------------------------------------ */

static uint64_t get_le(const unsigned char *p, int n)
{
    uint64_t v = 0;
    for (int i = n - 1; i >= 0; i--)
        v = (v << 8) | p[i];
    return v;
}

/* Read exactly n bytes, or report a truncated/unreadable archive. */
static int read_exact(FILE *f, const char *path, void *buf, size_t n)
{
    if (fread(buf, 1, n, f) == n)
        return 0;
    if (ferror(f))
        fprintf(stderr, "unzip: error reading '%s': %s\n", path, strerror(errno));
    else
        fprintf(stderr, "unzip: '%s': truncated archive\n", path);
    return -1;
}

/* A stored name is safe if it is relative and every '/'-separated part is
 * non-empty and is neither "." nor "..". */
static int safe_name(const char *s)
{
    if (s[0] == '/')
        return 0;
    for (;;) {
        const char *slash = strchr(s, '/');
        size_t len = slash ? (size_t)(slash - s) : strlen(s);
        if (len == 0 || (len == 1 && s[0] == '.') ||
            (len == 2 && s[0] == '.' && s[1] == '.'))
            return 0;
        if (slash == NULL)
            return 1;
        s = slash + 1;
    }
}

/* Make sure folder `path` (relative to dest_fd) exists and is a real folder,
 * not a symbolic link to somewhere else. */
static int ensure_dir(const char *path, mode_t mode)
{
    if (mkdirat(dest_fd, path, mode) == 0)
        return 0;
    int err = errno;
    struct stat st;
    if (err == EEXIST && fstatat(dest_fd, path, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
        S_ISDIR(st.st_mode))
        return 0;                                  /* already there: fine */
    if (err == EEXIST)
        fprintf(stderr, "unzip: '%s' already exists and is not a folder\n", path);
    else
        fprintf(stderr, "unzip: cannot create folder '%s': %s\n", path, strerror(err));
    return -1;
}

/* Create the parent folders of `name`: "a/b/c.txt" -> "a", then "a/b". */
static int make_parents(char *name)
{
    for (char *p = strchr(name, '/'); p != NULL; p = strchr(p + 1, '/')) {
        *p = '\0';
        int rc = ensure_dir(name, 0755);
        *p = '/';
        if (rc != 0)
            return -1;
    }
    return 0;
}

/* Decode one file's records (their counts add up to `size`) into `out`, or
 * just check and skip them when out == NULL (listing). */
static int copy_data(FILE *in, const char *path, const char *name, uint64_t size,
                     FILE *out)
{
    unsigned char rec[RECORD_SIZE];
    uint64_t left = size;
    while (left > 0) {
        if (read_exact(in, path, rec, sizeof rec) != 0)
            return -1;
        int count;
        memcpy(&count, rec, sizeof count);
        if (count <= 0 || (uint64_t)count > left) {
            fprintf(stderr, "unzip: '%s': corrupt data for '%s'\n", path, name);
            return -1;
        }
        if (out != NULL && emit_run(out, rec[sizeof count], count) != 0) {
            fprintf(stderr, "unzip: cannot write '%s': %s\n", name, strerror(errno));
            return -1;
        }
        left -= (uint64_t)count;
    }
    return 0;
}

static int extract_file(FILE *in, const char *path, char *name, unsigned mode,
                        uint64_t size)
{
    if (make_parents(name) != 0)
        return -1;
    int flags = O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC |
                (overwrite ? O_TRUNC : O_EXCL);
    int fd = openat(dest_fd, name, flags, (mode_t)(mode & 0777));
    if (fd < 0) {
        if (errno == EEXIST)
            fprintf(stderr, "unzip: '%s' already exists (use -o to overwrite)\n", name);
        else if (errno == ELOOP)
            fprintf(stderr, "unzip: '%s' is a symbolic link; not writing through it\n", name);
        else
            fprintf(stderr, "unzip: cannot create '%s': %s\n", name, strerror(errno));
        return -1;
    }
    FILE *out = fdopen(fd, "wb");
    if (out == NULL) {
        fprintf(stderr, "unzip: cannot create '%s': %s\n", name, strerror(errno));
        close(fd);
        return -1;
    }
    setvbuf(out, file_buf, _IOFBF, sizeof file_buf);

    int rc = copy_data(in, path, name, size, out);
    if (fclose(out) != 0 && rc == 0) {
        fprintf(stderr, "unzip: cannot write '%s': %s\n", name, strerror(errno));
        rc = -1;
    }
    if (rc == 0)
        printf("  extracted: %s\n", name);
    return rc;
}

/* Extract (or list, with -l) one archive. The magic was already read. */
static int read_archive(FILE *f, const char *path)
{
    unsigned char version;
    if (read_exact(f, path, &version, 1) != 0)
        return 1;
    if (version != ARCHIVE_VERSION) {
        fprintf(stderr, "unzip: '%s': unsupported archive version %u\n", path, version);
        return 1;
    }

    char name[ARCHIVE_MAX_NAME + 1];
    size_t nfiles = 0, ndirs = 0;
    uint64_t total = 0;
    if (list_only)
        printf("%14s  %s\n", "size", "name");

    for (;;) {
        unsigned char type;
        if (read_exact(f, path, &type, 1) != 0)
            return 1;
        if (type == ARCHIVE_END)
            break;
        if (type != ARCHIVE_DIR && type != ARCHIVE_FILE) {
            fprintf(stderr, "unzip: '%s': corrupt archive (entry type 0x%02x)\n", path, type);
            return 1;
        }

        unsigned char head[4 + 2];
        if (read_exact(f, path, head, sizeof head) != 0)
            return 1;
        unsigned mode = (unsigned)get_le(head, 4) & 07777;
        size_t len = (size_t)get_le(head + 4, 2);
        if (len == 0 || len > ARCHIVE_MAX_NAME) {
            fprintf(stderr, "unzip: '%s': corrupt archive (name length %zu)\n", path, len);
            return 1;
        }
        if (read_exact(f, path, name, len) != 0)
            return 1;
        name[len] = '\0';
        if (memchr(name, '\0', len) != NULL || !safe_name(name)) {
            fprintf(stderr, "unzip: '%s': refusing unsafe name '%s' "
                    "(absolute, or contains '..')\n", path, name);
            return 1;
        }

        uint64_t size = 0;
        if (type == ARCHIVE_FILE) {
            unsigned char sz[8];
            if (read_exact(f, path, sz, sizeof sz) != 0)
                return 1;
            size = get_le(sz, 8);
        }

        if (list_only) {
            if (type == ARCHIVE_DIR)
                printf("%14s  %s/\n", "-", name);
            else
                printf("%14llu  %s\n", (unsigned long long)size, name);
            if (type == ARCHIVE_FILE && copy_data(f, path, name, size, NULL) != 0)
                return 1;
        } else if (type == ARCHIVE_DIR) {
            if (make_parents(name) != 0 ||
                ensure_dir(name, (mode_t)((mode & 0777) | 0700)) != 0)
                return 1;
            printf("    created: %s/\n", name);
        } else if (extract_file(f, path, name, mode, size) != 0) {
            return 1;
        }

        if (type == ARCHIVE_DIR) {
            ndirs++;
        } else {
            nfiles++;
            total += size;
        }
    }

    if (getc(f) != EOF) {
        fprintf(stderr, "unzip: '%s': unexpected data after the end of the archive\n", path);
        return 1;
    }
    if (list_only)
        printf("%14llu  %zu file(s), %zu folder(s)\n", (unsigned long long)total,
               nfiles, ndirs);
    return 0;
}

/* ------------------------------------------------------------------------ */

static int decode_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        fprintf(stderr, "unzip: cannot open file '%s': %s\n", path, strerror(errno));
        return 1;
    }
    setvbuf(f, arc_buf, _IOFBF, sizeof arc_buf);

    /* Peek at the start: an archive begins with ARCHIVE_MAGIC, which a plain
     * stream never does (its first record count is never 0). */
    unsigned char pre[ARCHIVE_MAGIC_LEN];
    size_t npre = fread(pre, 1, sizeof pre, f);
    int status;
    if (npre == ARCHIVE_MAGIC_LEN && memcmp(pre, ARCHIVE_MAGIC, ARCHIVE_MAGIC_LEN) == 0) {
        status = read_archive(f, path);
    } else if (list_only) {
        fprintf(stderr, "unzip: '%s' is a plain stream, not an archive: "
                "it has no file names to list\n", path);
        status = 1;
    } else {
        status = decode_plain(f, path, pre, npre);
    }
    fclose(f);
    return status;
}

/* mkdir -p for the -d destination (a path the user typed, so links in it
 * are followed as usual). */
static int make_dest(const char *dir)
{
    if (dir[0] == '\0') {
        fprintf(stderr, "unzip: -d needs a folder name\n");
        return -1;
    }
    char *p = strdup(dir);
    if (p == NULL)
        return -1;
    for (char *s = strchr(p + 1, '/'); s != NULL; s = strchr(s + 1, '/')) {
        *s = '\0';
        mkdir(p, 0755);                 /* errors show up at the final open */
        *s = '/';
    }
    mkdir(p, 0755);
    free(p);
    dest_fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dest_fd < 0) {
        fprintf(stderr, "unzip: cannot use folder '%s': %s\n", dir, strerror(errno));
        return -1;
    }
    return 0;
}

static void usage(void)
{
    printf("unzip: file1 [file2 ...]\n"
           "usage: unzip file.z ... > original      (plain stream to stdout)\n"
           "       unzip [-o] [-d DIR] backup.pz     (extract an archive)\n"
           "       unzip -l backup.pz                (list an archive)\n");
}

int main(int argc, char *argv[])
{
    const char *dest = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "lod:")) != -1) {
        switch (opt) {
        case 'l': list_only = 1; break;
        case 'o': overwrite = 1; break;
        case 'd': dest = optarg; break;
        default:  usage(); return 1;
        }
    }
    if (optind >= argc) {
        usage();
        return 1;
    }
    /* Big buffer for decoded data; line-buffered on a terminal so the
     * "extracted: ..." lines show up as they happen. */
    setvbuf(stdout, out_buf, isatty(STDOUT_FILENO) ? _IOLBF : _IOFBF, sizeof out_buf);
    if (dest != NULL && !list_only && make_dest(dest) != 0)
        return 1;

    int status = 0;
    for (int i = optind; i < argc && status == 0; i++)
        status = decode_file(argv[i]);

    if (fflush(stdout) != 0 && status == 0) {
        fprintf(stderr, "unzip: write error: %s\n", strerror(errno));
        status = 1;
    }
    if (dest_fd != AT_FDCWD)
        close(dest_fd);
    return status;
}
