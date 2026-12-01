/*
 * queue.h - bounded, thread-safe FIFO job queue (producer-consumer).
 *
 *   producer (main thread)                 consumers (worker threads)
 *        queue_push() ---> [ circular buffer of jobs ] ---> queue_pop()
 *                           guarded by one mutex,
 *                           two condition variables:
 *                             not_full  - producer waits here when full
 *                             not_empty - consumers wait here when empty
 *
 * "Bounded" means the producer blocks when the buffer is full. That is
 * back-pressure: the producer can never run arbitrarily far ahead of the
 * workers.
 *
 * Shutdown uses a `done` flag (queue_close) instead of poison-pill jobs:
 * once the queue is closed AND empty, queue_pop() returns 0 and the worker
 * knows to exit. Jobs still in the queue when it is closed are drained first.
 */
#ifndef PZIP_QUEUE_H
#define PZIP_QUEUE_H

#include <pthread.h>
#include <stddef.h>

/* Job flags (used in archive mode, where each file is stored separately). */
#define JOB_FIRST_CHUNK 1u     /* first chunk of its file: write the header  */
#define JOB_LAST_CHUNK  2u     /* last chunk of its file: end the last run   */

/* One unit of work: compress one chunk of one input file. */
typedef struct {
    const unsigned char *data; /* pointer into an mmap'd file (not owned)   */
    size_t len;                /* bytes in this chunk (always > 0)          */
    size_t index;              /* global job number 0..N-1 = output order   */
    size_t input;              /* which input file the chunk belongs to     */
    unsigned flags;            /* JOB_FIRST_CHUNK / JOB_LAST_CHUNK          */
} job_t;

typedef struct {
    job_t *buf;                /* circular array of `cap` slots             */
    int cap;                   /* capacity (max jobs held at once)          */
    int head;                  /* slot of the oldest job (next to pop)      */
    int tail;                  /* slot where the next job is pushed         */
    int count;                 /* jobs currently in the queue               */
    int done;                  /* 1 = no more jobs will ever be pushed      */
    pthread_mutex_t lock;      /* protects ALL fields above                 */
    pthread_cond_t not_empty;  /* signalled when a job is pushed / on close */
    pthread_cond_t not_full;   /* signalled when a job is popped / on close */
} job_queue_t;

/* Initialise an empty queue holding at most `capacity` jobs.
 * Returns 0 on success, -1 on failure. */
int queue_init(job_queue_t *q, int capacity);

/* Destroy the queue. No thread may be using it any more. */
void queue_destroy(job_queue_t *q);

/* Append a copy of *job, blocking while the queue is full.
 * Returns 0 on success, -1 if the queue has been closed. */
int queue_push(job_queue_t *q, const job_t *job);

/* Remove the oldest job into *out, blocking while the queue is empty.
 * Returns 1 if a job was returned, 0 if the queue is closed and drained
 * (the caller should exit). */
int queue_pop(job_queue_t *q, job_t *out);

/* Mark the queue as finished: no more pushes. Wakes every blocked thread. */
void queue_close(job_queue_t *q);

#endif /* PZIP_QUEUE_H */
