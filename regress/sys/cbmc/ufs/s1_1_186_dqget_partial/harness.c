/*
 * Harness: dqget() of sys/ufs/ufs/ufs_quota.c (#included), patch 1.186.
 *
 * Model: hash table of one bucket (dqhash = 0; SipHash has no body, the
 * bucket index is masked to 0), dquot cache full (numdquot == desireddquot)
 * so a miss reuses the head of the free list.  Initial state: chain
 * B -> F1 -> F2 (B in use, id 99; F1, F2 free dquots that stay hashed as in
 * the kernel), free list F1, F2.
 *  Call 1: dqget(id 1).  Takes F1.  VOP_READ is a harness model with an
 *    arbitrary error and an arbitrary uio_resid 0..sizeof(struct dqblk)
 *    (short read, absent record, full record).
 *  If call 1 failed: call 2 dqget(id 2) takes F2, call 3 dqget(id 3) reuses
 *    F1 (back on the free list after the failed call 1).  VOP_READ
 *    succeeds with a full record for these.
 * Properties:
 *  - a partial record (0 < resid < sizeof) with no read error is returned
 *    as EIO, never as a usable dquot (dqget returns 0 only for a full or
 *    absent record);
 *  - after the failed call 1 and the two later calls, every dquot in use
 *    is still reachable on the hash chain, and the chain is doubly linked
 *    consistently (reuse of a failed dquot removes it from the chain
 *    exactly once);
 *  - a dqget for the id of a dquot whose read is in progress (another
 *    thread: F1 with DQ_LOCK set, DQ_MOD clear, referenced) never
 *    returns it while DQ_LOCK is set.  The patched code sleeps; tsleep_nsec
 *    is modelled as "the thread that holds the read runs on", which is the
 *    outer path of this same run, so the sleeping path ends there
 *    (__CPROVER_assume(0) in a function that does not return on this path;
 *    the outer path covers what happens after the read completes).
 * Not covered: real concurrency beyond that one interleaving point;
 * the wakeup/DQ_WANT handshake after the sleep; dqsync and the DQ_MOD
 * paths; quotas of other types; malloc of new dquots (cache full here);
 * crhold/crfree/SipHash/gettime (no body).
 */
#include "cbmc_harness.h"
#include "ufs_quota.c"

#define NREAD_MAX 4

static int g_nread, g_inner_active, g_read_err;
static size_t g_read_resid;
static struct vnode *g_dqvp;
static struct ufsmount *g_ump;

int
VOP_READ(struct vnode *vp, struct uio *uio, int ioflag, struct ucred *cred)
{
	size_t r;

	g_nread++;
	if (g_nread == 1) {
		r = nondet_ulong();
		r = r % (sizeof(struct dqblk) + 1);
		uio->uio_resid = r;
		g_read_resid = r;
		g_read_err = nondet_int() ? EIO : 0;
		return (g_read_err);
	}
	uio->uio_resid = 0;
	return (0);
}

int
tsleep_nsec(const volatile void *ident, int prio, const char *wmesg,
    uint64_t nsecs)
{
	__CPROVER_assert(g_inner_active, "dqget sleeps only on a read in progress");
	__CPROVER_assume(0);
	return (0);
}

static int
on_chain(struct dqhash *h, struct dquot *dq)
{
	struct dquot *p;
	int n = 0;

	for (p = LIST_FIRST(h); p != NULL && n < 4; p = LIST_NEXT(p, dq_hash)) {
		if (p == dq)
			return (1);
		n++;
	}
	return (0);
}

static void
chain_consistent(struct dqhash *h)
{
	struct dquot *p;
	int n = 0;

	if (LIST_FIRST(h) != NULL)
		__CPROVER_assert(LIST_FIRST(h)->dq_hash.le_prev == &h->lh_first,
		    "dquot hash chain: first element links back to the head");
	for (p = LIST_FIRST(h); p != NULL && n < 4; p = LIST_NEXT(p, dq_hash)) {
		if (LIST_NEXT(p, dq_hash) != NULL)
			__CPROVER_assert(LIST_NEXT(p, dq_hash)->dq_hash.le_prev ==
			    &p->dq_hash.le_next,
			    "dquot hash chain: back links consistent");
		n++;
	}
}

int
main(void)
{
	static struct dquot B, F1, F2;
	static struct dqhash head;
	static struct vnode vn, dqvp;
	static struct ufsmount ump;
	struct dquot *d1, *d2, *d3;
	int e1, e2, e3;

	dqhashtbl = &head;
	dqhash = 0;
	LIST_INIT(&head);
	LIST_INSERT_HEAD(&head, &F2, dq_hash);
	LIST_INSERT_HEAD(&head, &F1, dq_hash);
	LIST_INSERT_HEAD(&head, &B, dq_hash);
	B.dq_id = 99; B.dq_vp = &dqvp; B.dq_cnt = 1;
	TAILQ_INIT(&dqfreelist);
	TAILQ_INSERT_TAIL(&dqfreelist, &F1, dq_freelist);
	TAILQ_INSERT_TAIL(&dqfreelist, &F2, dq_freelist);
	numdquot = desireddquot = 3;

	ump.um_quotas[USRQUOTA] = &dqvp;
	g_dqvp = &dqvp;
	g_ump = &ump;

	if (nondet_int()) {
		/*
		 * Another thread is reading id 1 into F1 (DQ_LOCK set, not
		 * modified, referenced, VOP_READ in progress): this thread's
		 * lookup hits it.
		 */
		F1.dq_id = 1; F1.dq_vp = &dqvp; F1.dq_cnt = 1;
		F1.dq_flags = DQ_LOCK;
		TAILQ_REMOVE(&dqfreelist, &F1, dq_freelist);
		g_inner_active = 1;
		e1 = dqget(&vn, 1, &ump, USRQUOTA, &d1);
		__CPROVER_assert(e1 != 0 || !(d1->dq_flags & DQ_LOCK),
		    "dqget: cache hit never returns a dquot whose read is in progress");
		return (0);
	}
	e1 = dqget(&vn, 1, &ump, USRQUOTA, &d1);

	__CPROVER_assert(!(g_read_err == 0 && g_read_resid != 0 &&
	    g_read_resid != sizeof(struct dqblk)) || (e1 == EIO && d1 == NODQUOT),
	    "dqget: a partial quota record is EIO, not a usable dquot");
	__CPROVER_assert(!(e1 == 0) || d1 != NODQUOT, "dqget: success returns a dquot");

	if (e1 != 0) {
		e2 = dqget(&vn, 2, &ump, USRQUOTA, &d2);
		e3 = dqget(&vn, 3, &ump, USRQUOTA, &d3);
		__CPROVER_assert(e2 == 0 && e3 == 0,
		    "dqget: dquots are reusable after a failed read");
		if (e2 == 0)
			__CPROVER_assert(on_chain(&head, d2),
			    "dqget: dquot in use stays on the hash chain after reuse of a failed one");
		if (e3 == 0)
			__CPROVER_assert(on_chain(&head, d3),
			    "dqget: dquot in use is on the hash chain");
		__CPROVER_assert(on_chain(&head, &B),
		    "dqget: other dquot stays on the hash chain");
		chain_consistent(&head);
	}
	return (0);
}
