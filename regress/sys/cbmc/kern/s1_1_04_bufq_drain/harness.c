/*
 * kern/s1_1_04_bufq_drain: bufq_destroy() against a writer throttled in
 * bufq_wait(), sys/kern/kern_bufq.c (patch 1.04).  kern_bufq.c is included
 * (struct bufq_impl is private to it).
 *
 * Property: when bufq_destroy() returns, no writer is still asleep on
 * the queue's bufq_waiting (the caller frees the softc that embeds the
 * struct bufq next), and the destroyer only waits for a writer that was
 * woken: a sleeper that was not woken would never leave.
 *
 * Interleaving: the real bufq_wait() runs with bufq_outstanding >= hi;
 * its sleep in msleep_nsec is the point where another process runs
 * bufq_destroy() on the same queue (the model of msleep calls the real
 * bufq_destroy, so with the patch's hi = 0 / wakeup / "bqdrain" wait
 * the destroyer itself sleeps in msleep_nsec; that nested sleep is the
 * second point: the model then lets the writer resume, running the
 * statements that follow its msleep in bufq_wait, copied from
 * bufq_wait (waiting--, last waiter wakes the destroyer), and returns, so
 * the destroyer re-tests its condition).  The writer's wakeup state is
 * the flag g_woken, set by wakeup(&bufq_waiting).  After bufq_destroy
 * returns in the outer model the assertions are checked and the path ends
 * (the writer's frame would otherwise resume a second time).
 *
 * Model: the impl's dequeue returns NULL (empty queue), impl_destroy
 * is a stub; mutexes have no effect (the model is sequential).
 * Not covered: several writers (bufq_waiting > 1), bufq_done wakeups,
 * the bufqs_stop (quiesce) paths, the caller's free of the softc (use after
 * free of the sleep state is the "writer still asleep" assertion).
 */
#include "cbmc_harness.h"
#include "kern_bufq.c"

static struct bufq *g_bq;
static int g_in_destroy, g_woken, g_writer_done, g_destroyer_woken;

static void
writer_resumes(struct bufq *bq)
{
	/* the statements bufq_wait runs after msleep_nsec returns */
	__CPROVER_assert(g_woken, "bufq: the sleeping writer was woken");
	bq->bufq_waiting--;
	if (bq->bufq_hi == 0 && bq->bufq_waiting == 0)
		g_destroyer_woken = 1;		/* wakeup(&bq->bufq_waiting) */
	g_writer_done = 1;
}

void
model_wakeup(const volatile void *chan)
{
	if (g_bq != NULL && chan == &g_bq->bufq_waiting)
		g_woken = 1;
}

int
model_msleep(const volatile void *chan, struct mutex *mtx, int pri,
    const char *wmesg, uint64_t nsecs)
{
	if (!g_in_destroy) {
		/* writer asleep in bufq_wait: the destroyer runs */
		g_in_destroy = 1;
		bufq_destroy(g_bq);
		__CPROVER_assert(g_bq->bufq_waiting == 0 && g_writer_done,
		    "bufq: no writer asleep when bufq_destroy returns");
		__CPROVER_assume(0);
	}
	/* the destroyer sleeps in "bqdrain": the writer runs meanwhile */
	__CPROVER_assert(g_woken, "bufq: destroyer waits only after waking the writer");
	writer_resumes(g_bq);
	__CPROVER_assert(g_destroyer_woken, "bufq: last writer wakes the destroyer");
	return (0);
}

static void
model_impl_destroy(void *data)
{
}

static struct buf *
model_dequeue(void *data)
{
	return (NULL);
}

static const struct bufq_impl g_impl = {
	.impl_destroy = model_impl_destroy,
	.impl_dequeue = model_dequeue,
};

int
main(void)
{
	struct bufq *bq = CBMC_NEW(struct bufq);

	g_bq = bq;
	bq->bufq_impl = &g_impl;
	bq->bufq_data = CBMC_NEW(int);
	bq->bufq_hi = 4;
	bq->bufq_low = 2;
	bq->bufq_outstanding = 4;
	SLIST_INSERT_HEAD(&bufqs, bq, bufq_entries);

	bufq_wait(bq);
	return (0);
}
