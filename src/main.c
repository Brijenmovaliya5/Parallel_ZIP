/*
 * main.c - pzip: a parallel run-length-encoding (RLE) file compressor.
 *
 * Usage:  ./pzip [-t threads] file1 [file2 ...] > output.z
 *         ./pzip -r [-t threads] file_or_folder ... > backup.pz   (archive)
 *
 * Environment (mainly for testing / benchmarking):
 *   PZIP_CHUNK=<bytes>   chunk size (default 1 MiB; 1..1 GiB)
 *   PZIP_THREADS=<n>     worker threads (default: get_nprocs()); -t wins
 *   PZIP_VERBOSE=1       print job / thread statistics to stderr
 *
 * HOW IT WORKS (the whole pipeline in one picture)
 *
 *   1. map     every file: open + fstat + mmap(PROT_READ, MAP_PRIVATE)
 *   2. count   chunks:  total_jobs = sum over files of ceil(size / CHUNK)
 *   3. alloc   one semaphore per job: sems[0] = 1, all others = 0
 *   4. start   a fixed pool of N worker threads (N = number of CPUs)
 *   5. produce main thread pushes jobs {ptr, len, index} into a bounded
 *              queue; workers pop them as soon as they are free
 *   6. each worker, for job i:
 *        a. rle_encode(chunk)             <- runs IN PARALLEL, private buffer
 *        b. sem_wait(&sems[i])            <- wait for my turn
 *        c. merge with pending run,       <- ordered critical section:
 *           write records to stdout,         only one job at a time,
 *           keep my last run pending         strictly in index order
 *        d. sem_post(&sems[i + 1])        <- hand the baton to job i+1
 *   7. join    close the queue, pthread_join every worker
 *   8. flush   write the last pending run
 *   9. clean   sem_destroy, munmap, free
 *
 * WHY THE "PENDING RUN"?
 *   A chunk boundary can fall in the middle of a run ("...aaaa|aaab..."), and
 *   all input files form ONE stream (like `cat f1 f2 | zip`), so a run can
 *   also cross a file boundary. Each job therefore never writes its LAST run
 *   itself; it leaves it in ctx->pending. The next job (inside the ordered
 *   critical section) either extends it (same character) or writes it out
 *   (different character) before writing its own records. After the final
 *   job, main() writes whatever is still pending.
 *
 * ARCHIVE MODE (-r, see archive.h)
 *   The inputs become a list of files AND folders (folders are walked
 *   recursively). File chunks go through exactly the same pool, queue and
 *   semaphore chain; the only differences are inside the ordered critical
 *   section:
 *     - the first chunk of file k first writes the headers of every entry up
 *       to and including k (folders and empty files have no jobs, so their
 *       headers are written by the next job that comes along, or by main at
 *       the end);
 *     - the last chunk of a file writes its pending run immediately, so runs
 *       are never merged across files and every file decodes on its own.
 *   main() writes the magic before the workers start, and the remaining
 *   headers plus the end marker after they have been joined.
 *
 *   ctx->pending needs no mutex: it is only touched between sem_wait(&sems[i])
 *   and sem_post(&sems[i+1]), and the semaphore chain guarantees that at most
 *   one job is ever in that region (and that job i's writes are visible to
 *   job i+1, because sem_post/sem_wait synchronise memory).
 */
#include <errno.h>
#include <fcntl.h>
#include <semaphore.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <time.h>
#include <unistd.h>

#include "archive.h"
#include "queue.h"
#include "rle.h"
#include "threadpool.h"

#define DEFAULT_CHUNK_SIZE     ((size_t)1 << 20)  /* 1 MiB per job              */
#define MAX_THREADS            1024
#define QUEUE_SLOTS_PER_THREAD 4                  /* queue capacity = 4 * N     */
#define STDOUT_BUF_SIZE        (1 << 20)          /* fewer write() system calls */

/* One input file, mapped into memory. */
typedef struct {
    const char *path;
    unsigned char *addr;       /* start of the mapping; NULL for an empty file */
    size_t size;               /* file size in bytes                           */
} mapped_file_t;

