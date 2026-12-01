/*
 * archive.c - collect the files and folders for archive mode, and write the
 * container headers. The compression itself is unchanged (see main.c): the
 * file data are compressed in parallel by the same thread pool, and the
 * headers are written inside the same ordered critical section.
 */
#include "archive.h"

#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

void archive_list_init(archive_list_t *list)
{
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
}

void archive_list_free(archive_list_t *list)
{
    for (size_t i = 0; i < list->count; i++) {
        free(list->items[i].path);
        free(list->items[i].name);
    }
    free(list->items);
    archive_list_init(list);
}

/* "a" + "b" -> "a/b"; an empty `a` gives just "b". Returns NULL if out of memory. */
static char *join(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);
    char *s = malloc(la + 1 + lb + 1);
    if (s == NULL)
        return NULL;
    if (la == 0) {
        memcpy(s, b, lb + 1);
    } else {
        memcpy(s, a, la);
        s[la] = '/';
        memcpy(s + la + 1, b, lb + 1);
    }
    return s;
}

/* Append an entry. Takes ownership of `path` and `name` (frees them on error). */
static int add_entry(archive_list_t *list, char type, char *path, char *name,
                     mode_t mode)
{
    if (strlen(name) > ARCHIVE_MAX_NAME) {
        fprintf(stderr, "pzip: name too long for the archive: '%s'\n", name);
        free(path);
        free(name);
        return -1;
    }
    if (list->count == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 64;
        archive_entry_t *p = realloc(list->items, cap * sizeof *p);
        if (p == NULL) {
            fprintf(stderr, "pzip: out of memory\n");
            free(path);
            free(name);
            return -1;
        }
        list->items = p;
        list->cap = cap;
    }
    archive_entry_t *e = &list->items[list->count++];
    e->type = type;
    e->path = path;
    e->name = name;
    e->mode = (unsigned)(mode & 07777);
    return 0;
}

static int is_self(const struct stat *st, const struct stat *self)
{
    return self != NULL && st->st_dev == self->st_dev && st->st_ino == self->st_ino;
}

/* scandir filter and sort: skip "." and "..", and sort by plain byte order
 * (not the locale), so the same folder always gives the same archive. */
static int not_dots(const struct dirent *d)
{
    return strcmp(d->d_name, ".") != 0 && strcmp(d->d_name, "..") != 0;
}

static int by_name(const struct dirent **a, const struct dirent **b)
{
    return strcmp((*a)->d_name, (*b)->d_name);
}

/* Add everything inside folder `dir_path`, stored under the name `prefix`
 * ("" = no prefix). Depth-first, so a folder always comes before its contents. */
static int walk(archive_list_t *list, const char *dir_path, const char *prefix,
                const struct stat *self)
{
    struct dirent **names;
    int n = scandir(dir_path, &names, not_dots, by_name);
    if (n < 0) {
        fprintf(stderr, "pzip: cannot read folder '%s': %s\n", dir_path, strerror(errno));
        return -1;
    }

    int status = 0;
    for (int i = 0; i < n; i++) {
        if (status == 0) {
            char *path = join(dir_path, names[i]->d_name);
            char *name = join(prefix, names[i]->d_name);
            struct stat st;
            if (path == NULL || name == NULL) {
                fprintf(stderr, "pzip: out of memory\n");
                status = -1;
            } else if (lstat(path, &st) != 0) {          /* lstat: never follow links */
                fprintf(stderr, "pzip: cannot open '%s': %s\n", path, strerror(errno));
                status = -1;
            } else if (S_ISREG(st.st_mode) && is_self(&st, self)) {
                fprintf(stderr, "pzip: skipping '%s': it is the archive being written\n", path);
            } else if (S_ISREG(st.st_mode)) {
                status = add_entry(list, ARCHIVE_FILE, path, name, st.st_mode);
                path = name = NULL;                      /* now owned by the list */
            } else if (S_ISDIR(st.st_mode)) {
                status = add_entry(list, ARCHIVE_DIR, path, name, st.st_mode);
                if (status == 0) {
                    const archive_entry_t *e = &list->items[list->count - 1];
                    status = walk(list, e->path, e->name, self);
                }
                path = name = NULL;
            } else {
                fprintf(stderr, "pzip: skipping '%s': symbolic links and special "
                        "files are not archived\n", path);
            }
            free(path);
            free(name);
        }
        free(names[i]);
    }
    free(names);
    return status;
}

