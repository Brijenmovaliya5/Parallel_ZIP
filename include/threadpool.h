/*
 * threadpool.h - fixed-size pool of worker threads fed by a job queue.
 *
 * The pool is generic: it knows nothing about compression. It repeatedly
 * pops a job from its queue and calls the handler function it was given.
 *
 *   main thread                                 N worker threads
 *   -----------                                 ----------------
 *   threadpool_create()  --- starts N threads -->  loop:
 *   threadpool_submit()  --> [ job queue ] ----->    job = queue_pop()
 *   threadpool_submit()  -->                         handler(job, arg)
 *   ...                                            until queue closed+empty
 *   threadpool_join()    --- close queue, wait for all N to exit
 *   threadpool_destroy() --- free everything
 *
 * Threads are created ONCE and reused for every job, so the cost of
 * pthread_create is paid N times in total, not once per chunk.
 */
#ifndef PZIP_THREADPOOL_H
#define PZIP_THREADPOOL_H

#include <pthread.h>
#include <stddef.h>

#include "queue.h"

/* Function each worker runs for every job it takes. `arg` is the shared
 * context pointer given to threadpool_create(). */
typedef void (*job_handler_fn)(const job_t *job, void *arg);

typedef struct threadpool threadpool_t;

/* Per-thread bookkeeping. */
typedef struct {
    pthread_t tid;
    int id;                    /* 0..nthreads-1                                */
    size_t jobs_done;          /* written ONLY by this worker; read by main
                                  after pthread_join, so it needs no lock     */
    threadpool_t *pool;        /* back-pointer to the owning pool              */
} worker_t;

struct threadpool {
    worker_t *workers;         /* array of nthreads workers                    */
    int nthreads;
    int joined;                /* 1 after threadpool_join()                    */
    job_queue_t queue;         /* shared job queue (has its own mutex)         */
    job_handler_fn handler;
    void *handler_arg;

    pthread_mutex_t stats_lock;/* protects jobs_completed                      */
    size_t jobs_completed;     /* shared counter updated by all workers        */
};

/* Start `nthreads` workers sharing a queue of `queue_cap` slots.
 * Returns NULL on failure (nothing is left running or allocated). */
threadpool_t *threadpool_create(int nthreads, int queue_cap,
                                job_handler_fn handler, void *handler_arg);

/* Hand a job to the pool (copied). Blocks while the queue is full.
 * Returns 0 on success, -1 if the pool is already shutting down. */
int threadpool_submit(threadpool_t *pool, const job_t *job);

/* Declare "no more jobs", let the workers finish every queued job, and wait
 * for all of them to exit (pthread_join). Safe to call more than once. */
void threadpool_join(threadpool_t *pool);

/* Thread-safe read of the shared completed-jobs counter. */
size_t threadpool_jobs_completed(threadpool_t *pool);

/* Join (if not already done) and free all pool resources. */
void threadpool_destroy(threadpool_t *pool);

#endif /* PZIP_THREADPOOL_H */