/* State shared by every job (passed to the workers as the handler argument). */
typedef struct {
    sem_t *sems;               /* sems[i] == "job i may write now";
                                  total_jobs + 1 entries (the extra one is
                                  posted by the last job so it needs no
                                  special case; nobody waits on it)          */
    size_t total_jobs;

    /* --- Only touched inside the ordered critical section (or by main after
     *     all workers have been joined). The semaphore chain is the lock. --- */
    rle_run_t pending;         /* last run so far, not yet written; count==0
                                  means "nothing pending"                     */
    const char *error;         /* first error message, NULL if none           */
    int error_errno;           /* errno captured with it                      */

    /* Archive mode only (entries == NULL in plain mode). */
    const archive_list_t *entries; /* every file and folder, in archive order */
    const mapped_file_t *inputs;   /* inputs[k] = mapping of entries[k]       */
    size_t next_header;            /* first entry whose header is not written */

    /* Where the workers' time goes (summed over all jobs; PZIP_VERBOSE). */
    double encode_seconds;     /* parallel RLE encoding                       */
    double wait_seconds;       /* blocked in sem_wait, waiting for our turn   */
    double write_seconds;      /* inside the ordered critical section         */
} pzip_ctx_t;

typedef struct {
    int nthreads;
    size_t chunk_size;
    int verbose;
    int archive;               /* -r: keep file names and folders      */
    int first_file;            /* index in argv of the first file name */
} config_t;

/* ------------------------------------------------------------------------ */
/* Argument / environment parsing                                           */
/* ------------------------------------------------------------------------ */

/* Parse a decimal integer in [min, max]. Returns 0 on success, -1 otherwise. */
static int parse_number(const char *s, unsigned long long min,
                        unsigned long long max, unsigned long long *out)
{
    if (s == NULL || *s < '0' || *s > '9')   /* rejects "", "-5", " 5" */
        return -1;
    errno = 0;
    char *end;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || *end != '\0' || v < min || v > max)
        return -1;
    *out = v;
    return 0;
}

static int parse_config(int argc, char *argv[], config_t *cfg)
{
    unsigned long long v;
    const char *env;

    int ncpu = get_nprocs();                 /* CPUs currently online */
    cfg->nthreads = ncpu > 0 ? ncpu : 1;
    cfg->chunk_size = DEFAULT_CHUNK_SIZE;
    cfg->verbose = getenv("PZIP_VERBOSE") != NULL;
    cfg->archive = 0;

    if ((env = getenv("PZIP_CHUNK")) != NULL) {
        if (parse_number(env, 1, RLE_MAX_CHUNK, &v) != 0) {
            fprintf(stderr, "pzip: invalid PZIP_CHUNK '%s' (expected 1..%zu)\n",
                    env, RLE_MAX_CHUNK);
            return -1;
        }
        cfg->chunk_size = (size_t)v;
    }
    if ((env = getenv("PZIP_THREADS")) != NULL) {
        if (parse_number(env, 1, MAX_THREADS, &v) != 0) {
            fprintf(stderr, "pzip: invalid PZIP_THREADS '%s' (expected 1..%d)\n",
                    env, MAX_THREADS);
            return -1;
        }
        cfg->nthreads = (int)v;
    }

    int opt;
    while ((opt = getopt(argc, argv, "t:r")) != -1) {
        if (opt == 'r') {
            cfg->archive = 1;
        } else if (opt == 't' && parse_number(optarg, 1, MAX_THREADS, &v) == 0) {
            cfg->nthreads = (int)v;          /* the flag overrides the env var */
        } else {
            if (opt == 't')
                fprintf(stderr, "pzip: invalid thread count '%s' (expected 1..%d)\n",
                        optarg, MAX_THREADS);
            fprintf(stderr, "usage: pzip [-t threads] file1 [file2 ...] > out.z\n"
                            "       pzip -r [-t threads] file_or_folder ... > backup.pz\n");
            return -1;
        }
    }
    cfg->first_file = optind;
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Memory-mapped input                                                      */
/* ------------------------------------------------------------------------ */

/*
 * Map a whole file read-only. Why mmap instead of read()?
 *   - no copy from the kernel page cache into a user buffer: the workers read
 *     the page-cache pages directly;
 *   - any byte range is just a pointer, so splitting a file into chunks is
 *     pointer arithmetic, and many threads can read different chunks at the
 *     same time with no shared file offset and no locking;
 *   - pages are loaded lazily on first touch, so the page faults themselves
 *     are spread across the worker threads.
 * MAP_PRIVATE + PROT_READ: we never write, and nobody else sees our mapping.
 */
static int map_file(const char *path, mapped_file_t *mf)
{
    mf->path = path;
    mf->addr = NULL;
    mf->size = 0;

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "pzip: cannot open file '%s': %s\n", path, strerror(errno));
        return -1;
    }

    struct stat st;
    if (fstat(fd, &st) != 0) {
        int err = errno;
        close(fd);
        fprintf(stderr, "pzip: cannot stat '%s': %s\n", path, strerror(err));
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {              /* directories, pipes, devices */
        close(fd);
        fprintf(stderr, "pzip: cannot open file '%s': not a regular file%s\n", path,
                S_ISDIR(st.st_mode) ? " (use -r to archive a folder)" : "");
        return -1;
    }

    /* mmap() of length 0 is an error (EINVAL), so empty files are simply not
     * mapped: they contribute zero chunks and therefore zero jobs. */
    if (st.st_size > 0) {
        void *p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (p == MAP_FAILED) {
            int err = errno;
            close(fd);
            fprintf(stderr, "pzip: cannot mmap '%s': %s\n", path, strerror(err));
            return -1;
        }
        mf->addr = p;
        mf->size = (size_t)st.st_size;
    }

    /* The mapping holds its own reference to the file, so the descriptor
     * can be closed right away (keeps us far from the open-files limit). */
    close(fd);
    return 0;
}

