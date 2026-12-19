/*
 * Harness (series1 1.188): mountnfs() of sys/nfs/nfs_vfsops.c
 * (#included) and what runs after a failed mount.
 * Property: when mountnfs fails (nfs_connect fails, nfs_nget fails, or
 * the root VOP_GETATTR fails after nfs_nget), the nfsmount is not freed
 * while the cached root vnode still refers to it (the later reclaim reads
 * VFSTONFS(mp)) or while its nm_rtimeout callback (nfs_timer, armed by an
 * RPC) is pending: any access of freed memory is a CBMC dereference
 * failure.  The nfsmount is released only through the deferred
 * nfs_reaper, and no vnode of the mount is left cached.
 *
 * Model: the kernel's own mountnfs, nfs_decode_args and nfs_reaper;
 *  - args: zero except sotype (SOCK_DGRAM, connected in mountnfs, or
 *    SOCK_STREAM, deferred) and a 28 byte handle; nam one mbuf (m_freem
 *    has no body);
 *  - nfs_connect: arbitrary result; nfs_nget: arbitrary error or the one
 *    root vnode (on the mount's vnode list: g_cached); VOP_GETATTR
 *    arbitrary result, and it may arm nm_rtimeout as nfs_request does
 *    (timeout_add of nfs_timer);
 *  - vflush(FORCECLOSE) reclaims the cached vnode: the model reads
 *    VFSTONFS(mp) like nfs_reclaim does;
 *  - timeouts: timeout_set_proc/add/del keep one pending callback;
 *  - after a failure, in arbitrary order: the pending callback fires
 *    (nfs_timer model reads the nfsmount; nfs_reaper frees it) and the
 *    vnode recycler reclaims a vnode that is still cached.
 * Not covered: concurrency inside nfs_timer/nfs_request (a callback
 * that is already running when timeout_del is called; the reaper
 * runs after it only by the kernel's timeout ordering), the real
 * nfs_nget/nfs_reclaim and the nm_ntree tree, more than one vnode, the
 * success path's later unmount.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/mbuf.h>
#include <sys/timeout.h>
#include "cbmc_harness.h"
#include "nfs_vfsops.c"

static struct vnode *g_vp;		/* the root vnode while cached */
static int g_cached;
static struct timeout *g_pending;	/* the one timeout of interest */

void
timeout_set_proc(struct timeout *to, void (*fn)(void *), void *arg)
{
	to->to_func = fn;
	to->to_arg = arg;
}

int
timeout_add(struct timeout *to, int ticks)
{
	g_pending = to;
	return (1);
}

int
timeout_del(struct timeout *to)
{
	if (g_pending == to) {
		g_pending = NULL;
		return (1);
	}
	return (0);
}

/* nfs_socket.c nfs_timer(): reads the mount it is given */
void
nfs_timer(void *arg)
{
	struct nfsmount *nmp = arg;

	(void)nmp->nm_flag;
	(void)nmp->nm_mountp->mnt_data;
}

/* nfs_node.c nfs_reclaim(): VFSTONFS(mp) of the vnode's mount */
static void
model_reclaim(struct vnode *vp)
{
	struct nfsmount *nmp = VFSTONFS(vp->v_mount);

	(void)nmp->nm_ntree;
	g_cached = 0;
}

int
nfs_connect(struct nfsmount *nmp, struct nfsreq *rep)
{
	if (nondet_int())
		return (EHOSTUNREACH);
	return (0);
}

int
nfs_nget(struct mount *mp, nfsfh_t *fhp, int fhsize, struct nfsnode **npp)
{
	struct nfsnode *np;

	if (nondet_int())
		return (ESTALE);
	g_vp = CBMC_NEW(struct vnode);
	np = CBMC_NEW(struct nfsnode);
	g_vp->v_mount = mp;
	g_vp->v_data = np;
	np->n_vnode = g_vp;
	g_cached = 1;
	*npp = np;
	return (0);
}

int
VOP_GETATTR(struct vnode *vp, struct vattr *vap, struct ucred *cred,
    struct proc *p)
{
	struct nfsmount *nmp = VFSTONFS(vp->v_mount);

	if (nondet_int())
		timeout_add(&nmp->nm_rtimeout, 1);	/* nfs_request */
	return (nondet_int() ? EBADF : 0);
}

void
vput(struct vnode *vp)
{
}

int
vflush(struct mount *mp, struct vnode *skipvp, int flags)
{
	if ((flags & FORCECLOSE) && g_cached)
		model_reclaim(g_vp);
	return (0);
}

static void
fire(void)
{
	if (g_pending) {
		struct timeout *to = g_pending;

		g_pending = NULL;
		(*to->to_func)(to->to_arg);
	}
}

int
main(void)
{
	struct mount *mp = CBMC_NEW(struct mount);
	struct nfs_args args;
	struct mbuf *nam = CBMC_NEW(struct mbuf);
	struct proc p;
	struct ucred cred;
	struct vnode *vp = NULL;
	char hst[MNAMELEN], fh[NFSX_V3FHMAX];
	int error;

	memset(&args, 0, sizeof(args));
	memset(hst, 0, sizeof(hst));
	args.sotype = nondet_int() ? SOCK_DGRAM : SOCK_STREAM;
	args.fh = (u_char *)fh;
	args.fhsize = 28;
	memset(fh, 0, sizeof(fh));
	memset(&p, 0, sizeof(p));
	p.p_ucred = &cred;

	error = mountnfs(&args, mp, nam, "/mnt", hst, &vp, &p);

	if (error) {
		if (nondet_int()) {
			fire();
			if (g_cached)
				model_reclaim(g_vp);
		} else {
			if (g_cached)
				model_reclaim(g_vp);
			fire();
		}
		__CPROVER_assert(mp->mnt_data == NULL && !g_cached,
		    "failed mount: no cached vnode, mnt_data cleared");
	}
	return (0);
}
