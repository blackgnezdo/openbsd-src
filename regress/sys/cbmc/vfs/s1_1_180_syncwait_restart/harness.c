/*
 * Harness: vfs_syncwait() of sys/kern/vfs_subr.c (patch 1.180).
 *
 * bufhead holds NBUF (2) heap buffers with arbitrary B_DELWRI and B_BUSY.
 * bawrite() is a model of what the write may do before (or after)
 * returning: it clears B_DELWRI (the write was started) and then, as the
 * completion (biodone -> brelse) or a buffer-cache shrink may do on
 * another CPU or while bawrite sleeps, nondeterministically unlinks and
 * frees the buffer it was given and/or one more buffer of the list.
 * delay_func (DELAY) is a model that lets outstanding I/O finish: all
 * B_BUSY are cleared.  sys_sync, bufcache_take, buf_acquire, splbio have
 * no body (buf_acquire's B_BUSY is not modelled: the busy count only
 * decides the number of passes).
 * Properties: no access to a freed buffer (CBMC pointer check: the
 * pre-patch loop takes LIST_NEXT of the buffer it just passed to
 * bawrite), termination within the unwind bound (unwinding assertions),
 * and a return of 0 means no delayed-write buffer is left on the list.
 * Reachability of the pre-patch failure: needs a bawrite() that releases
 * the buffer (or another one) before returning; stock bawrite starts an
 * asynchronous write whose completion (biodone/brelse on B_ASYNC,
 * buf_put when B_INVAL or the cache shrinks) can free the header while
 * the scan holds only a pointer; during shutdown after sys_sync that is
 * only possible with completion on another CPU (the scan runs with
 * interrupts at splbio only around the take).  Not shown in the tree.
 * Not covered: the contents of bufcache_take/buf_acquire, the MULTIPROCESSOR
 * kernel_lock release around DELAY, real completion timing (more than NBUF
 * buffers), dcount exhaustion (10000 writes: bounded by the NBUF
 * buffers whose DELWRI is cleared by every write).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/buf.h>
#include <sys/malloc.h>
#include "cbmc_harness.h"

#define NBUF 2

static void
model_delay(int us)
{
	struct buf *b;

	LIST_FOREACH(b, &bufhead, b_list)
		b->b_flags &= ~B_BUSY;
}

void (*delay_func)(int) = model_delay;

struct bufhead bufhead = LIST_HEAD_INITIALIZER(bufhead);

static void
release(struct buf *b)
{
	LIST_REMOVE(b, b_list);
	free(b, M_DEVBUF, sizeof(*b));	/* CBMC heap object */
}

void
bawrite(struct buf *bp)
{
	struct buf *other;
	static int ncalls;

	__CPROVER_assert(ncalls < NBUF, "bawrite: at most one write per buffer");
	/* the assertion above is the bound; this cut only removes paths it already covers */
	__CPROVER_assume(ncalls < NBUF);
	ncalls++;
	__CPROVER_assert(bp->b_flags & B_DELWRI, "bawrite on a delayed write buffer");
	bp->b_flags &= ~B_DELWRI;
	other = LIST_NEXT(bp, b_list);
	if (nondet_int() && other != NULL)
		release(other);
	if (nondet_int())
		release(bp);
}

int
main(void)
{
	struct proc p;
	struct buf *b;
	int i, r;

	for (i = 0; i < NBUF; i++) {
		b = CBMC_NEW(struct buf);
		if (nondet_int())
			b->b_flags |= B_DELWRI;
		if (nondet_int())
			b->b_flags |= B_BUSY;
		LIST_INSERT_HEAD(&bufhead, b, b_list);
	}

	r = vfs_syncwait(&p, 0);

	if (r == 0)
		LIST_FOREACH(b, &bufhead, b_list)
			__CPROVER_assert(!(b->b_flags & B_DELWRI),
			    "vfs_syncwait: 0 means no delayed write buffer left");
	return (0);
}
