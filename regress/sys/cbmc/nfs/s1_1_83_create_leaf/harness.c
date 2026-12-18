/*
 * Harness (series1 1.83): nfsrv_create() of sys/nfs/nfs_serv.c
 * (#included: its static inline dissect helpers keep their bodies).
 * Property: when nfsrv_create returns, every leaf vnode it was handed
 * locked and referenced (nfs_namei finding an existing name, VOP_CREATE,
 * vfs_lookup after VOP_MKNOD) has been released: v_usecount is back to 0.
 * A GUARDED create of an existing name (EEXIST) or an EXCLUSIVE create
 * whose VOP_SETATTR fails used to leave the leaf locked forever.  Also
 * asserted in the models: no vput/vrele of a vnode with v_usecount 0 and
 * no pool_put of the pathname buffer twice.
 *
 * Model:
 *  - request: NFSv3 (CREATE of a regular file: guarded, unchecked and
 *    exclusive; v2 and device nodes are the target of 1.84), the request mbuf is one 96 byte
 *    buffer: file handle length and name length valid, the
 *    words that follow (create mode, verifier / v2 sattr) arbitrary.
 *  - nfs_namei: fails (arbitrary error, namei buffer freed as the real
 *    code does) or returns dvp, startdir, dirp (one reference each),
 *    pnbuf with HASBUF, and either no leaf or an existing leaf; the leaf
 *    may be the same vnode as dvp (name "."), then it has two references.
 *  - VOP_CREATE/VOP_MKNOD: arbitrary result; on error they free the
 *    pathname buffer (ufs_makeinode) and leave HASBUF set; on success
 *    CREATE returns a new leaf, both keep the buffer (SAVESTART).
 *  - vfs_lookup after MKNOD: error or a new leaf and dvp, maybe a symlink.
 *  - other VOPs, nfsm_srv* output builders, suser_ucred, nfsrv_access
 *    (nobody) return arbitrary values.
 * Not covered: NFSv2 and device creates (see 1.84); the real namei/ufs code behind the models; request mbuf
 * chains (single mbuf); more than one request.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include "cbmc_harness.h"
#include "nfs_serv.c"

#define NVN 4
static struct vnode *g_leaf[NVN];
static int g_nleaf;
static struct mount g_mnt;
static struct vfsops g_ops;
static char *g_pnbuf;
static int g_pnfreed;

static void
addleaf(struct vnode *vp)
{
	__CPROVER_assert(g_nleaf < NVN, "harness: leaf table");
	g_leaf[g_nleaf++] = vp;
}

static struct vnode *
newvn(int leaf, int refs)
{
	struct vnode *vp = CBMC_NEW(struct vnode);

	vp->v_usecount = refs;
	vp->v_mount = &g_mnt;
	if (leaf)
		addleaf(vp);
	return (vp);
}

void
vput(struct vnode *vp)
{
	__CPROVER_assert(vp->v_usecount > 0, "vput of an unreferenced vnode");
	vp->v_usecount--;
}

int
vrele(struct vnode *vp)
{
	__CPROVER_assert(vp->v_usecount > 0, "vrele of an unreferenced vnode");
	vp->v_usecount--;
	return (0);
}

void
vref(struct vnode *vp)
{
	vp->v_usecount++;
}

void
vattr_null(struct vattr *vap)
{
	memset(vap, 0, sizeof(*vap));
	vap->va_type = VNON;
	vap->va_size = VNOVAL;
	vap->va_mode = VNOVAL;
}

int
nfsm_srvsattr(struct nfsrv_descript *nfsd, struct vattr *va)
{
	if (nondet_int())
		return (EBADRPC);
	if (nondet_int())
		va->va_size = nondet_ulong();
	return (0);
}

void
model_pool_put(struct pool *pp, void *v)
{
	__CPROVER_assert(v == g_pnbuf && !g_pnfreed,
	    "namei pathname buffer freed at most once");
	g_pnfreed = 1;
}

int
nfs_namei(struct nameidata *ndp, fhandle_t *fhp, int len,
    struct nfssvc_sock *slp, struct mbuf *nam, struct mbuf **mdp,
    caddr_t *dposp, struct vnode **retdirp, struct proc *p)
{
	int error;

	*retdirp = NULL;
	g_pnbuf = CBMC_NEW_ARRAY(char, 8);
	ndp->ni_cnd.cn_pnbuf = g_pnbuf;
	if (nondet_int()) {
		error = nondet_int();
		if (error == 0)
			error = ENOENT;
		if (nondet_int())
			*retdirp = newvn(0, 1);
		g_pnfreed = 1;		/* out: pool_put in nfs_namei */
		return (error);
	}
	*retdirp = newvn(0, 1);
	ndp->ni_startdir = newvn(0, 1);
	ndp->ni_dvp = newvn(0, 1);
	ndp->ni_vp = NULL;
	if (nondet_int()) {
		if (nondet_int()) {
			ndp->ni_vp = ndp->ni_dvp;
			ndp->ni_vp->v_usecount = 2;
			addleaf(ndp->ni_vp);
		} else
			ndp->ni_vp = newvn(1, 1);
	}
	ndp->ni_cnd.cn_flags |= HASBUF;
	return (0);
}

