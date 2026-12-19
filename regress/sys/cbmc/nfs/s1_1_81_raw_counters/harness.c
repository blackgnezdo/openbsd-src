/*
 * Harness (series1 1.81): nfs_doio() of sys/nfs/nfs_bio.c.
 * Property: the buffer cache pending counters stay balanced.  biodone()
 * (kern/vfs_bio.c) decrements bcstats.pendingreads / pendingwrites only
 * for a buf that is neither B_RAW nor B_PHYS, so after nfs_doio has
 * completed any buf, both counters must be back at their start value (0);
 * and a B_RAW buf must not change numreads / numwrites either.
 *
 * Model: one VREG or VLNK vnode (nfs_doio panics for other types; B_PHYS
 * bufs take the first branch), buf flags arbitrary among B_READ, B_RAW,
 * B_PHYS, B_ASYNC, B_NEEDCOMMIT, B_NOCACHE; bcstats zero with numbufs 1.
 * biodone() is a model of the counter logic of vfs_bio.c biodone()
 * quoted in the harness; the RPCs (nfs_readrpc, nfs_writerpc,
 * nfs_readlinkrpc), locks, splbio, buf_dirty, nfs_*_committed_range have
 * no body (arbitrary results, no side effects).
 * curproc is a static proc with a credential (nfs_readlinkrpc's argument).
 * Not covered: the real biodone/brelse, nfsiod scheduling, uio contents,
 * the commit-range code, and other users of bcstats.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/signalvar.h>
#include <sys/proc.h>
#include <sys/buf.h>
#include <sys/vnode.h>
#include <sys/mount.h>
#include <sys/queue.h>
#include <sys/time.h>
#include <nfs/nfsproto.h>
#include <nfs/nfs.h>
#include <nfs/nfsmount.h>
#include <nfs/nfsnode.h>
#include <nfs/nfs_var.h>
#include "cbmc_harness.h"

struct bcachestats bcstats;

/* curproc is curcpu()->ci_curproc, per-cpu asm: a fixed process here */
static struct proc g_proc;
static struct ucred g_cred;
#undef curproc
#define curproc (&g_proc)
#include "nfs_bio.c"

/* vfs_bio.c biodone(): counter part only */
void
biodone(struct buf *bp)
{
	if (bcstats.numbufs &&
	    (!(ISSET(bp->b_flags, B_RAW) || ISSET(bp->b_flags, B_PHYS)))) {
		if (!ISSET(bp->b_flags, B_READ))
			bcstats.pendingwrites--;
		else
			bcstats.pendingreads--;
	}
}

int
main(void)
{
	struct buf *bp = CBMC_NEW(struct buf);
	struct vnode *vp = CBMC_NEW(struct vnode);
	struct mount *mp = CBMC_NEW(struct mount);
	struct nfsnode *np = CBMC_NEW(struct nfsnode);
	struct nfsmount *nmp = CBMC_NEW(struct nfsmount);
	long long nr, nw;

	vp->v_type = nondet_int() ? VREG : VLNK;
	vp->v_mount = mp;
	vp->v_data = np;
	mp->mnt_data = nmp;
	np->n_vnode = vp;
	bp->b_vp = vp;
	bp->b_flags = (nondet_int() ? B_READ : 0) | (nondet_int() ? B_RAW : 0) |
	    (nondet_int() ? B_PHYS : 0) | (nondet_int() ? B_ASYNC : 0) |
	    (nondet_int() ? B_NEEDCOMMIT : 0) | (nondet_int() ? B_NOCACHE : 0);
	bp->b_bcount = nondet_uint() & 0xffff;
	bp->b_dirtyoff = 0;
	bp->b_dirtyend = nondet_uint() & 0xffff;
	g_proc.p_ucred = &g_cred;
	bcstats.numbufs = 1;

	(void)nfs_doio(bp, NULL);

	__CPROVER_assert(bcstats.pendingreads == 0,
	    "nfs_doio: pendingreads balanced after biodone");
	__CPROVER_assert(bcstats.pendingwrites == 0,
	    "nfs_doio: pendingwrites balanced after biodone");
	if (ISSET(bp->b_flags, B_RAW) && !ISSET(bp->b_flags, B_PHYS)) {
		__CPROVER_assert(bcstats.numreads == 0 &&
		    bcstats.numwrites == 0,
		    "nfs_doio: raw I/O not counted in numreads/numwrites");
	}
	return (0);
}
