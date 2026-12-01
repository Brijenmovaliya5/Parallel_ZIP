/*
 * archive.h - archive mode (pzip -r): keep file names and folders.
 *
 * Plain mode joins every input into ONE RLE stream (like `cat f1 f2 | wzip`),
 * so file names and the places where one file ends are lost. Archive mode
 * wraps the same RLE records in a small container, so ./unzip can restore
 * every file and folder separately:
 *
 *   magic      8 bytes   00 00 00 00 'P' 'Z' 'A' 'R'
 *   version    1 byte    1
 *   then one entry per file or folder, in order:
 *     type     1 byte    'D' folder, 'F' file
 *     mode     4 bytes   permission bits, e.g. 0755 (little-endian)
 *     namelen  2 bytes   1..ARCHIVE_MAX_NAME (little-endian)
 *     name     namelen bytes: relative path, '/'-separated, no NUL
 *     -- 'F' only --
 *     size     8 bytes   original file size in bytes (little-endian)
 *     data     RLE records (same 5-byte format as plain mode) whose counts
 *              add up to exactly `size`
 *   end        1 byte    'E'
 *
 * WHY THE MAGIC STARTS WITH FOUR ZERO BYTES
 *   In a plain stream the first 4 bytes are the count of the first record,
 *   and a count is never 0. So unzip can tell the two formats apart with no
 *   ambiguity, and plain mode stays byte-for-byte identical to wzip.
 *
 * WHY THERE IS NO "COMPRESSED SIZE" FIELD
 *   The reader knows each file's original size and simply reads records until
 *   their counts add up to it. pzip can therefore write the archive straight
 *   to stdout, even into a pipe, which cannot seek back to patch in a size.
 *
 * NAMES
 *   Each command-line argument is stored under its last path component, like
 *   `tar -C parent name`: `pzip -r ../photos/2024` stores "2024/...". An
 *   argument of "." stores the folder's contents without a prefix. Symbolic
 *   links and special files found inside folders are skipped with a warning.
 */
#ifndef PZIP_ARCHIVE_H
#define PZIP_ARCHIVE_H

#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>

#define ARCHIVE_MAGIC      "\0\0\0\0PZAR"
#define ARCHIVE_MAGIC_LEN  8
#define ARCHIVE_VERSION    1
#define ARCHIVE_MAX_NAME   4095

enum {
    ARCHIVE_DIR  = 'D',
    ARCHIVE_FILE = 'F',
    ARCHIVE_END  = 'E',
};

/* One file or folder to store. */
typedef struct {
    char type;           /* ARCHIVE_DIR or ARCHIVE_FILE                  */
    char *path;          /* where it is on disk (used to open it)        */
    char *name;          /* the name stored in the archive               */
    unsigned mode;       /* permission bits (st_mode & 07777)            */
} archive_entry_t;

/* Growable list of entries, in archive order (a folder before its contents). */
typedef struct {
    archive_entry_t *items;
    size_t count;
    size_t cap;
} archive_list_t;

void archive_list_init(archive_list_t *list);
void archive_list_free(archive_list_t *list);

/*
 * Add `arg` (a file, or a folder and everything below it) to the list.
 * `self` is the archive being written (stdout's stat), or NULL; a file with
 * the same device and inode is skipped so the archive never contains itself.
 * Prints a message and returns -1 on error, 0 on success.
 */
int archive_collect(archive_list_t *list, const char *arg, const struct stat *self);

/* Fail (with a message) if two entries would have the same name, e.g.
 * `pzip -r a/notes.txt b/notes.txt`. Returns 0 if all names are unique. */
int archive_check_unique(const archive_list_t *list);

/* Writers. Each returns 0 on success, -1 on a write error. `size` is the
 * original file size and is ignored for folders. */
int archive_write_magic(FILE *out);
int archive_write_header(FILE *out, const archive_entry_t *e, uint64_t size);
int archive_write_end(FILE *out);

#endif /* PZIP_ARCHIVE_H */
