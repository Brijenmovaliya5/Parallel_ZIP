/*
 * test_queue.c - unit tests for src/queue.c, including a real multi-threaded
 * producer/consumer run.
 *
 * What is checked:
 *   - FIFO order and wrap-around of the circular buffer (single thread).
 *   - close semantics: pushes fail after close, remaining jobs are drained,
 *     then pop returns 0.
 *   - 1 producer + 4 consumers moving 100,000 jobs through a queue of
 *     capacity 4 (so both "full" and "empty" waits happen constantly):
 *     every job is delivered exactly once and each consumer sees increasing
 *     indices (FIFO).
 *   - queue_close() wakes consumers blocked on an empty queue, and a producer
 *     blocked on a full queue.
 *
 * An alarm() watchdog turns a deadlock into a test failure instead of a hang.
 */
#include "queue.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int failures = 0;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                     \
        }                                                                   \
    } while (0)

static job_t make_job(size_t index)
{
    job_t j = { .data = NULL, .len = 1, .index = index };
    return j;
}

/* ---------------------------------------------------------------------- */

static void test_fifo_and_wraparound(void)
{
    job_queue_t q;
    CHECK(queue_init(&q, 3) == 0);

    /* Push/pop 10 rounds through a 3-slot buffer: head/tail wrap often. */
    size_t next_push = 0, next_pop = 0;
    for (int round = 0; round < 10; round++) {
        for (int k = 0; k < 3; k++) {
            job_t j = make_job(next_push++);
            CHECK(queue_push(&q, &j) == 0);
        }
        CHECK(q.count == 3);
        for (int k = 0; k < 2; k++) {        /* leave one behind each round */
            job_t out;
            CHECK(queue_pop(&q, &out) == 1);
            CHECK(out.index == next_pop++);
        }
        job_t out;                           /* ...then take it too */
        CHECK(queue_pop(&q, &out) == 1);
        CHECK(out.index == next_pop++);
    }
    queue_destroy(&q);
}

static void test_close_semantics(void)
{
    job_queue_t q;
    CHECK(queue_init(&q, 4) == 0);
    job_t a = make_job(7), b = make_job(8), out;
    CHECK(queue_push(&q, &a) == 0);
    CHECK(queue_push(&q, &b) == 0);
    queue_close(&q);

    CHECK(queue_push(&q, &a) == -1);         /* no pushes after close   */
    CHECK(queue_pop(&q, &out) == 1 && out.index == 7);  /* still drains */
    CHECK(queue_pop(&q, &out) == 1 && out.index == 8);
    CHECK(queue_pop(&q, &out) == 0);         /* closed and empty: exit  */
    CHECK(queue_pop(&q, &out) == 0);         /* ...and stays that way   */
    queue_destroy(&q);

    CHECK(queue_init(&q, 0) == -1);          /* invalid capacity        */
}

/* ---------------------------------------------------------------------- */

#define NJOBS      100000
#define NCONSUMERS 4

typedef struct {
    job_queue_t *q;
    unsigned char *seen;   /* seen[i] = times job i was delivered */
    size_t popped;         /* jobs this consumer received          */
    int in_order;          /* 1 while indices are strictly rising  */
} consumer_t;

static void *consumer_main(void *arg)
{
    consumer_t *c = arg;
    job_t job;
    size_t last = 0;
    int first = 1;
    while (queue_pop(c->q, &job)) {
        /* Each index is popped by exactly one thread, so each seen[] slot
         * is written by only one thread: no data race. */
        c->seen[job.index]++;
        c->popped++;
        if (!first && job.index <= last)
            c->in_order = 0;
        last = job.index;
        first = 0;
    }
    return NULL;
}

static void test_producer_consumer(void)
{
    job_queue_t q;
    CHECK(queue_init(&q, 4) == 0);
    unsigned char *seen = calloc(NJOBS, 1);
    CHECK(seen != NULL);
    if (seen == NULL)
        return;

    pthread_t tid[NCONSUMERS];
    consumer_t cons[NCONSUMERS];
    for (int i = 0; i < NCONSUMERS; i++) {
        cons[i] = (consumer_t){ .q = &q, .seen = seen, .popped = 0, .in_order = 1 };
        CHECK(pthread_create(&tid[i], NULL, consumer_main, &cons[i]) == 0);
    }

    for (size_t i = 0; i < NJOBS; i++) {     /* main thread = producer */
        job_t j = make_job(i);
        CHECK(queue_push(&q, &j) == 0);
    }
    queue_close(&q);

    size_t total = 0;
    for (int i = 0; i < NCONSUMERS; i++) {
        pthread_join(tid[i], NULL);          /* join = happens-before for reads */
        total += cons[i].popped;
        CHECK(cons[i].in_order);
        printf("    consumer %d took %zu jobs\n", i, cons[i].popped);
    }
    CHECK(total == NJOBS);
    int exactly_once = 1;
    for (size_t i = 0; i < NJOBS; i++)
        if (seen[i] != 1)
            exactly_once = 0;
    CHECK(exactly_once);

    free(seen);
    queue_destroy(&q);
}

/* ---------------------------------------------------------------------- */

static void *blocked_pusher(void *arg)
{
    job_queue_t *q = arg;
    job_t j = make_job(99);
    return (void *)(long)queue_push(q, &j);  /* blocks: queue is full */
}

static void test_close_wakes_blocked_threads(void)
{
    /* Consumers blocked on an EMPTY queue must wake up and exit. */
    job_queue_t q;
    CHECK(queue_init(&q, 2) == 0);
    pthread_t tid[3];
    consumer_t cons[3];
    unsigned char seen[1] = { 0 };
    for (int i = 0; i < 3; i++) {
        cons[i] = (consumer_t){ .q = &q, .seen = seen, .popped = 0, .in_order = 1 };
        CHECK(pthread_create(&tid[i], NULL, consumer_main, &cons[i]) == 0);
    }
    usleep(50 * 1000);                       /* let them block in pop */
    queue_close(&q);
    for (int i = 0; i < 3; i++) {
        pthread_join(tid[i], NULL);          /* would hang if close only signalled */
        CHECK(cons[i].popped == 0);
    }
    queue_destroy(&q);

    /* A producer blocked on a FULL queue must wake up and get -1. */
    CHECK(queue_init(&q, 1) == 0);
    job_t j = make_job(1);
    CHECK(queue_push(&q, &j) == 0);          /* queue now full */
    pthread_t p;
    CHECK(pthread_create(&p, NULL, blocked_pusher, &q) == 0);
    usleep(50 * 1000);
    queue_close(&q);
    void *ret;
    pthread_join(p, &ret);
    CHECK((long)ret == -1);
    queue_destroy(&q);
}

int main(void)
{
    alarm(60);  /* watchdog: a deadlock kills the test with SIGALRM */

    test_fifo_and_wraparound();
    test_close_semantics();
    test_producer_consumer();
    test_close_wakes_blocked_threads();

    if (failures) {
        fprintf(stderr, "test_queue: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("test_queue: all tests passed\n");
    return 0;
}
