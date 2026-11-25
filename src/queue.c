/*
 * queue.c - bounded FIFO job queue built from a circular buffer, one mutex
 * and two condition variables (classic producer-consumer).
 *
 * KEY RULES (and why)
 *  1. Every read or write of head/tail/count/done happens with `lock` held,
 *     so no two threads ever see the queue half-updated.
 *  2. Condition waits are always in a `while` loop, never an `if`:
 *       - spurious wake-ups are allowed by POSIX, and
 *       - another thread may grab the job between the signal and our wake-up.
 *     Re-checking the condition after waking makes both cases harmless.
 *  3. pthread_cond_wait() atomically unlocks the mutex while sleeping and
 *     re-locks it before returning, so a signal can never be "lost" between
 *     checking the condition and going to sleep.
 */
#include "queue.h"

#include <stdlib.h>

int queue_init(job_queue_t *q, int capacity)
{
    if (capacity <= 0)
        return -1;

    q->buf = malloc(sizeof(job_t) * (size_t)capacity);
    if (q->buf == NULL)
        return -1;
    q->cap = capacity;
    q->head = q->tail = q->count = 0;
    q->done = 0;

    if (pthread_mutex_init(&q->lock, NULL) != 0)
        goto fail_mutex;
    if (pthread_cond_init(&q->not_empty, NULL) != 0)
        goto fail_not_empty;
    if (pthread_cond_init(&q->not_full, NULL) != 0)
        goto fail_not_full;
    return 0;

    /* Undo only what was successfully created, in reverse order. */
fail_not_full:
    pthread_cond_destroy(&q->not_empty);
fail_not_empty:
    pthread_mutex_destroy(&q->lock);
fail_mutex:
    free(q->buf);
    q->buf = NULL;
    return -1;
}

void queue_destroy(job_queue_t *q)
{
    pthread_cond_destroy(&q->not_full);
    pthread_cond_destroy(&q->not_empty);
    pthread_mutex_destroy(&q->lock);
    free(q->buf);
    q->buf = NULL;
}

int queue_push(job_queue_t *q, const job_t *job)
{
    pthread_mutex_lock(&q->lock);

    /* Full? Sleep until a consumer makes room (or the queue is closed). */
    while (q->count == q->cap && !q->done)
        pthread_cond_wait(&q->not_full, &q->lock);

    if (q->done) {                        /* pushing after close: refuse */
        pthread_mutex_unlock(&q->lock);
        return -1;
    }

    q->buf[q->tail] = *job;
    q->tail = (q->tail + 1) % q->cap;     /* wrap around the circular buffer */
    q->count++;

    /* One job was added, so wake (at most) one waiting consumer. */
    pthread_cond_signal(&q->not_empty);
    pthread_mutex_unlock(&q->lock);
    return 0;
}

int queue_pop(job_queue_t *q, job_t *out)
{
    pthread_mutex_lock(&q->lock);

    /* Empty? Sleep until the producer adds a job or closes the queue. */
    while (q->count == 0 && !q->done)
        pthread_cond_wait(&q->not_empty, &q->lock);

    if (q->count == 0) {                  /* closed AND drained: time to exit */
        pthread_mutex_unlock(&q->lock);
        return 0;
    }

    *out = q->buf[q->head];
    q->head = (q->head + 1) % q->cap;
    q->count--;

    /* One slot was freed, so wake the producer if it is waiting. */
    pthread_cond_signal(&q->not_full);
    pthread_mutex_unlock(&q->lock);
    return 1;
}

void queue_close(job_queue_t *q)
{
    pthread_mutex_lock(&q->lock);
    q->done = 1;
    /* Broadcast, not signal: EVERY sleeping worker must wake up, see
     * done == 1, and exit. A single signal would leave the others asleep
     * forever and pthread_join() would hang. */
    pthread_cond_broadcast(&q->not_empty);
    pthread_cond_broadcast(&q->not_full);
    pthread_mutex_unlock(&q->lock);
}
