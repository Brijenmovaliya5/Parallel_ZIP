# pzip: a parallel run-length-encoding file compressor

**pzip** compresses one or more files with run-length encoding (RLE) using all
CPU cores. Each input file is memory-mapped (`mmap`) and cut into fixed-size
chunks (1 MiB by default). The main thread pushes one job per chunk into a
bounded, mutex/condition-variable protected queue. A fixed-size pool of POSIX
threads (one per CPU) pops jobs and RLE-encodes them in parallel. A chain of
semaphores, one per job, makes the encoded chunks reach `stdout` in input
order, even though the workers finish in any order. Runs that cross a chunk or
file boundary are merged, so the output is byte-for-byte identical to a
single-threaded RLE of `cat file1 file2 ...`. The project is small on purpose:
it brings together the core systems concepts in one runnable program
(memory-mapped I/O, thread pools, producer-consumer with condition variables,
mutexes, semaphores as an ordering mechanism, clean shutdown) and checks them
with valgrind and ThreadSanitizer.

**Archive mode** (`-r`) keeps file names and folders: `pzip -r myfolder
notes.txt > backup.pz` stores every file and folder separately (still
compressed in parallel by the same thread pool), and `./unzip backup.pz`
re-creates them.

```
make && ./pzip file1 [file2 ...] > output.z     # one stream, like gzip
./pzip -r myfolder > backup.pz                  # archive: folders + names
./unzip backup.pz                               # restores myfolder/
```

---

## Contents