static void unmap_file(mapped_file_t *mf)
{
    if (mf->addr != NULL)
        munmap(mf->addr, mf->size);
    mf->addr = NULL;
}

/* Number of chunks (= jobs) for a file of `size` bytes: ceil(size / chunk). */
static size_t chunks_in(size_t size, size_t chunk)
{
    return size / chunk + (size % chunk != 0);
}

/* ------------------------------------------------------------------------ */
/* Shared context: the semaphore chain                                      */
/* ------------------------------------------------------------------------ */

static int ctx_init(pzip_ctx_t *ctx, size_t total_jobs)
{
    ctx->sems = calloc(total_jobs + 1, sizeof *ctx->sems);
    if (ctx->sems == NULL)
        return -1;
    for (size_t i = 0; i <= total_jobs; i++) {
        /* pshared = 0: shared between threads of this process only.
         * Job 0 may write immediately; every other job must wait. */
        if (sem_init(&ctx->sems[i], 0, i == 0 ? 1 : 0) != 0) {
            while (i-- > 0)
                sem_destroy(&ctx->sems[i]);
            free(ctx->sems);
            return -1;
        }
    }
    ctx->total_jobs = total_jobs;
    ctx->pending.ch = 0;
    ctx->pending.count = 0;
    ctx->error = NULL;
    ctx->error_errno = 0;
    ctx->entries = NULL;
    ctx->inputs = NULL;
    ctx->next_header = 0;
    ctx->encode_seconds = ctx->wait_seconds = ctx->write_seconds = 0.0;
    return 0;
}

static void ctx_destroy(pzip_ctx_t *ctx)
{
    for (size_t i = 0; i <= ctx->total_jobs; i++)
        sem_destroy(&ctx->sems[i]);
    free(ctx->sems);
    ctx->sems = NULL;
}

/* Monotonic clock in seconds (for statistics only). */
static double now_seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* sem_wait can return early with EINTR if a signal arrives; just retry. */
static void sem_wait_nointr(sem_t *s)
{
    while (sem_wait(s) != 0 && errno == EINTR)
        ;
}

/* ------------------------------------------------------------------------ */
/* The job: parallel encode + ordered, boundary-merging write               */
/* ------------------------------------------------------------------------ */

/*
 * Write one encoded chunk to stdout, merging across the chunk boundary.
 * MUST be called only inside the ordered critical section.
 *
 * Example with two chunks "aaab|bbcc":
 *   job 0 encodes [3a][1b]  -> writes [3a], leaves pending = 1b
 *   job 1 encodes [2b][2c]  -> pending 1b + first 2b = 3b (same char!)
 *                              writes [3b], leaves pending = 2c
 *   main, after the last job -> writes [2c]
 *   result: [3a][3b][2c]  == single-threaded RLE of "aaabbbcc"
 *
 * Returns 0 on success, -1 on a write error.
 */
