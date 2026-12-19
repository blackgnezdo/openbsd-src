/*
 * Harness (series1 1.151): nfsrv_fhtovp() of sys/nfs/nfs_srvsubs.c
 * (#included).
 * Property: the struct mount found by vfs_getvfs() is not used after a
 * concurrent unmount has freed it.  VFS_CHECKEXP and VFS_FHTOVP can
 * sleep (inode read, vnode allocation); dounmount() can only free the
 * mount when nobody holds it busy (it takes vfs_busy(VB_WRITE|VB_WAIT),
 * which waits for readers).  The sleep points of the filesystem ops are
 * modelled as "the unmount completes now if the mount is not busy"
 * (g_freed), and the ops assert, after the sleep, that the mount was not
 * freed (ffs_fhtovp goes on to VFS_VGET(mp, ...)).  Also asserted: every
 * vfs_busy is matched by one vfs_unbusy on every exit, and a vnode is
 * returned (with its reference) exactly when the result is 0.
 *
 * Model: one mount (static); vfs_getvfs returns it or NULL (arbitrary);
 * vfs_busy fails (VB_NOWAIT, arbitrary) or counts; the mount ops are
 * mnt_op models: CHECKEXP arbitrary error or exflags arbitrary with
 * credanon a ucred of up to NGROUPS_MAX groups; FHTOVP arbitrary error or
 * a vnode with one reference.  The request address is a sockaddr_in in
 * one mbuf with arbitrary family and port; the socket type arbitrary.
 * Not covered: the real dounmount (only its busy rule), mountd replacing
 * exports, other threads using the vnode, VFS ops other than the two
 * (their own sleeps), and the caller's use of the returned vnode.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/socket.h>
#include <sys/socketvar.h>
#include <sys/mbuf.h>
#include <netinet/in.h>
#include "cbmc_harness.h"
#include "nfs_srvsubs.c"

static struct mount g_mp;
static struct vfsops g_ops;
static int g_busy;
static int g_freed;
static struct ucred g_anon;
static struct vnode g_vnode;

/* the unmount may complete while the caller sleeps, if nobody holds the mount */
static void
model_sleep(void)
{
	if (g_busy == 0 && nondet_int())
		g_freed = 1;
}

struct mount *
vfs_getvfs(fsid_t *fsid)
{
	if (g_freed || nondet_int())
		return (NULL);
	return (&g_mp);
}

int
vfs_busy(struct mount *mp, int flags)
{
	__CPROVER_assert(mp == &g_mp && !g_freed, "vfs_busy of a freed mount");
	if (nondet_int())
		return (EBUSY);
	g_busy++;
	return (0);
}

void
vfs_unbusy(struct mount *mp)
{
	__CPROVER_assert(mp == &g_mp && !g_freed && g_busy > 0,
	    "vfs_unbusy without busy mount");
	g_busy--;
}

void
vput(struct vnode *vp)
{
	__CPROVER_assert(vp == &g_vnode && vp->v_usecount > 0,
	    "vput of an unreferenced vnode");
	vp->v_usecount--;
}

static int
model_checkexp(struct mount *mp, struct mbuf *nam, int *exflagsp,
    struct ucred **credanonp)
{
	model_sleep();
	__CPROVER_assert(!g_freed, "VFS_CHECKEXP: mount freed while in use");
	if (nondet_int())
		return (nondet_int() ? EACCES : EPERM);
	*exflagsp = nondet_int();
	*credanonp = &g_anon;
	return (0);
}

static int
model_fhtovp(struct mount *mp, struct fid *fidp, struct vnode **vpp)
{
	model_sleep();
	__CPROVER_assert(!g_freed, "VFS_FHTOVP: mount freed while in use");
	if (nondet_int())
		return (nondet_int() ? ESTALE : EINVAL);
	g_vnode.v_usecount = 1;
	*vpp = &g_vnode;
	return (0);
}

int
main(void)
{
	fhandle_t fh;
	struct vnode *vp = NULL;
	struct ucred cred;
	struct nfssvc_sock slp;
	struct mbuf *nam = CBMC_NEW(struct mbuf);
	struct sockaddr_in *sin = CBMC_NEW(struct sockaddr_in);
	int rdonly = 0, error;

	g_ops.vfs_checkexp = model_checkexp;
	g_ops.vfs_fhtovp = model_fhtovp;
	g_mp.mnt_op = &g_ops;
	g_anon.cr_ngroups = nondet_int() & (NGROUPS_MAX - 1);
	g_anon.cr_uid = nondet_uint();
	nam->m_data = (caddr_t)sin;
	nam->m_len = sizeof(*sin);
	sin->sin_family = nondet_int() ? AF_INET : AF_INET6;
	sin->sin_port = nondet_ushort();
	slp.ns_so = CBMC_NEW(struct socket);
	slp.ns_so->so_type = nondet_int() ? SOCK_STREAM : SOCK_DGRAM;
	memset(&cred, 0, sizeof(cred));
	cred.cr_uid = nondet_uint();
	memset(&fh, 0, sizeof(fh));

	error = nfsrv_fhtovp(&fh, nondet_int(), &vp, &cred, &slp, nam, &rdonly);

	__CPROVER_assert(g_busy == 0, "nfsrv_fhtovp: mount still busy on return");
	__CPROVER_assert((error == 0) == (vp != NULL && vp->v_usecount == 1),
	    "nfsrv_fhtovp: vnode returned referenced exactly on success");
	return (0);
}
