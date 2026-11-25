/*
 * threadpool.c - create the workers, run the worker loop, shut down cleanly.
 *
 * DYNAMIC LOAD BALANCING
 *   Jobs are not pre-assigned to threads (no "thread k gets chunks k, k+N,
 *   ..."). Every worker simply takes the next job from the shared queue as
 *   soon as it is free, so a slow job never leaves other threads idle while
 *   work is still waiting.
 *
 * SHUTDOWN (the "done flag" pattern)
 *   threadpool_join() calls queue_close(). Workers keep popping until the
 *   queue is closed AND empty, at which point queue_pop() returns 0 and each
 *   worker returns from its thread function. pthread_join() then reaps every
 *   thread. (The alternative is a poison pill: push one special "stop" job
 *   per worker. The flag does the same job without fake jobs.)
 */
#include "threadpool.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The body of every worker thread. */
static void *worker_main(void *arg)
{
    worker_t *self = arg;
    threadpool_t *pool = self->pool;
    job_t job;

    /* queue_pop() sleeps while the queue is empty and returns 0 only when
     * the pool is shutting down and no work is left. */
    while (queue_pop(&pool->queue, &job)) {
        pool->handler(&job, pool->handler_arg);

        self->jobs_done++;                       /* private: no lock needed */

        pthread_mutex_lock(&pool->stats_lock);   /* shared: lock required   */
        pool->jobs_completed++;
        pthread_mutex_unlock(&pool->stats_lock);
    }
    return NULL;
}

threadpool_t *threadpool_create(int nthreads, int queue_cap,
                                job_handler_fn handler, void *handler_arg)
{
    if (nthreads <= 0 || handler == NULL)
        return NULL;

    threadpool_t *pool = calloc(1, sizeof *pool);
    if (pool == NULL)
        return NULL;
    pool->workers = calloc((size_t)nthreads, sizeof *pool->workers);
    if (pool->workers == NULL)
        goto fail_workers;
    if (queue_init(&pool->queue, queue_cap) != 0)
        goto fail_queue;
    if (pthread_mutex_init(&pool->stats_lock, NULL) != 0)
        goto fail_lock;

    pool->handler = handler;
    pool->handler_arg = handler_arg;
    pool->jobs_completed = 0;
    pool->joined = 0;

    /* Start the threads. If one fails, stop and reap those already running
     * so nothing is leaked. */
    for (int i = 0; i < nthreads; i++) {
        worker_t *w = &pool->workers[i];
        w->id = i;
        w->jobs_done = 0;
        w->pool = pool;
        int err = pthread_create(&w->tid, NULL, worker_main, w);
        if (err != 0) {
            fprintf(stderr, "pzip: pthread_create: %s\n", strerror(err));
            pool->nthreads = i;       /* only i threads exist   */
            threadpool_join(pool);    /* close queue + join them */
            pthread_mutex_destroy(&pool->stats_lock);
            goto fail_lock;
        }
    }
    pool->nthreads = nthreads;
    return pool;

fail_lock:
    queue_destroy(&pool->queue);
fail_queue:
    free(pool->workers);
fail_workers:
    free(pool);
    return NULL;
}

int threadpool_submit(threadpool_t *pool, const job_t *job)
{
    return queue_push(&pool->queue, job);
}

void threadpool_join(threadpool_t *pool)
{
    if (pool->joined)
        return;
    queue_close(&pool->queue);                 /* "no more jobs are coming" */
    for (int i = 0; i < pool->nthreads; i++)
        pthread_join(pool->workers[i].tid, NULL);
    pool->joined = 1;
}

size_t threadpool_jobs_completed(threadpool_t *pool)
{
    pthread_mutex_lock(&pool->stats_lock);
    size_t n = pool->jobs_completed;
    pthread_mutex_unlock(&pool->stats_lock);
    return n;
}

void threadpool_destroy(threadpool_t *pool)
{
    if (pool == NULL)
        return;
    threadpool_join(pool);                     /* never free under live threads */
    pthread_mutex_destroy(&pool->stats_lock);
    queue_destroy(&pool->queue);
    free(pool->workers);
    free(pool);
}