static int write_merged(pzip_ctx_t *ctx, const rle_buf_t *out)
{
    size_t n = rle_num_records(out);
    if (n == 0)                 /* cannot happen: chunks are never empty */
        return 0;

    /* A. Our first run vs. the run left pending by the previous job. */
    rle_run_t first = rle_get_record(out, 0);
    if (ctx->pending.count > 0 && ctx->pending.ch == first.ch) {
        ctx->pending.count += first.count;   /* run continues across boundary */
    } else {
        if (rle_write_run(stdout, ctx->pending) != 0)  /* old run is complete */
            return -1;                                 /* (no-op if count 0)  */
        ctx->pending = first;
    }

    /* The whole chunk was one run: keep it pending, because the NEXT chunk
     * may continue it as well (e.g. a long run spanning many chunks). */
    if (n == 1)
        return 0;

    /* B. Record 1 has a different character than record 0 (see rle.h), so
     *    the pending run is now definitely complete. */
    if (rle_write_run(stdout, ctx->pending) != 0)
        return -1;

    /* C. Records 1..n-2 are runs that start AND end inside this chunk, so
     *    they are final: copy them out verbatim in one fwrite. */
    size_t middle = n - 2;
    if (middle > 0 &&
        fwrite(out->data + RLE_RECORD_SIZE, RLE_RECORD_SIZE, middle, stdout) != middle)
        return -1;

    /* D. Hold back our last run: the next chunk may start with the same char. */
    ctx->pending = rle_get_record(out, n - 1);
    return 0;
}

/*
 * Archive mode: write the headers of entries next_header .. end-1 (folders,
 * empty files, and finally the file whose first chunk is being written).
 * Called inside the ordered critical section, or by main when no worker is
 * running. Returns 0 on success, -1 on a write error.
 */
static int write_headers_until(pzip_ctx_t *ctx, size_t end)
{
    for (; ctx->next_header < end; ctx->next_header++) {
        size_t k = ctx->next_header;
        if (archive_write_header(stdout, &ctx->entries->items[k], ctx->inputs[k].size) != 0)
            return -1;
    }
    return 0;
}

/* Archive mode: the file just ended, so its last run is complete. */
static int flush_pending(pzip_ctx_t *ctx)
{
    if (rle_write_run(stdout, ctx->pending) != 0)
        return -1;
    ctx->pending.count = 0;
    return 0;
}

/* Run by a worker thread for every job it takes from the queue. */
static void compress_job(const job_t *job, void *arg)
{
    pzip_ctx_t *ctx = arg;

    /* 1. PARALLEL: encode this chunk into a private buffer. No shared state
     *    is touched, so many workers do this at the same time. */
    double t0 = now_seconds();
    rle_buf_t out;
    rle_buf_init(&out);
    int encode_ok = rle_encode(job->data, job->len, &out) == 0;
    int encode_errno = errno;
    double t1 = now_seconds();

    /* 2. Wait for our turn: sems[i] is posted only after job i-1 has
     *    finished writing (sems[0] starts at 1, so job 0 never waits). */
    sem_wait_nointr(&ctx->sems[job->index]);
    double t2 = now_seconds();

    /* ---------- ordered critical section: one job at a time ---------- */
    if (ctx->error == NULL && !encode_ok) {
        ctx->error = "cannot encode chunk";
        ctx->error_errno = encode_errno;
    }
    int archive = ctx->entries != NULL;
    if (ctx->error == NULL && archive && (job->flags & JOB_FIRST_CHUNK) &&
        write_headers_until(ctx, job->input + 1) != 0) {
        ctx->error = "write error";
        ctx->error_errno = errno;
    }
    if (ctx->error == NULL && write_merged(ctx, &out) != 0) {
        ctx->error = "write error";
        ctx->error_errno = errno;
    }
    if (ctx->error == NULL && archive && (job->flags & JOB_LAST_CHUNK) &&
        flush_pending(ctx) != 0) {
        ctx->error = "write error";
        ctx->error_errno = errno;
    }
    /* After an error later jobs skip writing, but they still take part in
     * the chain so that no thread is left waiting forever. */

    /* Statistics are shared too, so they are updated here, under the chain. */
    ctx->encode_seconds += t1 - t0;
    ctx->wait_seconds += t2 - t1;
    ctx->write_seconds += now_seconds() - t2;
    /* ------------------------------------------------------------------ */

    /* 3. Pass the baton to job i+1. */
    sem_post(&ctx->sems[job->index + 1]);

    rle_buf_free(&out);  /* freed outside the critical section: keep it short */
}