int archive_collect(archive_list_t *list, const char *arg, const struct stat *self)
{
    struct stat st;
    if (stat(arg, &st) != 0) {          /* stat: a link given by name is followed */
        fprintf(stderr, "pzip: cannot open '%s': %s\n", arg, strerror(errno));
        return -1;
    }

    /* Working copy of the path without trailing slashes ("dir///" -> "dir"). */
    char *path = strdup(arg);
    if (path == NULL) {
        fprintf(stderr, "pzip: out of memory\n");
        return -1;
    }
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/')
        path[--len] = '\0';

    /* Stored name = last path component; "", ".", ".." and "/" mean "no
     * name": the folder's contents are stored without a prefix. */
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    if (strcmp(base, ".") == 0 || strcmp(base, "..") == 0)
        base = "";
    char *name = strdup(base);
    if (name == NULL) {
        fprintf(stderr, "pzip: out of memory\n");
        free(path);
        return -1;
    }

    if (S_ISREG(st.st_mode)) {
        if (is_self(&st, self)) {
            fprintf(stderr, "pzip: skipping '%s': it is the archive being written\n", arg);
            free(path);
            free(name);
            return 0;
        }
        return add_entry(list, ARCHIVE_FILE, path, name, st.st_mode);
    }
    if (S_ISDIR(st.st_mode)) {
        if (name[0] == '\0') {          /* "." etc.: contents only, no folder entry */
            int status = walk(list, path, "", self);
            free(path);
            free(name);
            return status;
        }
        if (add_entry(list, ARCHIVE_DIR, path, name, st.st_mode) != 0)
            return -1;
        const archive_entry_t *e = &list->items[list->count - 1];
        return walk(list, e->path, e->name, self);
    }
    fprintf(stderr, "pzip: cannot archive '%s': not a regular file or folder\n", arg);
    free(path);
    free(name);
    return -1;
}

static int cmp_name(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

int archive_check_unique(const archive_list_t *list)
{
    if (list->count < 2)
        return 0;
    const char **names = malloc(list->count * sizeof *names);
    if (names == NULL) {
        fprintf(stderr, "pzip: out of memory\n");
        return -1;
    }
    for (size_t i = 0; i < list->count; i++)
        names[i] = list->items[i].name;
    qsort(names, list->count, sizeof *names, cmp_name);

    int status = 0;
    for (size_t i = 1; i < list->count; i++) {
        if (strcmp(names[i - 1], names[i]) == 0) {
            fprintf(stderr, "pzip: two inputs would both be stored as '%s'\n", names[i]);
            status = -1;
            break;
        }
    }
    free(names);
    return status;
}

/* Store `v` as `n` little-endian bytes (fixed byte order on every machine). */
static void put_le(unsigned char *p, uint64_t v, int n)
{
    for (int i = 0; i < n; i++)
        p[i] = (unsigned char)(v >> (8 * i));
}

int archive_write_magic(FILE *out)
{
    unsigned char version = ARCHIVE_VERSION;
    if (fwrite(ARCHIVE_MAGIC, 1, ARCHIVE_MAGIC_LEN, out) != ARCHIVE_MAGIC_LEN ||
        fwrite(&version, 1, 1, out) != 1)
        return -1;
    return 0;
}

int archive_write_header(FILE *out, const archive_entry_t *e, uint64_t size)
{
    size_t len = strlen(e->name);
    unsigned char head[1 + 4 + 2];
    head[0] = (unsigned char)e->type;
    put_le(head + 1, e->mode, 4);
    put_le(head + 5, len, 2);
    if (fwrite(head, 1, sizeof head, out) != sizeof head ||
        fwrite(e->name, 1, len, out) != len)
        return -1;

    if (e->type == ARCHIVE_FILE) {
        unsigned char sz[8];
        put_le(sz, size, 8);
        if (fwrite(sz, 1, sizeof sz, out) != sizeof sz)
            return -1;
    }
    return 0;
}

int archive_write_end(FILE *out)
{
    return putc(ARCHIVE_END, out) == EOF ? -1 : 0;
}
