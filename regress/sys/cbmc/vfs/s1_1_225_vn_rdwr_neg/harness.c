/*
 * Harness: vn_rdwr() of sys/kern/vfs_vnops.c (patch 1.225).
 *
 * vn_rdwr takes `int len` and stores it into iov_len and uio_resid, both
 * size_t.  Callers (exec vmcmds, coredump, vnd) pass size_t values
 * truncated to int, so len may be negative.  The harness calls vn_rdwr
 * with an arbitrary int len, rw read or write, arbitrary ioflg (with or
 * without IO_NODELOCKED), and models VOP_READ/VOP_WRITE (the filesystem)
 * as functions that assert the request they receive is a length an int
 * can carry (uio_resid and iov_len <= INT_MAX) and equals len.
 * Properties: len < 0 returns EINVAL and the filesystem is not called;
 * the filesystem is never handed a length above INT_MAX.
 * Reachability of the pre-patch failure: needs a caller whose int
 * length is negative (a size_t >= 2^31 truncated at the call).  No such
 * caller is known in the stock tree; the model takes len arbitrary.
 * Not covered: vn_lock/VOP_UNLOCK internals (no body), what a
 * filesystem does with a huge resid, the aresid semantics for len >= 0
 * beyond resid being what the filesystem left.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/errno.h>

#include "cbmc_harness.h"

static int g_len, g_calls;

static int
check_uio(struct uio *uio)
{
	g_calls++;
	__CPROVER_assert(uio->uio_resid <= INT_MAX,
	    "vn_rdwr: filesystem not given uio_resid above INT_MAX");
	__CPROVER_assert(uio->uio_iov->iov_len <= INT_MAX,
	    "vn_rdwr: filesystem not given iov_len above INT_MAX");
	__CPROVER_assert(uio->uio_resid == (size_t)g_len,
	    "vn_rdwr: filesystem given the caller's length");
	return (nondet_int() ? 0 : EIO);
}

int
VOP_READ(struct vnode *vp, struct uio *uio, int ioflag, struct ucred *cred)
{
	return (check_uio(uio));
}

int
VOP_WRITE(struct vnode *vp, struct uio *uio, int ioflag, struct ucred *cred)
{
	return (check_uio(uio));
}

int
main(void)
{
	static struct vnode vn;
	static char buf[8];
	size_t resid = 0, *rp;
	int len, error, ioflg;
	enum uio_rw rw;

	len = nondet_int();
	g_len = len;
	rw = nondet_int() ? UIO_READ : UIO_WRITE;
	ioflg = nondet_int() ? IO_NODELOCKED : 0;
	rp = nondet_int() ? &resid : NULL;

	error = vn_rdwr(rw, &vn, buf, len, 0, UIO_SYSSPACE, ioflg, NULL,
	    rp, NULL);

	__CPROVER_assert(len >= 0 || (error == EINVAL && g_calls == 0),
	    "vn_rdwr: negative length returns EINVAL without calling the filesystem");
	return (0);
}
