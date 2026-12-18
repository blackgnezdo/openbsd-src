/*
 * Harness (series1 1.82): nfsrv_fhtovp() of sys/nfs/nfs_srvsubs.c.
 * Property: the anonymous credential returned by VFS_CHECKEXP() (a
 * pointer into the export table) is not read after VFS_FHTOVP() has
 * slept, during which mountd may have replaced the exports and freed the
 * netcred (vfs_free_addrlist, kern/vfs_subr.c).  Checked by --pointer-check:
 * a read of the freed credential is a use-after-free.
 * Model:
 *  - vfs_getvfs returns one mount; vfs_busy succeeds.
 *  - vfsops.vfs_checkexp hands out a cred object (CBMC_NEW) as credanon,
 *    arbitrary exflags, at most 3 groups (NGROUPS_MAX is 16; loop
 *    unwound 5), arbitrary ids.
 *  - vfsops.vfs_fhtovp is the sleep point: it frees that cred (the
 *    re-export), returns an arbitrary error or success with a vnode.
 *  - request cred has arbitrary uid (0 and non-0), arbitrary nam port and
 *    socket type.
 * Not covered: the real export table, other interleavings than "freed at
 * VFS_FHTOVP", vnode locking details.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/namei.h>
#include <sys/mbuf.h>
#include <sys/socket.h>
#include <sys/socketvar.h>
#include <sys/pool.h>
#include <nfs/rpcv2.h>
#include <nfs/nfsproto.h>
#include <nfs/nfs.h>
#include <nfs/xdr_subs.h>
#include <nfs/nfs_var.h>
#include <nfs/nfsm_subs.h>
#include <netinet/in.h>
#include "cbmc_harness.h"

static struct mount g_mnt;
static struct vfsops g_ops;
static struct ucred *g_anon;
static int g_exflags;

struct mount *
vfs_getvfs(fsid_t *fsid)
{
	return (&g_mnt);
}

int
vfs_busy(struct mount *mp, int flags)
{
	return (0);
}

static int
model_checkexp(struct mount *mp, struct mbuf *nam, int *exflagsp,
    struct ucred **credanonp)
{
	if (nondet_int())
		return (EACCES);
	g_anon = CBMC_NEW(struct ucred);
	g_anon->cr_uid = nondet_uint();
	g_anon->cr_gid = nondet_uint();
	g_anon->cr_ngroups = nondet_int() & 3;
	g_anon->cr_groups[0] = nondet_uint();
	g_anon->cr_groups[1] = nondet_uint();
	g_anon->cr_groups[2] = nondet_uint();
	*exflagsp = g_exflags = nondet_int();
	*credanonp = g_anon;
	return (0);
}

static int
model_fhtovp(struct mount *mp, struct fid *fidp, struct vnode **vpp)
{
	/* sleep point: mountd re-exports, the old netcred is freed */
	free(g_anon, M_TEMP, 0);
	g_anon = NULL;
	if (nondet_int())
		return (ESTALE);
	*vpp = CBMC_NEW(struct vnode);
	return (0);
}

int
main(void)
{
	fhandle_t fh;
	struct vnode *vp;
	struct ucred cred;
	struct nfssvc_sock slp;
	struct socket so;
	struct mbuf *nam;
	struct sockaddr_in *sin;
	int rdonly, error;

	g_ops.vfs_checkexp = model_checkexp;
	g_ops.vfs_fhtovp = model_fhtovp;
	g_mnt.mnt_op = &g_ops;
	nam = CBMC_NEW(struct mbuf);
	sin = CBMC_NEW(struct sockaddr_in);
	sin->sin_family = nondet_int() ? AF_INET : AF_UNSPEC;
	sin->sin_port = nondet_ushort();
	nam->m_data = (caddr_t)sin;
	nam->m_len = sizeof(*sin);
	so.so_type = nondet_int() ? SOCK_STREAM : SOCK_DGRAM;
	slp.ns_so = &so;
	cred.cr_uid = nondet_int() ? 0 : 1;
	cred.cr_ngroups = 0;

	error = nfsrv_fhtovp(&fh, nondet_int(), &vp, &cred, &slp, nam, &rdonly);
	(void)error;
	return (0);
}