/* ------------------------------------------------------------------------ */

static void print_stats(const threadpool_t *pool, const pzip_ctx_t *ctx,
                        int nfiles, size_t total_bytes, size_t chunk_size,
                        size_t total_jobs, size_t completed, double seconds)
{
    fprintf(stderr, "pzip: %d file(s), %zu bytes, chunk %zu B -> %zu jobs\n",
            nfiles, total_bytes, chunk_size, total_jobs);
    if (pool != NULL) {
        fprintf(stderr, "pzip: %d worker thread(s), %zu jobs completed; per thread:",
                pool->nthreads, completed);
        for (int i = 0; i < pool->nthreads; i++)
            fprintf(stderr, " %zu", pool->workers[i].jobs_done);
        fprintf(stderr, "\n");
    }
    if (ctx != NULL)
        fprintf(stderr, "pzip: worker time: encode %.3f s, waiting for turn %.3f s, "
                "ordered write %.3f s\n",
                ctx->encode_seconds, ctx->wait_seconds, ctx->write_seconds);
    fprintf(stderr, "pzip: %.3f s (%.1f MB/s)\n", seconds,
            seconds > 0 ? (double)total_bytes / 1e6 / seconds : 0.0);
}

int main(int argc, char *argv[])
{
    /* A large stdout buffer means fewer write() calls for the small records
     * (static: it must outlive main, stdout is flushed again at exit). */
    static char stdout_buf[STDOUT_BUF_SIZE];
    setvbuf(stdout, stdout_buf, _IOFBF, sizeof stdout_buf);

    config_t cfg;
    if (parse_config(argc, argv, &cfg) != 0)
        return 1;

    int nargs = argc - cfg.first_file;
    if (nargs <= 0) {
        printf("pzip: file1 [file2 ...]\n");
        return 1;
    }

    double t_start = now_seconds();
    int status = 1;
    threadpool_t *pool = NULL;
    pzip_ctx_t ctx;
    int ctx_ready = 0;
    mapped_file_t *files = NULL;
    size_t ninputs = (size_t)nargs;
    archive_list_t entries;
    archive_list_init(&entries);

    /* Phase 0 (archive mode only): walk the folders and list every file and
     * folder to store. stdout's identity is passed along so that
     * `pzip -r . > backup.pz` does not try to put backup.pz inside itself. */
    if (cfg.archive) {
        struct stat out_st;
        const struct stat *self = NULL;
        if (fstat(STDOUT_FILENO, &out_st) == 0 && S_ISREG(out_st.st_mode))
            self = &out_st;
        for (int i = 0; i < nargs; i++)
            if (archive_collect(&entries, argv[cfg.first_file + i], self) != 0)
                goto cleanup;
        if (archive_check_unique(&entries) != 0)
            goto cleanup;
        ninputs = entries.count;
    }

    files = calloc(ninputs > 0 ? ninputs : 1, sizeof *files);
    if (files == NULL) {
        perror("pzip: calloc");
        goto cleanup;
    }

    /* Phase 1: map every input file and count the jobs. This happens before
     * any thread starts or any byte is written, so a bad file name exits
     * cleanly with no partial output, and the semaphore array can be sized
     * exactly. (Archive mode: folders have nothing to map and no jobs.) */
    size_t total_bytes = 0, total_jobs = 0;
    int nfiles = 0;
    for (size_t i = 0; i < ninputs; i++) {
        if (cfg.archive && entries.items[i].type == ARCHIVE_DIR) {
            files[i].path = entries.items[i].path;
            continue;
        }
        const char *path = cfg.archive ? entries.items[i].path
                                       : argv[cfg.first_file + (int)i];
        if (map_file(path, &files[i]) != 0)
            goto cleanup;
        nfiles++;
        total_bytes += files[i].size;
        total_jobs += chunks_in(files[i].size, cfg.chunk_size);
    }

    if (total_jobs == 0 && !cfg.archive) {   /* only empty files: empty output */
        status = 0;
        goto cleanup;
    }

    /* Phase 2: one semaphore per job (+1), sems[0] = 1, the rest 0. */
    if (ctx_init(&ctx, total_jobs) != 0) {
        fprintf(stderr, "pzip: cannot allocate %zu semaphores "
                "(try a larger PZIP_CHUNK)\n", total_jobs + 1);
        goto cleanup;
    }
    ctx_ready = 1;

    /* Archive mode: the magic goes out before any worker exists, so writing
     * it needs no synchronisation. */
    if (cfg.archive) {
        ctx.entries = &entries;
        ctx.inputs = files;
        if (archive_write_magic(stdout) != 0) {
            ctx.error = "write error";
            ctx.error_errno = errno;
        }
    }

    if (total_jobs > 0 && ctx.error == NULL) {
        /* Phase 3: start the fixed-size pool (never more threads than jobs). */
        int nthreads = cfg.nthreads;
        if ((size_t)nthreads > total_jobs)
            nthreads = (int)total_jobs;
        pool = threadpool_create(nthreads, nthreads * QUEUE_SLOTS_PER_THREAD,
                                 compress_job, &ctx);
        if (pool == NULL) {
            fprintf(stderr, "pzip: cannot create thread pool\n");
            goto cleanup;
        }

        /* Phase 4: the main thread is the PRODUCER. Jobs are pushed in index
         * order; the queue is FIFO, so they are also taken in index order.
         * That matters: the lowest unfinished job is always held by some
         * worker (or next in line), so the semaphore chain can never
         * deadlock. */
        size_t index = 0;
        for (size_t f = 0; f < ninputs; f++) {
            for (size_t off = 0; off < files[f].size; off += cfg.chunk_size) {
                size_t left = files[f].size - off;
                size_t len = left < cfg.chunk_size ? left : cfg.chunk_size;
                job_t job = {
                    .data  = files[f].addr + off,
                    .len   = len,
                    .index = index++,
                    .input = f,
                    .flags = (off == 0 ? JOB_FIRST_CHUNK : 0u) |
                             (len == left ? JOB_LAST_CHUNK : 0u),
                };
                if (threadpool_submit(pool, &job) != 0) {   /* cannot happen */
                    fprintf(stderr, "pzip: job queue closed unexpectedly\n");
                    goto cleanup;
                }
            }
        }

        /* Phase 5: no more jobs. Workers drain the queue and exit; join
         * them. After this, no other thread touches ctx or stdout. */
        threadpool_join(pool);
    }

    /* Phase 6: finish the output. Plain mode: the last job left its final
     * run pending - write it now. Archive mode: every file already ended its
     * own last run; write the headers no job wrote (trailing folders and
     * empty files) and the end marker. */
    if (ctx.error == NULL) {
        int rc;
        if (cfg.archive)
            rc = (write_headers_until(&ctx, ninputs) != 0 ||
                  archive_write_end(stdout) != 0) ? -1 : 0;
        else
            rc = rle_write_run(stdout, ctx.pending);
        if (rc != 0) {
            ctx.error = "write error";
            ctx.error_errno = errno;
        }
    }
    if (fflush(stdout) != 0 && ctx.error == NULL) {
        ctx.error = "write error";
        ctx.error_errno = errno;
    }
    if (ctx.error != NULL)
        fprintf(stderr, "pzip: %s: %s\n", ctx.error, strerror(ctx.error_errno));
    else
        status = 0;

    if (cfg.verbose)
        print_stats(pool, &ctx, nfiles, total_bytes, cfg.chunk_size, total_jobs,
                    pool ? threadpool_jobs_completed(pool) : 0,
                    now_seconds() - t_start);

cleanup:
    /* Phase 7: release everything, in reverse order of creation. The pool is
     * destroyed (threads joined) BEFORE the files are unmapped, because the
     * workers read the mappings. */
    threadpool_destroy(pool);                  /* NULL-safe */
    if (ctx_ready)
        ctx_destroy(&ctx);
    if (files != NULL)
        for (size_t i = 0; i < ninputs; i++)
            unmap_file(&files[i]);
    free(files);
    archive_list_free(&entries);
    return status;
}