1. [Quick start](#quick-start)
2. [Output format](#output-format) (and [archive format](#archive-format--r))
3. [Project layout](#project-layout)
4. [How it works (flow diagram)](#how-it-works)
5. [Design explained](#design-explained)
6. [Testing and verification](#testing-and-verification)
7. [Benchmark](#benchmark)
8. [Limitations and possible improvements](#limitations-and-possible-improvements)
9. [Interview notes](#interview-notes)

---

## Quick start

Requirements: Linux, `gcc`, `make`. `make valgrind` also needs valgrind
(`sudo apt install valgrind`). macOS will not work as-is: it has no unnamed
POSIX semaphores (`sem_init`) and no `get_nprocs()`.

```bash
make                          # builds ./pzip, ./wzip (reference), ./unzip (decompressor)

./pzip a.txt b.txt > out.z    # compress (a.txt and b.txt are treated as ONE stream)
./unzip out.z > restored      # decompress (use ./unzip, NOT the system unzip)
cmp restored <(cat a.txt b.txt) && echo "round trip OK"

./pzip -t 4 big.bin > out.z                # 4 worker threads (default: all CPUs)
PZIP_CHUNK=4096 ./pzip big.bin > out.z     # 4 KiB chunks (default 1 MiB)
PZIP_VERBOSE=1 ./pzip big.bin > /dev/null  # print job/thread/timing statistics

# Archive mode: folders and separate files
./pzip -r myfolder notes.txt > backup.pz   # compress a folder and a file
./unzip -l backup.pz                       # list what is inside
./unzip backup.pz                          # extract here (re-creates myfolder/ and notes.txt)
./unzip -d restore backup.pz               # extract into the folder restore/
./unzip -o backup.pz                       # overwrite files that already exist

make test        # unit tests + 135 end-to-end checks (generates tests/data/, ~210 MB)
make valgrind    # memcheck: leaks and invalid accesses
make tsan        # ThreadSanitizer build + tests (data races)
make asan        # AddressSanitizer + UBSan build + tests
make bench       # wzip vs pzip with 1/2/4/8/16 threads, and a chunk-size sweep
make clean       # remove binaries (make distclean also deletes tests/data)
```

| Setting | Meaning | Default |
|---|---|---|
| `-t N` | number of worker threads (1..1024) | `get_nprocs()` |
| `PZIP_THREADS=N` | same as `-t` (the flag wins if both are given) | `get_nprocs()` |
| `PZIP_CHUNK=BYTES` | chunk size (1..1 GiB) | 1 MiB |
| `PZIP_VERBOSE=1` | statistics on stderr | off |
| `-r` | archive mode: accept folders, keep names (see below) | off |

`unzip` options (archives only): `-l` list, `-d DIR` extract into `DIR`,
`-o` overwrite existing files. A plain `.z` stream is still written to stdout.

Behaviour required by the spec:

- With no arguments, pzip prints `pzip: file1 [file2 ...]` to **stdout** and exits with status 1.
- If a file is missing, unreadable, or a directory, pzip prints an error to **stderr** and exits with status 1. All files are opened before any output is written, so a bad name never leaves a half-written output file.
- Empty files are allowed and contribute nothing.

---

## Output format

One record per run: a **4-byte native `int` count** followed by **1 byte**
(the character).

```
input:   a a a a b b b
output:  [04 00 00 00]['a'][03 00 00 00]['b']      = 10 bytes (x86, little-endian)
```

Runs longer than `INT_MAX` are split into records of at most `INT_MAX`, and
the reference `wzip` does the same, so the outputs still match.

### Archive format (`-r`)

Plain mode joins all inputs into ONE stream (like `cat f1 f2 | gzip`), so file
names are lost. Archive mode wraps the same RLE records in a small container
(full description in `include/archive.h`):

```
magic    00 00 00 00 'P' 'Z' 'A' 'R'   (8 bytes)
version  01
entry    type 'D' (folder) or 'F' (file) | mode (4 B) | name length (2 B) | name
         'F' only: original size (8 B) | RLE records adding up to that size
...      one entry per file / folder, a folder always before its contents
end      'E'
```

- **Why four zero bytes first?** A plain stream starts with a record count,
  which is never 0, so `unzip` can tell the two formats apart with no
  ambiguity, and plain mode stays byte-for-byte identical to `wzip`.
- **Why no "compressed size" field?** The reader decodes records until their
  counts reach the original size. pzip can therefore stream the archive to
  stdout (a pipe can't seek back to fill in a size).
- **Names.** Each argument is stored under its last path component
  (`pzip -r ../photos/2024` stores `2024/...`); `pzip -r .` stores the
  folder's contents. Headers use fixed little-endian integers.
- **How it stays parallel.** File chunks go through the same queue, pool and
  semaphore chain. Inside the ordered critical section, the first chunk of a
  file writes its header (plus any folders/empty files before it), and the
  last chunk writes its pending run, so runs are never merged across files.
  Archives are identical for every thread count and chunk size (tested).
- **Safe extraction.** `unzip` refuses absolute names and `..` parts ("zip
  slip"), never writes through an existing symbolic link (`O_NOFOLLOW`,
  `fstatat(AT_SYMLINK_NOFOLLOW)`), and doesn't overwrite files without `-o`.
  Symbolic links and special files inside folders are skipped with a warning
  when archiving, and an archive written into the folder being archived
  skips itself.

---

## Project layout

```
pzip/
├── Makefile            all, test, unit, valgrind, tsan, asan, bench, clean
├── README.md           this file
├── include/
│   ├── archive.h       archive format (-r) + folder-walk / header API
│   ├── queue.h         job_t + bounded job queue API
│   ├── rle.h           record format, rle_buf_t, rle_run_t, encode/write API
│   └── threadpool.h    fixed-size worker pool API
├── src/
│   ├── main.c          args, mmap, chunking, semaphore chain, boundary merge, cleanup
│   ├── archive.c       archive mode: walk folders, write entry headers
│   ├── queue.c         circular buffer + mutex + 2 condition variables
│   ├── threadpool.c    create workers, worker loop, shutdown (done flag + join)
│   └── rle.c           RLE-encode one chunk into a growing buffer
├── tools/
│   ├── wzip.c          single-threaded reference compressor (shares no code with pzip)
│   └── unzip.c         decompressor (plain streams) + archive extract / list
└── tests/
    ├── run_tests.sh    end-to-end tests (pzip == wzip, unzip(pzip) == input, errors)
    ├── gen_data.sh     generates test inputs (tiny, empty, repetitive, random, 213 MB)
    ├── bench.sh        timing table: wzip vs pzip, thread counts, chunk sizes
    ├── test_queue.c    unit test: real multi-threaded producer/consumer on the queue
    └── test_rle.c      unit test: exact bytes, buffer growth, INT_MAX split
```

---

## How it works

```
  ./pzip f1 f2 f3 > out.z
          │
          ▼
 ┌──────────────────────────────────────────────────────────────────────┐
 │ MAIN THREAD                                                          │
 │  1. open + fstat + mmap(PROT_READ, MAP_PRIVATE) every file; close fd │
 │  2. chunk: total_jobs = Σ ceil(size / CHUNK)    (empty files → 0)    │
 │  3. sem_t sems[total_jobs + 1]:  sems[0] = 1, all others = 0         │
 │  4. create N worker threads, N = get_nprocs()  (once, reused)        │
 │  5. PRODUCER: for every chunk, in order: queue_push({ptr,len,index}) │
 └──────────────────────────────────┬───────────────────────────────────┘
                                    │ job = pointer into the mapping (no copy)
                                    ▼
           ┌────────────────────────────────────────────────┐
           │ BOUNDED JOB QUEUE (circular buffer, FIFO)      │
           │ pthread_mutex_t lock                           │
           │ pthread_cond_t not_full  ← producer waits here │
           │ pthread_cond_t not_empty ← workers wait here   │
           └──────┬───────────────┬───────────────┬─────────┘
       queue_pop  │               │               │   whoever is free takes the next job
                  ▼               ▼               ▼
           ┌───────────┐   ┌───────────┐   ┌───────────┐
           │ worker 0  │   │ worker 1  │   │ worker N-1│   WORKER POOL
           │ rle_encode│   │ rle_encode│   │ rle_encode│   runs in PARALLEL,
           │ → private │   │ → private │   │ → private │   no shared state
           │   buffer  │   │   buffer  │   │   buffer  │
           └─────┬─────┘   └─────┬─────┘   └─────┬─────┘
                 │ job i         │ job i+1       │ job i+2
                 ▼               ▼               ▼
         sem_wait(sems[i])  sem_wait(sems[i+1])  sem_wait(sems[i+2])   CHAINED SEMAPHORES
                 │               ▲    │          ▲    │                (one turn at a time,
                 ▼               │    ▼          │    ▼                 in index order)
        ┌──────────────────┐     │  ┌─────────┐  │  ┌─────────┐
        │ MERGE BOUNDARY:  │     │  │  merge  │  │  │  merge  │
        │ pending + first  │     │  │  write  │  │  │  write  │
        │ write records    │     │  │  keep   │  │  │  keep   │
        │ keep last run    │     │  │  last   │  │  │  last   │
        │ as new pending   │     │  └────┬────┘  │  └────┬────┘
        └────────┬─────────┘     │       │       │       │
                 ▼               │       ▼       │       ▼
         sem_post(sems[i+1]) ────┘ sem_post(sems[i+2]) ──┘  sem_post(sems[i+3]) ...
                 │
                 ▼
          ORDERED STDOUT  (records appear in exactly the input order)

 MAIN, after the last job is submitted:
   queue_close() → workers drain the queue and exit → pthread_join() all
   → write the final pending run → fflush
   → CLEANUP: sem_destroy ×(total_jobs+1), destroy mutexes/condvars, munmap every file, free
```

---

## Design explained

### Why `mmap`?

- **No copy.** `read()`/`fread()` copies every byte from the kernel page cache
  into a user buffer. With `mmap` the workers read the page-cache pages
  directly.
- **Chunking is just pointer arithmetic.** A job is `{addr + offset, len}`.
  No data is copied into jobs, and threads never share a file offset, so they
  need no lock to read their chunks in parallel.
- **Lazy, parallel page faults.** Pages are loaded on first touch, by
  whichever worker touches them, so faulting is spread across threads.
  `MAP_POPULATE` would do all of it up front in the main thread, serially.
- `PROT_READ` + `MAP_PRIVATE`: we never write, so nobody can see a change.
  The file descriptor is closed right after `mmap`; the mapping holds its own
  reference to the file.
- Empty files are not mapped (`mmap` of length 0 fails with `EINVAL`); they
  produce zero jobs.
- I tried `madvise` with `MADV_SEQUENTIAL`, `MADV_WILLNEED` and
  `MADV_HUGEPAGE` (one at a time) and measured no difference, so the code
  stays simple without them.

### Why a fixed-size thread pool?

The pool creates `get_nprocs()` threads **once** (never more threads than
jobs) and reuses them for every chunk. A thread per chunk would mean 204
`pthread_create`/`join` pairs for a 213 MB file, and with small chunks it
would spawn thousands of threads competing for the same cores. A pool caps
concurrency at the number of CPUs and pays the creation cost N times in total.

Work is assigned **dynamically**: a worker takes the next job as soon as it
is free, so a slow chunk (e.g. random data, which produces 5× more output)
doesn't hold up work that is still waiting in the queue. `PZIP_VERBOSE=1`
shows the spread, e.g. `per thread: 13 13 13 12 13 ...`.

### The producer-consumer queue

`queue.c` is a circular buffer of `job_t` with `head`, `tail`, `count` and a
`done` flag, all protected by **one mutex**, plus two condition variables:

| Who | Waits while | Wakes others with |
|---|---|---|
| producer `queue_push` | `count == cap && !done` (queue full) | `signal(not_empty)`: one new job, one consumer |
| consumer `queue_pop` | `count == 0 && !done` (queue empty) | `signal(not_full)`: one free slot |
| `queue_close` | – | `broadcast(not_empty)` + `broadcast(not_full)`: **everyone** must notice `done` |

- The wait is always `while (cond) pthread_cond_wait(...)`, never `if`. This
  handles spurious wake-ups, and also the case where another thread takes the
  job between the signal and our wake-up.
- `pthread_cond_wait` releases the mutex and goes to sleep **atomically**, so
  a signal can't be lost between checking the condition and sleeping.
- **Bounded** (capacity 4 × threads) means back-pressure: the producer can
  never run arbitrarily far ahead of the workers.
- Shutdown uses a **done flag** instead of poison pills. `queue_pop` keeps
  returning jobs until the queue is closed **and** empty, then returns 0 and
  the worker exits. (A poison pill, one special "stop" job per worker, would
  work too; the flag avoids fake jobs.)

### Why chained semaphores give ordered output

`sems[i]` means "job *i* may write now". `sems[0]` starts at 1 and all the
others at 0. Each worker does:

```c
rle_encode(chunk i)            // parallel, private buffer
sem_wait(&sems[i]);            // block until job i-1 has written
    write job i's records      // only ONE job can be here at a time
sem_post(&sems[i + 1]);        // hand the baton to job i+1
```

By induction, job *i* can write only after job *i−1* has posted, which happens
only after *i−1* has written, and so on back to job 0. The output order is
therefore the index order, no matter which worker finishes first:

```
time ─────────────────────────────────────────────────────────────────►
worker A  [encode 0]─wait(s0)✓─WRITE 0─post(s1)
worker B  [encode 1 (slow chunk) ...........]─wait(s1)✓─WRITE 1─post(s2)
worker C  [encode 2]─wait(s2)············blocked············✓─WRITE 2─post(s3)
```

Why not just a mutex? A mutex gives mutual exclusion but **no order**: any
waiting thread may get it next. A mutex + condvar + `next_to_write` counter
would work, but every post would `broadcast` and wake all waiters only for
N−1 of them to go back to sleep. With one semaphore per job, each post wakes
exactly the one thread that is next. `sem_post`/`sem_wait` are also memory
synchronisation points (POSIX), so everything job *i* wrote is visible to
job *i+1*.

The array has `total_jobs + 1` entries: the last job posts the extra one, so
no special case is needed.

### How boundary runs are merged

A chunk boundary can split a run (`...aaaa|aaab...`). Because all inputs form
**one stream**, a run can also continue from one file into the next. Each job
therefore **never writes its last run**. It leaves it in the shared
`pending` run (`rle_run_t`, 64-bit count), and the next job deals with it
inside its critical section (`write_merged()` in `main.c`):

```
A. first run of my chunk has the same char as pending?  → pending.count += first.count
                                                   else → write pending; pending = first
   chunk has only ONE run?  → stop here (it stays pending; the next chunk may extend it again)
B. write pending           (record 1 has a different char, so the run is complete)
C. fwrite records 1..n-2   (they start and end inside this chunk: final, copied verbatim)
D. pending = last record   (the next chunk may continue it)
...after the last job, main() writes the final pending run.
```

Worked example, chunks `aaab | bbcc`:

| step | encoded chunk | action | written so far | pending |
|---|---|---|---|---|
| job 0 | `[3a][1b]` | pending empty → pending=3a; write 3a; pending=1b | `[3a]` | `1b` |
| job 1 | `[2b][2c]` | `b`==`b` → pending=3b; write 3b; pending=2c | `[3a][3b]` | `2c` |
| main | – | flush pending | `[3a][3b][2c]` | – |

That equals `wzip("aaabbbcc")`. Step B relies on an invariant: **neighbouring
records of one chunk always hold different characters.** This holds because a
chunk is at most 1 GiB < `INT_MAX`, so no run inside a chunk is ever split.
The tests check this with exact bytes: 1,100,003 × `a` spread over 157,144
tiny chunks still comes out as **one** 5-byte record.

### Race conditions avoided

| Shared state | Accessed by | Protection |
|---|---|---|
| queue `head/tail/count/done` | main (push, close), workers (pop) | queue mutex + condvars |
| `jobs_completed` counter | every worker, main | `stats_lock` mutex |
| `pending` run, `error`, timing stats, `stdout` | the job inside the critical section; main after join | **semaphore chain** (only one job between `sem_wait(i)` and `sem_post(i+1)`), then `pthread_join` |
| `sems[]` | all threads | semaphores are thread-safe by definition |
| mmap'd file data | workers | read-only, and unmapped only **after** all threads are joined |
| a job's encoded output buffer | the worker that owns it | never shared |
| `worker_t.jobs_done` | its own worker; main after join | single writer, join = happens-before |

While building it I caught one race: the producer loop originally checked
`ctx.error` to stop early. That read is outside the semaphore chain, so it
was a data race. I removed it, since the producer doesn't need it.

**Deadlock freedom.** Jobs are pushed in index order and the queue is FIFO,
so whenever some worker holds job *i*, every job < *i* has already been taken
by a worker. The lowest-index job that hasn't written yet therefore has its
semaphore posted (its predecessor is done), so it can always proceed. Every
error path still calls `sem_post`, so no thread is left waiting forever.

**Memory is bounded.** Inputs live in the page cache, not the heap. At most
N encoded chunks exist at once (each worker holds at most one, at most 5× the
chunk size), plus a queue of 4N small job descriptors.

### Clean shutdown

`threadpool_join` → `queue_close` (done flag + broadcast) → workers drain and
exit → `pthread_join` all. Only then: write the final pending run, `fflush`
(write errors are reported), `pthread_mutex_destroy` / `pthread_cond_destroy`
/ `sem_destroy`, `munmap` every file, `free` everything. The order matters:
**threads are joined before the files are unmapped**, because workers read
the mappings. Init failures unwind with `goto` labels in reverse order of
creation.

---

## Testing and verification

| Command | What it checks | Result |
|---|---|---|
| `make` | builds with `-Wall -Wextra -O2 -pthread` | **0 warnings** (also 0 with `-Wpedantic -Wshadow -Wconversion -Wsign-conversion`) |
| `make unit` | `test_rle`: exact bytes, empty/1-byte, growth past 4 KiB, NUL/0xFF bytes, INT_MAX split. `test_queue`: FIFO + wrap-around, close semantics, 1 producer × 4 consumers × 100,000 jobs through a 4-slot queue (each job delivered exactly once, in order), `close` wakes blocked threads | all pass |
| `make test` | 135 end-to-end checks (below) | **135 passed, 0 failed** |
| `make valgrind` | memcheck with `--leak-check=full --errors-for-leak-kinds=all` on 6 scenarios, including tiny chunks and error paths | **"All heap blocks were freed -- no leaks are possible", 0 errors** |
| `make tsan` | ThreadSanitizer build of pzip + queue test, 129 checks (all but the 213 MB files) | **no data races reported** |
| `make asan` | AddressSanitizer + UBSan build, 129 checks | **no errors** |

What `tests/run_tests.sh` covers, for each input and several configurations
(`PZIP_THREADS=1/2/3/16`, `PZIP_CHUNK=1/2/7/4099/65536/1048575`):

1. `pzip` exits with status 0.
2. `cmp` pzip's output against `wzip`'s output (byte for byte).
3. `unzip(pzip output)` equals the concatenated original inputs.

Inputs: the `aaaabbb` example, empty files, a 1-byte file, short text, this
project's own source code, a single repeated character, random bytes (RLE
worst case, includes NUL/0xFF), long and short random runs, files of
1 MiB−1 / 1 MiB / 1 MiB+1 bytes, a run that ends exactly on a chunk boundary,
runs that continue across 5 files (with an empty file in between), 15 mixed
files at once, the same file 3× and 100× on one command line, and a **213 MB**
file. Then a stress loop: 20 runs with 11-byte chunks and 16 threads must
all be identical. Exact-byte checks don't rely on wzip at all, and error
handling is tested too (usage message, missing/unreadable file, directory,
no partial output, bad `PZIP_CHUNK`/`PZIP_THREADS`/`-t`).

Archive mode (`-r`): exact archive bytes for a small file; a nested folder
(empty folder, empty file, binary file, a name with spaces, an executable
script, a run that continues from one file into the next) restored with
`diff -r` identical, and the **archive itself byte-identical** across 1, 3,
16 threads and 7-byte chunks; several files back as separate files; the
213 MB file inside an archive; `-l`; refusing to overwrite without `-o`;
`pzip -r .` not including its own output; symbolic links skipped;
duplicate names, missing inputs and truncated archives rejected; and
hand-made malicious archives (`../evil.txt`, `a/../../evil.txt`, an absolute
path, `./x`, `a//b`, a destination folder that is a symlink) all refused,
with nothing written outside the destination.

**Testing the testers.** A clean sanitizer run only means something if the
tool would have caught the bug. I verified both tools on deliberately broken
copies:

- removing the `sem_wait` → TSan immediately reports a data race on
  `ctx->pending` in `write_merged`;
- leaking one job's buffer → valgrind reports "definitely lost" and exits 99.

---

## Benchmark

`make bench` (`tests/bench.sh`). Input: `tests/data/large.bin`, 213 MB of
mixed data (long runs, short runs, and random bytes) that compresses to 82 MB.
Machine: Intel Core i5-1240P (4 P-cores + 8 E-cores, 16 logical CPUs), WSL2,
gcc 13.3 `-O2`. Each figure is the best of 7 runs, with output to
`/dev/null` and the file already in the page cache.

| Program          | Threads | Time (s) |   MB/s | vs wzip | vs pzip -t 1 |
|------------------|---------|----------|--------|---------|--------------|
| wzip (reference) |       1 |    0.460 |    463 |   1.00x |        0.36x |
| pzip             |       1 |    0.168 |   1270 |   2.74x |        1.00x |
| pzip             |       2 |    0.115 |   1846 |   3.98x |        1.45x |
| pzip             |       4 |    0.098 |   2169 |   4.68x |        1.71x |
| pzip             |       8 |    0.059 |   3592 |   7.75x |        2.83x |
| pzip             |      16 |    0.041 |   5137 |  11.09x |        4.04x |

**How to read this honestly.** pzip with one thread is already 2.7× faster
than wzip, and that has nothing to do with threads. It comes from `mmap` (no
copy into a read buffer) and a tighter inner loop (scan to the end of the run,
then emit, instead of a branch per byte). The **parallel** speedup is the last
column: **4.0× on 16 logical CPUs**.

**Where the time goes.** `PZIP_VERBOSE=1` adds up, over all jobs, the time
workers spend encoding, waiting in `sem_wait` for their turn, and writing.
Median of 5 runs:

| Threads | Wall (s) | Σ encode (s) | Σ waiting for turn (s) | Σ ordered write (s) |
|---|---|---|---|---|
| 1  | 0.180 | 0.173 | 0.000 | 0.004 |
| 2  | 0.112 | 0.169 | 0.048 | 0.004 |
| 4  | 0.101 | 0.187 | **0.203** | 0.005 |
| 8  | 0.056 | 0.204 | **0.222** | 0.005 |
| 16 | 0.038 | 0.274 | **0.290** | 0.007 |

- The serialized write is **not** the bottleneck: about 2% of worker time.
- The real limit is **head-of-line blocking**. With ≥ 4 threads, workers
  spend about half their time idle in `sem_wait`. A worker that finishes job
  *i+1* early can't take new work until the slower job *i* is written,
  because it is holding its result. Chunk costs vary a lot in this file
  (a chunk of long runs encodes much faster than one of short runs), which
  is exactly the case that hurts. This is the price of the required
  "wait for your turn, then write" design; see the improvements below.
- Σ encode grows from 0.17 s to 0.27 s at 16 threads. The likely cause:
  beyond 4 threads the work lands on hyperthread siblings and the slower
  E-cores, and threads compete for memory bandwidth and page-fault handling.

**Chunk-size trade-off** (16 threads):

| Program          | Chunk   | Time (s) |   MB/s | vs wzip | vs pzip -t 1 |
|------------------|---------|----------|--------|---------|--------------|
| pzip             |   4 KiB |    0.948 |    225 |   0.49x |        0.18x |
| pzip             |  64 KiB |    0.085 |   2521 |   5.44x |        1.98x |
| pzip             |   1 MiB |    0.041 |   5154 |  11.12x |        4.06x |
| pzip             |  16 MiB |    0.037 |   5834 |  12.59x |        4.59x |

Tiny chunks are dominated by synchronisation. Each job costs about 15–20 µs of
queue and semaphore hand-offs (futex wake-ups and context switches), so 4 KiB
chunks (52,000 jobs) are slower than single-threaded wzip. 1 MiB keeps
per-job overhead negligible while still giving about 200 jobs to balance over
16 threads. 16 MiB is slightly faster on this one file, but it leaves only
13 jobs: that's fewer than the threads, and a file of a few MB would use only
one or two of them.

---

## Limitations and possible improvements

- **Head-of-line blocking** (measured above). Fix with a **reorder buffer**:
  a worker that isn't next stores its result in `results[i]` and takes the
  next job. Whoever writes job *i* then also writes any consecutive results
  that are ready (or a dedicated writer thread does it). A bounded window of
  in-flight jobs keeps memory capped.
- **One `sem_t` per job** costs 32 bytes per job: fine for 1 MiB chunks,
  32 MB for a million tiny chunks. A ring of K semaphores reused as
  `sems[i % K]` works as long as K exceeds the maximum number of jobs in
  flight (threads + queue capacity).
- **Native `int` count**: the format depends on the machine's endianness and
  `int` size. A portable format would use a fixed little-endian `uint32_t`.
- **mmap caveats**: a file truncated by another process while pzip runs can
  raise `SIGBUS`, and inputs must be regular files (no pipes or stdin). A
  `read()` fallback would cover both. On 32-bit systems, huge files should be
  mapped in windows rather than all at once.
- **RLE itself** expands data without runs by 5×. It's a teaching algorithm;
  the parallel framework would carry over to a real codec (e.g. per-chunk
  DEFLATE, as `pigz` does).
- The run scan could compare 8 to 32 bytes at a time (SWAR/SIMD) instead of
  one byte per iteration.
- **Archive mode** maps every file at once, so a folder with more than about
  65,000 non-empty files would hit Linux's `vm.max_map_count`; mapping files
  lazily (or in batches) would lift that. Symbolic links, owners and
  timestamps are not stored.

---

## Interview notes

**1. Walk me through what happens when I run `./pzip a b > out.z`.**
Main opens, `fstat`s and `mmap`s both files, splits them into 1 MiB chunks,
and creates one semaphore per chunk (`sems[0]=1`, the rest 0). It starts one
worker per CPU and pushes `{pointer, length, index}` jobs into a bounded
queue. Workers pop jobs, RLE-encode them in parallel into private buffers,
then wait on `sems[i]`, write (merging the boundary run), and post
`sems[i+1]`. Main closes the queue, joins the workers, writes the last
pending run, and frees everything.

**2. Why split into chunks instead of giving each thread a file?**
Load balance. File sizes are arbitrary: one 10 GB file would keep a single
thread busy while the others sit idle. Fixed-size chunks give many
similar-sized units of work, and the shared queue hands them out dynamically
to whoever is free. Chunk size is a trade-off: too small and the
synchronisation overhead dominates (4 KiB chunks were slower than
single-threaded); too large and there are too few jobs to balance.

**3. Why `mmap` rather than `read`?**
There's no copy from the page cache into a user buffer, a chunk is just a
pointer and a length, threads read different regions with no shared file
offset or lock, and page faults are spread across the worker threads.
Caveats: `SIGBUS` if the file is truncated underneath us, and it only works
on regular files.

**4. Why a thread pool and a bounded queue?**
The pool creates N threads once instead of one per chunk, which avoids
creation cost and oversubscription. The queue decouples the producer from
the consumers. Bounding it gives back-pressure: the producer blocks on
`not_full` instead of queueing everything at once.

**5. Why is `pthread_cond_wait` in a `while` loop? Signal or broadcast?**
POSIX allows spurious wake-ups, and another thread may take the job between
the signal and our wake-up, so the condition must be re-checked. Push and pop
use `signal` because one job (or one free slot) can only help one waiter.
`close` uses `broadcast` because **every** sleeping worker must wake up, see
`done`, and exit. With `signal` there, `pthread_join` would hang.

**6. How do the chained semaphores guarantee order? Why not a mutex?**
Job *i* waits on `sems[i]`, which is only posted by job *i−1* after it has
written, and `sems[0]` starts at 1. By induction the writes happen in index
order. A mutex gives exclusion but not order. A turn counter with a condvar
works, but every hand-off would broadcast and wake all waiters, while a
semaphore per job wakes exactly the next one. `sem_post`/`sem_wait` also act
as memory barriers, so job *i*'s writes are visible to job *i+1*.

**7. What about a run that crosses a chunk or file boundary? Does `pending` need a lock?**
Each job holds back its last run in a shared `pending` variable. The next job
either adds its first run to it (same character) or writes it out first.
After the last job, main flushes it. Because all files are just a sequence of
jobs, file boundaries are handled the same way as chunk boundaries.
`pending` needs no mutex: it is only touched between `sem_wait(i)` and
`sem_post(i+1)`, so the semaphore chain itself provides mutual exclusion and
ordering, and main reads it only after `pthread_join`.

**8. Can it deadlock?**
No. Jobs are pushed in index order into a FIFO queue, so the lowest-index
unwritten job is always held by a worker whose predecessor has finished, and
it can proceed. The bounded queue can't block this either: the producer only
waits for slots, which workers free as they pop. On errors, workers still
`sem_post` so the chain never stalls. Shutdown uses `broadcast` so no worker
sleeps forever, and the unit test uses an `alarm()` watchdog so a hang would
show up as a failure.

**9. How did you verify correctness and thread safety?**
`wzip` is an independent single-threaded reference that shares no code and
even uses a different I/O method. Every test compares outputs with `cmp` and
checks the round trip with `unzip`. `PZIP_CHUNK=7` creates hundreds of
thousands of tiny jobs so that boundaries land inside runs and threads finish
out of order, and a 20-iteration stress loop checks the result is the same
every time. valgrind finds no leaks or errors, TSan finds no races, and ASan
and UBSan are clean. I also broke the code on purpose (removed the
`sem_wait`, leaked a buffer) to confirm the tools catch those bugs.

**10. How well does it scale, and what would you improve?**
On 16 logical CPUs it runs 11× faster than `wzip` and 4× faster than
single-threaded pzip. Instrumenting showed the ordered write is only about
2% of worker time; the limit is head-of-line blocking, with workers idle
~50% of the time waiting for a slower predecessor. The fix is a reorder
buffer, so finished results are parked and the worker moves on, with a
bounded window to cap memory. Smaller improvements: a semaphore ring instead
of one per job, a portable fixed-width format, and a SIMD run scan.

**11. How did you add folder support without breaking the parallel design?**
Plain mode had to stay byte-identical to `wzip`, so archive mode is a
separate container (`-r`) whose magic starts with a count of 0, which no
plain stream can have. Folders are walked first (sorted, so output is
deterministic), and every file's chunks go through the same queue, pool and
semaphore chain. The only change is inside the ordered critical section: a
file's first chunk writes its header, and its last chunk writes its pending
run, so runs never merge across files. The header stores the original size
instead of the compressed size, so the archive can still stream to stdout.
On extraction, names with `..` or a leading `/` are refused and existing
symlinks are never followed, which blocks "zip slip" attacks.
