# pzip: Complete Project Guide

**Flow diagrams · step-by-step example · code walkthrough · questions and answers**

This file explains the whole project in simple English: what it does, how it
works inside, and answers to the questions people usually ask about it.
For the full technical reference (benchmarks, test list, format details) see
the main [README](../README.md).

---

## Contents

1. [The project in one minute](#1-the-project-in-one-minute)
2. [Flow diagrams](#2-flow-diagrams)
3. [How to build and run](#3-how-to-build-and-run)
4. [One full example: zip and unzip, step by step](#4-one-full-example-zip-and-unzip-step-by-step)
5. [The archive file format, byte by byte](#5-the-archive-file-format-byte-by-byte)
6. [Code walkthrough, file by file](#6-code-walkthrough-file-by-file)
7. [My questions and answers](#7-my-questions-and-answers)
8. [Q&A: design of pzip](#8-qa-design-of-pzip)
9. [Q&A: threads and synchronisation](#9-qa-threads-and-synchronisation)
10. [Q&A: Linux, memory and C](#10-qa-linux-memory-and-c)
11. [Q&A: archive mode and safety](#11-qa-archive-mode-and-safety)
12. [Q&A: testing and performance](#12-qa-testing-and-performance)
13. [Q&A: general and behavioural](#13-qa-general-and-behavioural)
14. [Numbers to remember](#14-numbers-to-remember)
15. [Words explained simply](#15-words-explained-simply)

---

## 1. The project in one minute

### Short version (about 30 seconds)

> I built a file compressor in C called **pzip** that uses multiple threads to
> compress files faster.
>
> The compression itself is simple. It uses run-length encoding, so `aaaabbb`
> becomes "4 a, 3 b". I chose a simple algorithm on purpose, because the
> part I wanted to learn was **multithreading**.
>
> The program cuts a big file into small pieces. Many threads compress the
> pieces at the same time, and the output is still written in the correct
> order. On a 16-core machine it is about **4 times faster** than the
> single-threaded version.
>
> It can also compress a whole folder, and unzip gives back the same files
> and folders.

### Longer version (about 2 minutes, told as a story)

**The problem.** If one thread compresses a 1 GB file, only one CPU core
works and the other cores do nothing. I wanted all cores to work.

**The idea.** Cut the file into 1 MB pieces (chunks). Each piece is a job.
A group of threads takes jobs and compresses them in parallel.

**Problem 1: creating threads costs time.** I don't create a new thread for
every piece. I made a **thread pool**: a fixed number of threads (one per CPU
core), created once and reused for all jobs. The main thread puts jobs into a
**queue**, and the workers take jobs out. A **mutex** protects the queue, and
**condition variables** let threads sleep when the queue is empty or full.

**Problem 2: the output order.** The threads finish in random order, but the
output must be in the right order, so piece 2 cannot be written before
piece 1. Every job gets its own **semaphore**. Job 0 can write immediately.
Every other job waits until the job before it has written and signals it.
It works like passing a baton in a relay race. Compression runs in parallel,
and only the writing waits in line.

**Problem 3: runs cut in half.** When you cut a file, a run like `aaaaaa` can
be split between two pieces, which would give "3 a, 3 a" instead of "6 a".
So each job holds back its last run, and the next job checks whether it
starts with the same letter. If it does, the two are joined. Because of this,
the output is **exactly the same** as a single-threaded compressor.

**Folders.** I added an archive mode (`-r`). Before each file's data I write
a small header with the name, permissions and size. Unzip reads the headers
and creates the folders and files again. It refuses dangerous names like
`../` so a bad archive cannot write outside the target folder.

**Testing.** Multithreaded bugs appear randomly, so I compared the output byte
by byte with a simple single-threaded reference program. I forced tiny chunks
to create many edge cases, and ran **ThreadSanitizer** (finds data races) and
**AddressSanitizer** (finds memory bugs). There are 135 end-to-end tests, and
all of them pass.

---

## 2. Flow diagrams

GitHub draws the diagrams below automatically. Plain-text versions are at the
end of this section.

### 2.1 The big picture

```mermaid
flowchart LR
    IN["Your files<br/>and folders"] --> PZ["pzip<br/>compress with N threads"]
    PZ -->|"plain mode"| Z["out.z<br/>one RLE stream"]
    PZ -->|"archive mode -r"| PA["backup.pz<br/>names + folders + data"]
    Z --> U1["./unzip out.z > file"]
    PA --> U2["./unzip -d DIR backup.pz"]
    U1 --> O1["Original bytes<br/>on stdout"]
    U2 --> O2["Same files and folders<br/>created again on disk"]
```

### 2.2 What `pzip` does, phase by phase

```mermaid
flowchart TD
    S(["Start: ./pzip -r pro > pro.pz"]) --> P["Read options<br/>-t threads, -r archive"]
    P --> A{"Archive mode?"}
    A -- yes --> L["Phase 0: walk the folders<br/>make a sorted list of files and folders"]
    A -- no --> M
    L --> M["Phase 1: mmap every file<br/>count chunks = jobs"]
    M --> SEM["Phase 2: one semaphore per job<br/>sems[0] = 1, all others = 0"]
    SEM --> MAG["Archive mode: write magic + version"]
    MAG --> POOL["Phase 3: start N worker threads<br/>N = number of CPU cores"]
    POOL --> PUSH["Phase 4: main thread pushes jobs<br/>into the bounded queue, in order"]
    PUSH --> WORK["Workers: take job, compress in parallel,<br/>wait for turn, write, pass the turn"]
    WORK --> JOIN["Phase 5: close the queue,<br/>join all threads"]
    JOIN --> FIN["Phase 6: write the last pending run,<br/>or the remaining headers + E"]
    FIN --> CLEAN["Phase 7: destroy semaphores,<br/>munmap files, free memory"]
    CLEAN --> E(["Done"])
```

### 2.3 What every worker thread does

```mermaid
flowchart TD
    A["queue_pop: take the next job<br/>sleep if the queue is empty"] --> B{"Got a job?"}
    B -- "no: queue closed and empty" --> X(["Thread exits"])
    B -- yes --> C["rle_encode the chunk<br/>into a private buffer<br/>THIS PART RUNS IN PARALLEL"]
    C --> D["sem_wait sems[i]<br/>wait for my turn"]
    D --> F1{"First chunk of a file?<br/>archive mode"}
    F1 -- yes --> H["Write headers of the<br/>entries up to this file"]
    F1 -- no --> G
    H --> G["write_merged:<br/>join with the pending run,<br/>write the finished runs,<br/>keep the last run pending"]
    G --> L1{"Last chunk of a file?<br/>archive mode"}
    L1 -- yes --> I["Write the pending run now"]
    L1 -- no --> J
    I --> J["sem_post sems[i+1]<br/>give the turn to the next job"]
    J --> A
```

### 2.4 The semaphore chain (the "relay race")

```mermaid
flowchart LR
    S0(["sems[0] starts at 1"]) --> J0["Job 0<br/>wait - write - post"]
    J0 -- "post sems[1]" --> J1["Job 1<br/>wait - write - post"]
    J1 -- "post sems[2]" --> J2["Job 2<br/>wait - write - post"]
    J2 -- "post sems[3]" --> J3["..."]
```

Compression happens in any order. **Writing** always happens in the order
0 → 1 → 2 → ...

### 2.5 Threads working together (one possible timing)

This is the example from [section 4](#4-one-full-example-zip-and-unzip-step-by-step)
with 2 worker threads.

```mermaid
sequenceDiagram
    participant M as Main thread
    participant Q as Job queue
    participant W1 as Worker 1
    participant W2 as Worker 2
    participant O as Output pro.pz

    M->>O: magic PZAR + version 1
    M->>Q: push job 0 = aaaa
    M->>Q: push job 1 = abbb
    M->>Q: push job 2 = xxyy
    Q->>W1: pop job 0
    Q->>W2: pop job 1
    par compress at the same time
        W1->>W1: encode aaaa to [4a]
    and
        W2->>W2: encode abbb to [1a][3b]
    end
    Note over W2: sem_wait sems[1] - waits for job 0
    W1->>O: headers D pro and F pro/a.txt
    Note over W1: keeps 4a pending, does not write it yet
    W1->>W2: sem_post sems[1]
    Q->>W1: pop job 2
    W1->>W1: encode xxyy to [2x][2y]
    Note over W1: sem_wait sems[2] - waits for job 1
    W2->>O: [5a] because 4a + 1a are joined, then [3b]
    W2->>W1: sem_post sems[2]
    W1->>O: headers D pro/docs and F pro/docs/b.txt, then [2x][2y]
    M->>M: close queue and join workers
    M->>O: E = end of archive
```

### 2.6 What `unzip` does

```mermaid
flowchart TD
    A(["./unzip -d out pro.pz"]) --> B["Read options -l -o -d"]
    B --> C["make_dest: create folder out<br/>open it as dest_fd"]
    C --> D["Read the first 8 bytes"]
    D --> E{"Is it the magic<br/>00 00 00 00 PZAR?"}
    E -- no --> P["Plain stream: decode records<br/>and print bytes to stdout"]
    E -- yes --> V["Check version = 1"]
    V --> R["Read 1 byte: entry type"]
    R --> T{"Type?"}
    T -- "E" --> Z{"Any bytes after E?"}
    Z -- yes --> ERR(["Error: corrupt archive"])
    Z -- no --> DONE(["Done"])
    T -- "D or F" --> H["Read mode, name length, name"]
    H --> S{"Is the name safe?<br/>not absolute, no .. or . or empty part"}
    S -- no --> BAD(["Refuse: unsafe name"])
    S -- yes --> K{"D or F?"}
    K -- "D" --> MK["mkdirat the folder<br/>never through a symlink"]
    K -- "F" --> OF["Read size, openat the file<br/>O_EXCL + O_NOFOLLOW"]
    OF --> CD["copy_data: read 5-byte records,<br/>write count x char,<br/>stop when total = size"]
    CD --> CL["Close the file"]
    MK --> R
    CL --> R
```

### 2.7 Plain-text versions

```
PZIP (compress)
===============
  files/folders
       |
       v
  [Phase 0] walk folders (archive mode)  -> list: D pro, F pro/a.txt, D pro/docs, ...
  [Phase 1] mmap files, cut into 1 MiB chunks -> jobs 0..N-1
  [Phase 2] semaphores: sems[0]=1, others 0
  [Phase 3] start thread pool (N = CPU cores)
  [Phase 4] main thread = PRODUCER
                 |
                 v
        +-------------------+      worker 1:  pop -> encode -> wait sems[i] -> write -> post sems[i+1]
        |  bounded FIFO     | ---> worker 2:  pop -> encode -> wait sems[i] -> write -> post sems[i+1]
        |  job queue        |      worker N:  ...
        |  mutex + 2 condvar|
        +-------------------+
                 |
  [Phase 5] close queue, pthread_join all workers
  [Phase 6] write last pending run (plain) / remaining headers + 'E' (archive)
  [Phase 7] free everything


UNZIP (decompress)
==================
  read 8 bytes --> magic?  no  --> plain: decode records --> stdout
                      |
                     yes
                      v
  version == 1 ?
  loop:  type = 'D' -> check name -> mkdirat
         type = 'F' -> check name -> openat -> decode records until size reached -> close
         type = 'E' -> stop (no bytes may follow)
```

---

## 3. How to build and run

```bash
cd ~/Parallel_Zip/pzip
make                      # builds ./pzip, ./wzip and ./unzip
```

### Plain mode: one or more files become ONE compressed stream

```bash
./pzip a.txt > out.z                 # compress
./unzip out.z > a_copy.txt           # decompress (printed to stdout, so use >)
cmp a.txt a_copy.txt && echo SAME    # check that it is identical
```

### Archive mode: keep file names and folders

```bash
./pzip -r myfolder > backup.pz       # compress a folder (and everything inside)
./pzip -r a.txt b.txt c.txt > abc.pz # several files, restored as separate files
./unzip -l backup.pz                 # list what is inside (creates nothing)
./unzip -d restored backup.pz        # extract into the folder "restored"
./unzip -o -d restored backup.pz     # -o = allowed to overwrite existing files
diff -r myfolder restored/myfolder && echo SAME
```

### Options and settings

| What | How | Default |
|---|---|---|
| Number of threads | `./pzip -t 4 file` or `PZIP_THREADS=4` | number of CPU cores |
| Chunk size | `PZIP_CHUNK=4096 ./pzip file` | 1 MiB |
| Show statistics | `PZIP_VERBOSE=1 ./pzip file > out.z` | off |
| Archive mode | `-r` | off |

### Tests

```bash
make test       # unit tests + 135 end-to-end tests
make tsan       # ThreadSanitizer: looks for data races
make asan       # AddressSanitizer + UBSan: looks for memory bugs
make bench      # speed: wzip vs pzip with 1, 2, 4, 8, 16 threads
```

---

## 4. One full example: zip and unzip, step by step

The example folder:

```
pro/
├── a.txt        → "aaaaabbb"   (8 bytes)
└── docs/
    └── b.txt    → "xxyy"       (4 bytes)
```

To keep it small, the chunk size here is **4 bytes** instead of 1 MiB. The
output is byte-for-byte the same with either chunk size.

```bash
PZIP_CHUNK=4 PZIP_THREADS=2 ./pzip -r pro > pro.pz
./unzip -d out pro.pz
```

### PART 1: ZIP

**Step 1: make a list of everything** (`archive_collect`, `walk` in `src/archive.c`).
Folders are read in sorted order, depth-first, so a folder always comes
before what is inside it:

```
entries[0]  D  pro
entries[1]  F  pro/a.txt        8 bytes
entries[2]  D  pro/docs
entries[3]  F  pro/docs/b.txt   4 bytes
```

**Step 2: mmap each file and cut it into chunks (jobs).** Folders have no data,
so they get no jobs:

```
job 0:  "aaaa"  from a.txt   flags = FIRST          (first chunk of a.txt)
job 1:  "abbb"  from a.txt   flags = LAST           (last chunk of a.txt)
job 2:  "xxyy"  from b.txt   flags = FIRST + LAST   (b.txt fits in one chunk)
```

**Step 3: semaphores, then the magic.**

```
sems[0] = 1   ← job 0 may write immediately
sems[1] = 0   ← job 1 must wait
sems[2] = 0   ← job 2 must wait
sems[3] = 0   (extra one: the last job posts it, nobody waits on it)
```

Output so far: `00 00 00 00 P Z A R` + version `01`.

**Step 4: start 2 threads. The main thread pushes jobs 0, 1, 2 into the queue.**
Each worker takes a job and compresses it **at the same time** as the other,
into its own private buffer:

```
job 0:  "aaaa"  → [4 a]
job 1:  "abbb"  → [1 a] [3 b]
job 2:  "xxyy"  → [2 x] [2 y]
```

Nothing has been written yet. Each job now waits for its turn with `sem_wait(sems[i])`.

**Step 5: write in order, one job at a time.**

- **Job 0** (`sems[0]` is 1, so it goes first):
  - FIRST chunk, so it writes the headers up to its file: `D pro` and `F pro/a.txt size=8`.
  - Its records are `[4a]`. It does **not** write its last run, because the next chunk may continue it, so `pending = 4a`.
  - It calls `sem_post(sems[1])`.
- **Job 1:**
  - Its first run is `1a` and pending is `4a`. **Same letter**, so they are joined: `pending = 5a`.
  - Its next run is `b`, a different letter, so `5a` is finished. It **writes [5a]**.
  - Its last run `3b` becomes pending.
  - LAST chunk of the file, so it **writes [3b]** now and empties pending.
  - It calls `sem_post(sems[2])`.
- **Job 2:**
  - FIRST chunk, so it writes `D pro/docs` and `F pro/docs/b.txt size=4`.
  - It **writes [2x]** and keeps `2y` pending.
  - LAST chunk, so it **writes [2y]**.
  - It calls `sem_post(sems[3])`.

If job 2 finishes compressing first, it simply waits at `sem_wait(sems[2])`.
Threads can **compress** in any order, but they always **write** in order.

**Step 6: finish.** Main closes the queue, joins the threads, writes `E`
(end), flushes stdout and frees everything.

### PART 2: UNZIP

**Step 1:** `make_dest("out")` creates `out` and opens it as `dest_fd`. Every
path from now on is created **inside** `out` (`mkdirat`, `openat`).

**Step 2:** `decode_file` reads the first 8 bytes. They are the magic, so it is
an archive and `read_archive()` is called. The version byte `01` is OK.

**Step 3:** read entries one by one until `E`:

| Read from file | Check | Action | Result |
|---|---|---|---|
| `D`, 0755, `"pro"` | safe name ✔ | `mkdirat(dest_fd, "pro", 0755)` | `out/pro/` |
| `F`, 0644, `"pro/a.txt"`, size 8 | safe name ✔ | `openat(... O_CREAT, O_EXCL, O_NOFOLLOW)` | new empty file |
| record `[5a]` | 5 ≤ 8 left ✔ | write `aaaaa` | 3 left |
| record `[3b]` | 3 ≤ 3 left ✔ | write `bbb` | 0 left → close file |
| `D`, `"pro/docs"` | ✔ | `mkdirat` | `out/pro/docs/` |
| `F`, `"pro/docs/b.txt"`, size 4 | ✔ | `openat` | new empty file |
| `[2x]` `[2y]` | 2 + 2 = 4 ✔ | write `xxyy` | close file |
| `E` | no bytes after it ✔ | stop | finished |

**How does unzip know where one file ends?** By the **size**. It reads records
until their counts add up to exactly the size (5 + 3 = 8). The next byte must
be the type of the next entry.

Real output:

```
    created: pro/
  extracted: pro/a.txt
    created: pro/docs/
  extracted: pro/docs/b.txt
```

---

## 5. The archive file format, byte by byte

These are the real bytes of `pro.pz` from the example (`xxd pro.pz`):

```
00 00 00 00 50 5A 41 52      magic "\0\0\0\0PZAR"
01                           version 1

44                           'D' folder
ED 01 00 00                  mode 0x1ED = 0755 (little-endian)
03 00                        name length 3
70 72 6F                     "pro"

46                           'F' file
A4 01 00 00                  mode 0x1A4 = 0644
09 00                        name length 9
70 72 6F 2F 61 2E 74 78 74   "pro/a.txt"
08 00 00 00 00 00 00 00      size 8 (original bytes)
05 00 00 00 61               record [5]'a'
03 00 00 00 62               record [3]'b'      5 + 3 = 8 ✔

44  ED 01 00 00  08 00  "pro/docs"              'D' folder
46  A4 01 00 00  0E 00  "pro/docs/b.txt"        'F' file
04 00 00 00 00 00 00 00      size 4
02 00 00 00 78               [2]'x'
02 00 00 00 79               [2]'y'             2 + 2 = 4 ✔

45                           'E' end of archive
```

| Field | Size | Meaning |
|---|---|---|
| magic | 8 bytes | `00 00 00 00 'P' 'Z' 'A' 'R'` |
| version | 1 byte | `1` |
| type | 1 byte | `D` folder, `F` file, `E` end |
| mode | 4 bytes LE | permissions such as 0755 |
| name length | 2 bytes LE | 1 to 4095 |
| name | that many bytes | relative path with `/`, for example `pro/docs/b.txt` |
| size (F only) | 8 bytes LE | original file size |
| data (F only) | records | 5-byte RLE records whose counts add up to `size` |

A plain RLE record is always **5 bytes**: a 4-byte count (native `int`)
followed by 1 character. For example, `aaaabbb` becomes `[4]['a'][3]['b']`,
which is 10 bytes.

---

## 6. Code walkthrough, file by file

| File | What it does | Important parts |
|---|---|---|
| `src/main.c` | The program `pzip`: options, mmap, jobs, semaphores, ordered writing | `parse_config`, `map_file`, `compress_job`, `write_merged`, `write_headers_until`, `flush_pending`, `main` (phases 0–7) |
| `src/rle.c` + `include/rle.h` | Run-length encoding of one chunk into a growing buffer | `rle_encode`, `rle_get_record`, `rle_write_run` (splits runs bigger than INT_MAX) |
| `src/queue.c` + `include/queue.h` | Bounded FIFO job queue: circular buffer, 1 mutex, 2 condition variables | `queue_push`, `queue_pop`, `queue_close` (broadcast) |
| `src/threadpool.c` + `include/threadpool.h` | Fixed-size pool of worker threads that pull jobs from the queue | `worker_main`, `threadpool_create`, `threadpool_join`, `threadpool_destroy` |
| `src/archive.c` + `include/archive.h` | Archive mode: walk folders, check names, write headers | `archive_collect`, `walk` (scandir + lstat), `archive_check_unique`, `archive_write_header` |
| `tools/unzip.c` | Decompressor for plain streams and archives, with safe extraction | `decode_file`, `decode_plain`, `read_archive`, `safe_name`, `ensure_dir`, `extract_file`, `copy_data`, `emit_run` |
| `tools/wzip.c` | Simple single-threaded reference compressor; shares no code with pzip | used by the tests: `pzip` output must equal `wzip` output |
| `tests/test_rle.c` | Unit tests for RLE: exact bytes, empty input, buffer growth, runs > INT_MAX | |
| `tests/test_queue.c` | Unit tests for the queue: FIFO order, close, 1 producer + 4 consumers with 100,000 jobs, `alarm()` watchdog | |
| `tests/run_tests.sh` | 135 end-to-end tests: pzip == wzip, unzip(pzip(x)) == x, errors, archive mode, unsafe names | |
| `tests/gen_data.sh` | Creates the test files (empty, 1 byte, exactly 1 MiB, ±1 byte, random, 213 MB mixed) | |
| `tests/bench.sh` | Timing table for different thread counts and chunk sizes | |
| `Makefile` | `make`, `make test`, `make tsan`, `make asan`, `make valgrind`, `make bench` | |

### The three key pieces of code

**1. The job a worker runs** (`compress_job` in `src/main.c`):

```c
rle_encode(job->data, job->len, &out);   // 1. PARALLEL: compress into private buffer
sem_wait(&ctx->sems[job->index]);        // 2. wait for my turn
    write headers (first chunk of a file, archive mode)
    write_merged(ctx, &out);             //    join with pending run, write
    flush_pending (last chunk of a file, archive mode)
sem_post(&ctx->sems[job->index + 1]);    // 3. give the turn to the next job
```

**2. Joining runs across chunks** (`write_merged`):

```c
first = record 0 of my chunk;
if (pending.ch == first.ch)  pending.count += first.count;   // same letter: join
else { write(pending); pending = first; }                    // different: old run is finished
if (only one record) return;          // whole chunk is one run: keep it pending
write(pending);                       // record 1 has a different letter, so pending is finished
write(records 1 .. n-2);              // middle runs are final: one fwrite
pending = record n-1;                 // hold back the last run
```

**3. The queue** (`queue_pop` in `src/queue.c`):

```c
pthread_mutex_lock(&q->lock);
while (q->count == 0 && !q->done)            // WHILE, not if
    pthread_cond_wait(&q->not_empty, &q->lock);
if (q->count == 0) { unlock; return 0; }     // closed and empty: thread should exit
*out = q->buf[q->head];
q->head = (q->head + 1) % q->cap;            // circular buffer
q->count--;
pthread_cond_signal(&q->not_full);           // wake the producer if it waits
pthread_mutex_unlock(&q->lock);
```

---

## 7. My questions and answers

**Q: How do I run this project?**
Run `make` inside the `pzip` folder (not the parent folder). Then
`./pzip file > out.z` and `./unzip out.z > copy`. For folders use
`./pzip -r folder > backup.pz` and `./unzip -d restored backup.pz`.
There is no `build` command; `make` does the building.

**Q: Why is `out.z` (30 bytes) bigger than `a.txt` (6 bytes)?**
Every run costs 5 bytes (4-byte count + 1 char). If a file has no repeated
characters, every byte becomes its own run: 6 bytes → 6 runs × 5 = 30 bytes.
RLE only makes files smaller when they contain long runs like `aaaaaaaa`.
In the worst case it makes a file 5 times bigger. That is normal for RLE.

**Q: Does unzip only print the content, or does it save a file?**
- **Plain `.z` file:** unzip prints the original bytes to the screen
  (stdout). To save them, redirect: `./unzip out.z > restored.txt`.
- **Archive `.pz` file (made with `-r`):** unzip **creates the files and
  folders on disk** by itself. It prints only progress lines like
  `extracted: pro/a.txt`.

**Q: Can it put many files or a folder into one file and unzip them separately?**
Yes, with archive mode: `./pzip -r a.txt b.txt c.txt > abc.pz` or
`./pzip -r myfolder > backup.pz`. Then `./unzip -d out abc.pz` gives back
`a.txt`, `b.txt` and `c.txt` as separate files, and folders come back with
the same structure and permissions.

**Q: I ran `./unzip out.z > pro1`. Why was no folder `pro1` created?**
For an archive, `>` does **not** choose the folder. It only sends the
progress messages ("created: pro/") into a file called `pro1`. The files were
extracted into the current folder. To choose the folder, use `-d`:
`./unzip -d pro1 out.z`. The message "already exists" means a file with that
name was already there; unzip never overwrites unless you add `-o`.

**Q: Why did `./pzip pro > out.z` fail?**
`pro` is a folder. Plain mode only takes files. Use `./pzip -r pro > out.z`.

**Q: Useful Linux commands I needed**

```bash
mkdir -p pro/docs          # make folders (and parents)
mv a.txt b.txt c.txt pro/  # move files into a folder
cp -r pro pro_copy         # copy a folder
ls -R pro                  # list a folder and everything inside
rm -r pro1                 # delete a folder that is NOT empty (careful!)
rmdir pro1                 # delete a folder only if it IS empty
cd ..                      # go up one folder (space is needed: "cd..")
stat -c %s out.z           # size of a file in bytes
xxd out.z                  # show the bytes of a file in hex
```

**Q: How does unzip rebuild the files and folders?**
The archive is a list of entries in order. Each entry has a type (folder or
file), the permissions, the **full relative path** (like `pro/docs/b.txt`),
and, for files, the original size followed by the RLE records. pzip always
writes a folder before the things inside it, so unzip just reads the entries
in order:
- folder → `mkdirat`
- file → `openat`, then decode records until their counts add up to the
  size, then close

All paths are created relative to the destination folder (`-d`). Unsafe
names are refused. See [section 4](#4-one-full-example-zip-and-unzip-step-by-step).

**Q: How many threads does the project use?**
It is not a fixed number. By default it is **one worker per CPU core**
(`get_nprocs()`), so 16 on a 16-core machine, plus the main thread, which is
the producer. You can change it with `-t N` or `PZIP_THREADS=N` (1 to 1024).
It never starts more threads than there are jobs: a 3 MB file has 3 chunks,
so it gets 3 threads. Threads are created once and reused. The queue holds
4 jobs per thread. `unzip` is single-threaded.

**Q: How should I explain this project in an interview?**
See [section 1](#1-the-project-in-one-minute). Start with the 30-second
version and stop. Let them ask questions. Use the `aaaabbb → 4a 3b` example
and draw the pipeline if you can.

---

## 8. Q&A: design of pzip

**Q: What is run-length encoding?**
It replaces a run of the same byte with "count + byte". `aaaabbb` becomes
`[4]a [3]b`. It is very fast and works well on data with long runs (simple
images, sparse files), but badly on normal text.

**Q: Why did you choose RLE and not a real algorithm like gzip?**
The goal was to learn parallel programming. RLE is simple, so all the
difficulty is in the threads: splitting, ordering, and joining at the
boundaries. The framework does not depend on RLE. You could replace
`rle_encode` with per-chunk DEFLATE (like `pigz` does) and keep the pool,
queue and semaphore chain.

**Q: Why cut files into chunks instead of giving one file to each thread?**
Load balancing. One 10 GB file would keep one thread busy while the others
do nothing. Fixed-size chunks give many similar jobs, and the shared queue
gives each job to whichever thread is free.

**Q: Why 1 MiB chunks?**
It is a trade-off. Small chunks create many jobs, and each job costs about
15–20 µs of queue and semaphore overhead. With 4 KiB chunks pzip was even
slower than single-threaded wzip. Very big chunks give too few jobs: with
16 MiB chunks a 50 MB file has only 3 jobs for 16 threads. 1 MiB keeps the overhead
small and still gives enough jobs to balance.

**Q: Walk me through `./pzip a b > out.z`.**
Main maps both files with `mmap`, cuts them into 1 MiB chunks and creates one
semaphore per chunk (`sems[0]=1`, the rest 0). It starts one worker per core
and pushes `{pointer, length, index}` jobs into a bounded queue. Workers take
jobs, encode them in parallel into private buffers, wait on `sems[i]`, write
(joining the boundary run), and post `sems[i+1]`. Main closes the queue,
joins the workers, writes the last pending run, and frees everything.

**Q: Why is the output exactly the same as single-threaded wzip?**
Two things make sure of it. The writes happen in chunk order (semaphore
chain), and runs that cross a chunk border are joined (pending run). With
both, the output cannot depend on the number of threads or the chunk size.
The tests check this with `cmp`.

**Q: In plain mode, what happens when a run continues from one file to the next?**
All inputs are treated as one stream, like `cat f1 f2 | wzip`. A file border
is handled exactly like a chunk border, so `f1 = "aa"` and `f2 = "aab"` give
`[4a][1b]`.

**Q: Why does the main thread not compress too?**
The main thread is the producer. It pushes jobs and then mostly sleeps,
because the queue is full. That keeps the design simple: one producer,
N consumers. It uses almost no CPU, so all N cores are free for the workers.

**Q: Why is the queue bounded? Why 4 slots per thread?**
A bounded queue gives **back-pressure**: when the queue is full the producer
waits instead of creating all jobs at once. 4 per thread is enough that a
free worker almost always finds a job waiting. Here each job is small (a
pointer and a length), so the bound mainly keeps memory use constant; it
would matter more if creating a job was expensive.

**Q: How much memory does pzip use for output?**
Each worker holds one output buffer, and it cannot take a new job until it
has written that buffer. So at most N buffers exist at the same time. A
1 MiB chunk can become at most 5 MiB (worst case of RLE), so the limit is
about N × 5 MiB, whatever the file size.

**Q: Is the output deterministic?**
Yes. The same input always gives the same bytes, with any number of threads
and any chunk size. In archive mode, folders are sorted with `strcmp` (byte
order, not the language settings), so the same folder always gives the same
archive.

---

## 9. Q&A: threads and synchronisation

**Q: Process vs thread?**
A process has its own memory. Threads inside one process **share** memory
(heap, global variables, open files), but each thread has its own stack and
registers. That is why threads are fast to communicate, and also why they
need locks.

**Q: What do the threads share in pzip, and how is each thing protected?**

| Shared thing | Protected by |
|---|---|
| The mapped input files | Nothing needed: read-only |
| The job queue | Mutex + 2 condition variables |
| `stdout`, `pending`, `next_header`, `error` | The semaphore chain (only one job at a time is between `sem_wait` and `sem_post`) |
| `jobs_completed` counter | `stats_lock` mutex |
| `jobs_done` per worker | Not shared: each worker writes only its own; main reads it after `pthread_join` |
| Each job's output buffer | Not shared: private to the worker |

**Q: What is a race condition? Give an example from this project.**
Two threads use the same data at the same time, at least one writes, and
nothing orders them, so the result depends on timing. Example: without
`sem_wait`, two workers could write to stdout at the same time, and records
of chunk 1 and chunk 2 would get mixed up. During testing I removed the
`sem_wait` on purpose, and ThreadSanitizer reported it.

**Q: Mutex vs semaphore?**
A **mutex** is a lock with an owner. The same thread locks and unlocks it,
and it gives "only one at a time". A **semaphore** is a counter: `wait`
decreases it (and sleeps at 0), `post` increases it, and **any** thread can
post. pzip needs "job i lets job i+1 go", which is a signal from one thread
to another, so a semaphore fits. Unlocking a mutex from a different thread
is not allowed.

**Q: Why not one mutex for writing?**
A mutex gives exclusion but **not order**. Job 5 could get the lock before
job 4, and the output would be wrong.

**Q: Why one semaphore per job and not a "turn" counter with a condition variable?**
That also works, but each hand-off would need `broadcast`, which wakes
**all** waiting workers so they can check whose turn it is. Most of them go
back to sleep. With one semaphore per job, exactly the right thread wakes up.

**Q: Why does `sems` have `total_jobs + 1` entries?**
The last job also posts `sems[i+1]`. The extra semaphore means the code
needs no special case for the last job. Nobody ever waits on it.

**Q: What is a condition variable?**
It lets a thread sleep until something becomes true, for example "the queue
is not empty". It is always used with a mutex. `pthread_cond_wait` unlocks
the mutex and goes to sleep **in one atomic step**, so a signal cannot be
lost between checking and sleeping. When it wakes up, it locks the mutex
again.

**Q: Why is `pthread_cond_wait` inside a `while` loop and not an `if`?**
1. POSIX allows **spurious wake-ups**: a thread can wake up without a
   signal.
2. Another thread may take the job between the signal and our wake-up.

So after waking up, the thread must check the condition again.

**Q: `signal` or `broadcast`?**
Push and pop use `signal`, because one new job (or one free slot) can help
only one waiting thread. `queue_close` uses `broadcast`, because **every**
sleeping worker must wake up, see `done`, and exit. With `signal` there,
some workers would sleep forever and `pthread_join` would hang.

**Q: What is a deadlock? Can pzip deadlock?**
A deadlock is when threads wait for each other forever. The four conditions
are mutual exclusion, hold and wait, no preemption, and circular wait.
pzip cannot deadlock:
- Jobs go into a **FIFO** queue in index order, so the oldest unwritten job
  is always already taken by a worker, and its predecessor has finished, so
  it can always continue.
- The producer waits only for free slots, which workers create when they pop.
- If an error happens, workers still `sem_post`, so the chain never stops.
- Shutdown uses `broadcast`, so no worker sleeps forever.
- The queue unit test has an `alarm()` watchdog: a hang becomes a test
  failure.

**Q: What would happen if the queue was LIFO (a stack) instead of FIFO?**
Then a high-numbered job could be taken before a low one. If all workers held
later jobs, they would all wait for an earlier job that nobody had taken yet.
That is a deadlock. FIFO order is part of the correctness argument.

**Q: Why does `pending` not need a mutex?**
It is only touched between `sem_wait(sems[i])` and `sem_post(sems[i+1])`.
The chain makes sure only one job is ever in that region, so the chain itself
works as the lock. `sem_post` and `sem_wait` are also memory barriers, so
what job i wrote is visible to job i+1. Main reads `pending` only after
`pthread_join`.

**Q: What is a thread pool and why use one?**
A fixed group of threads created once that keep taking jobs from a queue.
Creating a thread for each chunk would be slow (each `pthread_create` costs
time and stack memory) and could create thousands of threads that fight for
the CPU (context switching). The pool creates N threads in total.

**Q: Why use as many threads as CPU cores?**
Compression is CPU-bound: the threads compute and do not wait for the disk.
More threads than cores only adds context switching, and fewer leaves cores
idle.

**Q: How do the worker threads stop?**
With a **done flag**. `threadpool_join` calls `queue_close`, which sets
`done = 1` and broadcasts. Workers keep taking jobs until the queue is
**closed and empty**; then `queue_pop` returns 0 and the thread returns.
Main then calls `pthread_join` on every thread. The other common method is a
"poison pill" (one special stop job per worker); the flag does the same
without fake jobs.

**Q: What is dynamic load balancing?**
Jobs are not given to threads in advance (not "thread 1 gets chunks 1, 5,
9..."). Each worker takes the next job when it is free. A slow chunk never
blocks other threads from taking work.

**Q: Busy waiting vs blocking. Which does pzip use?**
Blocking. `pthread_cond_wait` and `sem_wait` put the thread to sleep in the
kernel, so it uses no CPU while waiting. Busy waiting (a loop that keeps
checking) would waste a core.

**Q: Why does the code retry `sem_wait` on `EINTR`?**
`sem_wait` can return early with the error `EINTR` if a signal arrives. If
the code did not retry, the job would write without having its turn. The
loop `while (sem_wait(s) != 0 && errno == EINTR);` waits again.

**Q: Could you use atomic operations instead of the `stats_lock` mutex?**
Yes. `jobs_completed` is a simple counter, so an atomic increment
(`atomic_fetch_add`) would work without a lock. It changes nothing in speed
here, because it is updated once per 1 MiB job.

**Q: What is false sharing? Does pzip have it?**
When two threads write to different variables that sit on the same CPU
cache line, the cache line moves between cores again and again, which is
slow. The `jobs_done` counters of neighbouring workers are next to each
other in an array, so in theory this can happen. But each counter changes
only once per 1 MiB job, so the effect is too small to measure. If it
mattered, each counter could be padded to 64 bytes.

**Q: Is `fwrite` thread-safe? Then why the semaphores?**
POSIX stdio functions lock the `FILE` during each call, so one `fwrite` is
never torn in half. But that gives **no order** between threads. The
semaphore chain is needed for the order, and it also means only one thread
writes at a time anyway.

---

## 10. Q&A: Linux, memory and C

**Q: What is `mmap` and why use it instead of `read`?**
`mmap` maps a file into the process's memory, so the file looks like an array.
- No copy from the kernel's page cache into a user buffer.
- A chunk is just `pointer + length`, so cutting the file costs nothing.
- Threads read different parts at the same time with no shared file offset
  and no lock.
- Pages are loaded only when touched (page faults), and those faults are
  spread across the worker threads.

**Q: What are `PROT_READ` and `MAP_PRIVATE`?**
`PROT_READ`: the memory is read-only. `MAP_PRIVATE`: our mapping is private,
and any change would not go back to the file (we never change it anyway).

**Q: Why is the file descriptor closed right after `mmap`?**
The mapping keeps its own reference to the file, so the descriptor is not
needed. Closing it early avoids the open-files limit when many files are
used.

**Q: What about empty files?**
`mmap` with length 0 is an error, so empty files are not mapped. They create
0 jobs. In archive mode they still get a header with size 0.

**Q: What are the risks of `mmap`?**
If another program makes the file shorter while pzip is reading it, the
process can get `SIGBUS`. It also only works with regular files, not pipes
or stdin. A `read()` fallback would solve both. On 32-bit systems a huge
file should be mapped in pieces.

**Q: What if the file is bigger than RAM?**
That is fine on 64-bit. `mmap` only reserves address space. The kernel loads
pages when they are touched and can drop them again, because they are clean
copies of the file.

**Q: Why `memcpy` to read the 4-byte count instead of `*(int *)p`?**
Records are 5 bytes, so the count is usually not at an address divisible
by 4. Reading an unaligned `int` through a pointer is undefined behaviour in
C. `memcpy` is always safe, and the compiler turns it into one instruction.

**Q: The records use native `int`, but the archive headers use little-endian. Why?**
The records must be byte-for-byte equal to the reference `wzip`, which writes
a native `int`. The new archive headers are written byte by byte in
little-endian (`put_le`/`get_le`) so they mean the same thing on every
machine. A fully portable format would also store the counts as
little-endian `uint32_t`.

**Q: Why is the pending count `uint64_t` when a record holds an `int`?**
The pending run can grow across many chunks and files (for example 5 GB of
`a`). `rle_write_run` splits it into pieces of at most `INT_MAX` when
writing, exactly like `wzip`.

**Q: Why give stdout a 1 MiB buffer?**
Records are only 5 bytes. Without a big buffer there would be many small
`write()` system calls. `setvbuf(stdout, buf, _IOFBF, 1 MiB)` collects them
first.

**Q: What does `>` do in `./pzip a.txt > out.z`?**
The shell opens `out.z` and connects it to the program's stdout (file
descriptor 1). The program just writes to stdout and does not know the file
name.

**Q: How is cleanup done when something fails?**
With `goto cleanup`. Everything that was created is freed in reverse order:
first the thread pool (threads joined), then semaphores, then `munmap`
(after the threads, because they read the mappings), then memory. valgrind
shows no leaks, including in the error cases.

**Q: Which system calls does pzip use?**
`open`, `fstat`, `mmap`, `munmap`, `close`, `write` (through stdio), and
futex calls inside the pthread mutex, condition variables and semaphores.
In archive mode also `stat`, `lstat`, `scandir` (`openat`/`getdents`).
unzip also uses `mkdirat`, `openat`, `fstatat`.

**Q: What is a futex?**
"Fast userspace mutex". Linux locks and semaphores first try an atomic
operation in user space. They call into the kernel to sleep or wake a thread
only when there is a conflict. That is why an uncontended lock is very cheap.

---

## 11. Q&A: archive mode and safety

**Q: How did you add folders without breaking the parallel design?**
Plain mode had to stay byte-identical to `wzip`, so the archive is a separate
format, used only with `-r`. Every file's chunks still go through the same
queue, pool and semaphore chain. Only two things change inside the ordered
section: the **first** chunk of a file writes its header, and the **last**
chunk writes its pending run, so runs are never joined across files and
every file can be decoded alone.

**Q: Why does the magic start with four zero bytes?**
In a plain stream the first 4 bytes are the count of the first record, and a
count is never 0. So `00 00 00 00` can only mean "archive", and unzip tells
the formats apart with no mistakes.

**Q: Why store the original size and not the compressed size?**
pzip writes the archive straight to stdout, which can be a pipe. A pipe
cannot go back to fill in a size later. The original size is known before
compressing (from `stat`), and unzip can read records until their counts add
up to it.

**Q: Folders and empty files have no jobs. Who writes their headers?**
`next_header` remembers the first header not yet written. When a file's
first chunk writes its header, it first writes all earlier headers (folders,
empty files). Headers after the last file are written by main at the end.
All of this happens inside the ordered section, so the order is always
correct.

**Q: What is "zip slip" and how do you stop it?**
A malicious archive contains a name like `../../.bashrc` or `/etc/passwd`, so
extracting it writes outside the target folder. `safe_name()` refuses names
that are absolute or contain an empty part, `.` or `..`. The tests build such
bad archives on purpose and check that they are refused.

**Q: What is a symlink attack and how do you stop it?**
If `out/pro` is a symbolic link to `/home/you/important`, extracting
`pro/a.txt` would write into the important folder. unzip checks folders with
`fstatat(..., AT_SYMLINK_NOFOLLOW)` and opens files with `O_NOFOLLOW`, so it
never writes through a link.

**Q: Is it completely safe against every attack?**
It protects against **malicious archives**. It does not fully protect against
another program on the same computer swapping a folder for a link at exactly
the same moment as unzip runs (a race between check and use). Full protection
would use `openat2()` with `RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS`, or open
each folder level with `O_NOFOLLOW`.

**Q: What happens with existing files?**
By default unzip opens files with `O_EXCL`, so if a file exists it stops
with "already exists (use -o to overwrite)". With `-o` it uses `O_TRUNC`
and replaces the content.

**Q: What does `./pzip -r . > backup.pz` do? Does the archive contain itself?**
No. pzip runs `fstat` on stdout and remembers its device and inode number.
While walking, any file with the same device + inode is skipped with a
message.

**Q: What if two inputs have the same name, like `a/notes.txt` and `b/notes.txt`?**
Both would be stored as `notes.txt`. `archive_check_unique` sorts the names
and finds the duplicate, and pzip stops with an error **before** writing
anything.

**Q: What is not stored?**
Symbolic links and special files are skipped with a warning. Owners and
timestamps are not stored. Permissions are stored and restored, so scripts
stay executable.

**Q: Limits of archive mode?**
Every file is mapped at the same time, so a folder with more than about
65,000 non-empty files reaches Linux's `vm.max_map_count` limit. Mapping
files in batches would fix that. A name can be at most 4095 bytes.

---

## 12. Q&A: testing and performance

**Q: How do you test multithreaded code?**
- **Reference comparison:** `wzip` is a simple single-threaded program that
  shares no code with pzip and reads input differently (`fread`, not
  `mmap`). Every test checks `pzip output == wzip output` with `cmp`.
- **Round trip:** `unzip(pzip(x)) == x`.
- **Tiny chunks:** `PZIP_CHUNK=7` creates hundreds of thousands of jobs, so
  borders fall inside runs and threads finish in random order.
- **Stress loop:** 20 runs with 11-byte chunks and 16 threads must give the
  same result every time.
- **Edge cases:** empty file, 1 byte, exactly 1 MiB, 1 MiB ± 1, runs that
  cross files, binary data with zero bytes, missing files, folders without
  `-r`.
- **Tools:** ThreadSanitizer (data races), AddressSanitizer + UBSan (memory
  errors and undefined behaviour), valgrind (leaks).
- **Breaking it on purpose:** I removed the `sem_wait` and leaked a buffer to
  confirm the tools really catch those bugs.

**Q: What is ThreadSanitizer?**
A compiler option (`-fsanitize=thread`) that watches every memory access
while the program runs and reports when two threads touch the same memory
without synchronisation.

**Q: What is AddressSanitizer?**
`-fsanitize=address` finds out-of-bounds reads and writes, use after free,
and leaks. UBSan finds undefined behaviour like signed integer overflow.

**Q: How fast is it?**
On a 213 MB test file, on a machine with 16 logical CPUs:

| Program | Threads | Time | vs wzip | vs pzip -t 1 |
|---|---|---|---|---|
| wzip | 1 | 0.460 s | 1.0× | |
| pzip | 1 | 0.168 s | 2.7× | 1.0× |
| pzip | 4 | 0.098 s | 4.7× | 1.7× |
| pzip | 16 | 0.041 s | **11×** | **4.0×** |

Be honest about this: the first 2.7× is **not** from threads. It comes from
`mmap` and a tighter loop. The real parallel speedup is **4×**.

**Q: Why only 4× on 16 CPUs and not 16×?**
1. **Head-of-line blocking:** a worker that finishes job 6 early must wait
   until slow job 5 is written before it can take new work. With 4 or more
   threads, workers spend about half their time waiting in `sem_wait`.
2. The 16 logical CPUs are 4 performance cores (with hyper-threading) and
   8 slower efficiency cores, not 16 equal cores.
3. Threads share memory bandwidth and page-fault handling.

The ordered write itself is **not** the problem: it is only about 2% of
worker time. I measured this with `PZIP_VERBOSE=1`.

**Q: What is Amdahl's law?**
The speedup is limited by the part that cannot run in parallel. If 10% of
the work is serial, the maximum speedup is 10×, even with infinite cores.
In pzip the serial part (writing) is small. The bigger loss is waiting
(head-of-line blocking).

**Q: How would you make it faster?**
- **Reorder buffer:** a worker that is not next stores its result in a slot
  and takes the next job immediately. Whoever writes job i also writes the
  following results that are ready. A window limit keeps memory bounded.
  This removes head-of-line blocking.
- **Ring of semaphores** (`sems[i % K]`) instead of one per job, to save
  memory with millions of tiny chunks.
- **SIMD/SWAR run scan:** compare 8–32 bytes at a time instead of 1.

**Q: How did you find where the time goes?**
`PZIP_VERBOSE=1` adds up, over all jobs, the time spent encoding, waiting for
the turn, and writing. That showed waiting was large and writing was small,
which points to head-of-line blocking and not lock contention.

---

## 13. Q&A: general and behavioural

**Q: What was the hardest part?**
Keeping the output in the correct order while the threads finish in random
order, and making it exactly equal to the single-threaded output. The
semaphore chain solved the order, and the pending run solved the runs that
cross chunk borders.

**Q: Tell me about a bug you fixed.**
Real examples from this project:
- unzip printed its progress lines ("extracted: ...") only at the end,
  because stdout was fully buffered. Fix: line-buffered when stdout is a
  terminal (`isatty` + `_IOLBF`).
- `unzip -d ""` (an empty folder name) made the code read past the end of
  the string. Fix: check for an empty name first.
- Design-level: without the pending run, splitting a file into chunks gave
  `[3a][3a]` instead of `[6a]`. Tests with tiny chunks prove that this case
  is handled.

**Q: What did you learn?**
How to reason about shared data between threads: when a lock is needed, when
it is not (the chain already orders access), how to avoid deadlock by
design, and how to test code whose bugs appear only sometimes.

**Q: If you had more time, what would you add?**
A reorder buffer for better scaling, a real codec per chunk (like DEFLATE),
a portable fixed-width record format, storing timestamps in archives, and
multithreaded decompression for archives.

**Q: Why C and not Python or Java?**
I wanted to work directly with POSIX threads, memory mapping and system
calls, and control memory myself. In standard Python, threads cannot run
CPU work in parallel because of the GIL. C gives full control and full speed.

**Q: How would multithreaded decompression work?**
It is harder, because you do not know where chunk i starts in the compressed
file without reading everything before it. You would need an index of chunk
offsets. In archive mode, different files could be decompressed in parallel,
because each file starts at a known header.

**Q: How would this work across many machines?**
The same idea: split the file into big chunks, send them to different
machines, and join the results in order, merging runs at the borders. The
network becomes the bottleneck, so the chunks would be much bigger.

**Q: What would you change in the design if you started again?**
Use a reorder buffer from the start instead of making workers wait for their
turn, and use a fixed-width, little-endian record format.

---

## 14. Numbers to remember

| What | Value |
|---|---|
| RLE record | 5 bytes = 4-byte count + 1 char |
| Worst case | 5× bigger (no repeated bytes) |
| Chunk size | 1 MiB (change with `PZIP_CHUNK`, 1 B to 1 GiB) |
| Threads | number of CPU cores (`-t` / `PZIP_THREADS`, 1 to 1024), never more than jobs |
| Queue size | 4 slots per thread |
| Semaphores | one per job + 1 (`sems[0] = 1`) |
| Tests | 135 end-to-end tests, all passing; TSan and ASan clean |
| Benchmark file | 213 MB |
| Speed vs wzip (16 threads) | about 11× |
| Parallel speedup (16 vs 1 thread) | about 4× |
| Time in the ordered write | about 2% of worker time |
| Overhead per job | about 15–20 µs |
| Archive magic | `00 00 00 00 P Z A R` + version 1 |
| Max name length in archive | 4095 bytes |

---

## 15. Words explained simply

| Word | Simple meaning |
|---|---|
| **Thread** | A separate line of work inside one program; all threads share memory |
| **Thread pool** | A fixed group of threads created once and reused for many jobs |
| **Job / chunk** | One piece of a file (1 MiB) that one thread compresses |
| **Producer / consumer** | The main thread produces jobs; workers consume them |
| **Queue (FIFO)** | First in, first out, like a line at a shop |
| **Bounded** | Has a maximum size; when full, the producer waits |
| **Back-pressure** | A slow consumer makes the producer slow down |
| **Mutex** | A lock: only one thread at a time may enter |
| **Condition variable** | A place where threads sleep until something changes |
| **Semaphore** | A counter; `wait` takes 1 (sleeps at 0), `post` adds 1 |
| **Critical section** | Code that only one thread may run at a time |
| **Race condition** | The result depends on which thread runs first; a bug |
| **Deadlock** | Threads wait for each other forever |
| **Spurious wake-up** | A thread wakes up without being signalled |
| **Head-of-line blocking** | A fast job must wait because a slower job in front is not finished |
| **Reorder buffer** | Park finished results and write them later in the correct order |
| **mmap** | Make a file look like memory |
| **Page fault** | The CPU touches memory that is not loaded yet, so the kernel loads it |
| **Magic number** | Fixed bytes at the start of a file that say what format it is |
| **Little-endian** | Store the smallest byte first: 0x1ED → `ED 01 00 00` |
| **Zip slip** | A bad archive name like `../x` that escapes the target folder |
| **Symlink** | A file that points to another path |
| **ThreadSanitizer** | A tool that finds data races |
| **AddressSanitizer** | A tool that finds memory errors |