int
VOP_CREATE(struct vnode *dvp, struct vnode **vpp, struct componentname *cnp,
    struct vattr *vap)
{
	if (nondet_int()) {
		model_pool_put(&namei_pool, cnp->cn_pnbuf);	/* ufs_makeinode */
		return (nondet_int() ? EIO : ENOSPC);
	}
	*vpp = newvn(1, 1);
	return (0);
}

int
VOP_MKNOD(struct vnode *dvp, struct vnode **vpp, struct componentname *cnp,
    struct vattr *vap)
{
	if (nondet_int()) {
		model_pool_put(&namei_pool, cnp->cn_pnbuf);	/* ufs_makeinode */
		return (nondet_int() ? EIO : ENOSPC);
	}
	*vpp = newvn(0, 1);	/* released by the lookup below */
	return (0);
}

int
vfs_lookup(struct nameidata *ndp)
{
	if (nondet_int())
		return (ENOENT);
	ndp->ni_dvp = newvn(0, 1);
	ndp->ni_vp = newvn(1, 1);
	if (nondet_int())
		ndp->ni_cnd.cn_flags |= ISSYMLINK;
	return (0);
}

static int
model_vptofh(struct vnode *vp, struct fid *fidp)
{
	return (nondet_int() ? EOPNOTSUPP : 0);
}

int
main(void)
{
	struct nfsrv_descript nfsd;
	struct nfssvc_sock slp;
	struct proc p;
	struct mbuf *mrq = NULL, *md;
	unsigned int *buf;
	int i;

	g_ops.vfs_vptofh = model_vptofh;
	g_mnt.mnt_op = &g_ops;
	buf = CBMC_NEW_ARRAY(unsigned int, 24);
	buf[0] = htonl(NFSX_V3FH);	/* v3: file handle length (v2: handle byte) */
	buf[8] = htonl(1);		/* name length */
	for (i = 9; i < 13; i++)
		buf[i] = nondet_uint();	/* how, verifier / sattr */
	md = CBMC_NEW(struct mbuf);
	md->m_data = (caddr_t)buf;
	md->m_len = 96;
	memset(&nfsd, 0, sizeof(nfsd));
	nfsd.nd_md = md;
	nfsd.nd_dpos = (caddr_t)buf;
	nfsd.nd_nam = md;
	nfsd.nd_flag |= ND_NFSV3;	/* the changed paths: v3 VREG creates */

	(void)nfsrv_create(&nfsd, &slp, &p, &mrq);

	for (i = 0; i < NVN; i++)
		__CPROVER_assert(i >= g_nleaf || g_leaf[i]->v_usecount == 0,
		    "nfsrv_create: leaf vnode released on return");
	return (0);
}
