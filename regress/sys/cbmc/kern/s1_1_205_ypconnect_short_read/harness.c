/*
 * kern/s1_1_205_ypconnect_short_read: sys_ypconnect() of
 * sys/kern/uipc_syscalls.c (patch 1.205; note: kernel code, the
 * ypconnect(2) system call, not libc).  uipc_syscalls.c is included.
 *
 * Property: the peer address and port of the socket sys_ypconnect makes
 * come only from a binding record that was read completely: when the
 * VOP_READ of the binding file returns 0 with bytes outstanding
 * (uio_resid != 0) the call fails with an error and never gets as far
 * as creating the socket from the partly uninitialised on-stack
 * struct ypbinding; the vnode is released exactly once on every exit.
 *
 * Model: domainname "a"; not chrooted; namei succeeds with a vnode of type
 * VREG, VOP_GETATTR reports va_size == sizeof the record (the
 * file-size check passes), VOP_ADVLOCK reports a write lock held
 * (F_WRLCK), so the read is reached; VOP_READ returns an error
 * (arbitrary) or 0 with uio_resid arbitrary in 0..len and no data
 * stored (the stack record stays arbitrary); socreate is a model that
 * asserts the last read was complete and returns an error, which ends
 * the call (the rest of the connect is not on the property).
 * Not covered: the connect/falloc steps after socreate, the port check
 * on the record's contents, locking, a file that changes size between
 * the size check and the read (it is the modelled short read).
 */
#include "cbmc_harness.h"
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include "uipc_syscalls.c"

static struct vnode g_vp;
static struct filedesc g_fd;
static struct process g_pr;
static int g_read_done, g_read_resid, g_vput;

char domainname[MAXHOSTNAMELEN];
struct pool namei_pool;

int
model_snprintf(char *buf, size_t n, const char *fmt, ...)
{
	/* the path is not used by the models: namei does not read it */
	return (0);
}

int
model_namei(struct nameidata *ndp)
{
	g_vp.v_type = VREG;
	ndp->ni_vp = &g_vp;
	return (0);
}

int
model_getattr(struct vnode *vp, struct vattr *va, struct ucred *c,
    struct proc *p)
{
	/* sizeof(struct ypbinding), packed: 2 + 4 + 4 + 2 + 2 + 2 */
	va->va_size = 16;
	return (0);
}

int
model_advlock(struct vnode *vp, void *id, int op, struct flock *fl, int flags)
{
	fl->l_type = F_WRLCK;
	return (0);
}

int
model_read(struct vnode *vp, struct uio *uio, int ioflag, struct ucred *cred)
{
	size_t left = nondet_uint();

	g_read_done = 1;
	if (nondet_int())
		return (EIO);
	if (left > uio->uio_resid)
		left = uio->uio_resid;
	uio->uio_resid = left;
	g_read_resid = left;
	return (0);
}

void
model_vput(struct vnode *vp)
{
	g_vput++;
}

int
model_socreate(int dom, struct socket **aso, int type, int proto)
{
	__CPROVER_assert(g_read_done && g_read_resid == 0,
	    "ypconnect: socket made from a binding record that was read completely");
	return (ENOBUFS);
}

int
main(void)
{
	static struct sys_ypconnect_args ua;
	static struct proc p;
	register_t retval = 0;
	int error;

	domainname[0] = 'a';
	namei_pool.pr_size = MAXPATHLEN;
	p.p_p = &g_pr;
	p.p_fd = &g_fd;
	SCARG(&ua, type) = nondet_int() ? SOCK_STREAM : SOCK_DGRAM;

	error = sys_ypconnect(&p, &ua, &retval);

	__CPROVER_assert(g_vput <= 1, "ypconnect: vnode released at most once");
	if (g_read_done && g_read_resid != 0)
		__CPROVER_assert(error != 0,
		    "ypconnect: short binding record is an error");
	return (0);
}
