/*
 * Harness (series1 1.33): nfs_attrtimeo() of sys/nfs/nfs_subs.c (#included).
 * Property: for every mtime in the full 64 bit time_t range, every
 * current time, and timeouts (u_short) with minto <= maxto, the
 * attribute cache timeout is within [minto, maxto] and the computation
 * has no signed overflow or narrowing conversion.
 * Stock reachability: none (n_mtime comes from 32 bit XDR times); this
 * checks the function over its full declared domain.
 *
 * Model: np, vnode and nfsmount are CBMC_NEW objects; v_type is VDIR or
 * VREG (arbitrary), n_flag NMODIFIED arbitrary, mtime, now arbitrary
 * time_t; nm_ac{reg,dir}{min,max} arbitrary u_short with
 * min <= max (the mount option parser's own relation is not modelled).
 * gettime() is replaced by an arbitrary value.
 * Not covered: the callers (nfs_getattrcache, nfs_vnops), the mount
 * option parser that sets nm_ac*, and the time kept in struct nfsnode
 * other than n_mtime.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include "cbmc_harness.h"
#define NFSCLIENT 1	/* nfs_attrtimeo is under #ifdef NFSCLIENT */
#include "nfs_subs.c"

static time_t g_now;

time_t
model_gettime(void)
{
	return (g_now);
}

int
main(void)
{
	struct nfsnode *np = CBMC_NEW(struct nfsnode);
	struct vnode *vp = CBMC_NEW(struct vnode);
	struct mount *mp = CBMC_NEW(struct mount);
	struct nfsmount *nmp = CBMC_NEW(struct nfsmount);
	int minto, maxto, r;

	g_now = nondet_long();
	np->n_vnode = vp;
	np->n_mtime.tv_sec = nondet_long();
	np->n_flag = nondet_int() ? NMODIFIED : 0;
	vp->v_mount = mp;
	vp->v_type = nondet_int() ? VDIR : VREG;
	mp->mnt_data = nmp;
	/* mount option range, by arithmetic: 0 <= min <= max <= 65535 */
	minto = nondet_int() & 0xffff;
	maxto = nondet_int() & 0xffff;
	if (maxto < minto)
		maxto = minto;
	nmp->nm_acregmin = nmp->nm_acdirmin = minto;
	nmp->nm_acregmax = nmp->nm_acdirmax = maxto;

	r = nfs_attrtimeo(np);
	__CPROVER_assert(r >= minto && r <= maxto,
	    "nfs_attrtimeo: result within [min, max]");
	return (0);
}
