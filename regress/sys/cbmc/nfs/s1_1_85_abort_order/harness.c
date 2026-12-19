/*
 * Harness (series1 1.85): nfsrv_create() (NFSv2 CREATE of a fifo/device
 * or of an existing name) and nfsrv_mknod() (NFSv3 MKNOD) of
 * sys/nfs/nfs_serv.c (#included).
 * Property: VOP_ABORTOP() is only called on a directory vnode that still
 * holds a reference (not after vput/vrele), the pathname buffer it frees
 * (vop_generic_abortop: HASBUF without SAVESTART) was not freed before
 * (no double pool_put), the second lookup after VOP_MKNOD runs with the
 * request credential (&nfsd->nd_cr), and every vnode reference taken is
 * released on return.
 *
 * Model (as s1_1_84_mknod_pnbuf, whose nfs_namei/VOP/vfs_lookup models
 * are reused):
 *  - which entry point is arbitrary.  CREATE: NFSv2, one 96 byte request
 *    mbuf, valid handle and name length, sattr mode arbitrary.  MKNOD:
 *    NFSv3, valid handle and name length; the model nfs_namei moves the
 *    dissect position to the type word; type, sattr and major/minor
 *    arbitrary.
 *  - nfs_namei: fails (arbitrary error, namei buffer freed as the real
 *    code does) or returns dvp, startdir, dirp (one reference each),
 *    pnbuf with HASBUF and SAVESTART (as NDINIT sets), and either no leaf
 *    or an existing leaf (maybe the same vnode as dvp, two references).
 *  - VOP_CREATE/VOP_MKNOD: arbitrary result; on error they free the
 *    pathname buffer (ufs_makeinode) and leave HASBUF set; on success
 *    both keep the buffer.
 *  - VOP_ABORTOP is vop_generic_abortop (kern/vfs_default.c): frees the
 *    buffer if HASBUF and not SAVESTART; the model also asserts that the
 *    directory vnode is still referenced.
 *  - vfs_lookup after MKNOD: asserts the credential; error or a new leaf
 *    and dvp, maybe a symlink.
 *  - ndinitat is the kernel's (NDINIT: nameiop CREATE, flags incl. SAVESTART).
 *  - other VOPs, nfsm_srv* output builders, suser_ucred, nfsrv_access
 *    (nobody) return arbitrary values.
 * Not covered: NFSv2 CREATE of a regular file; the real namei/ufs code
 * behind the models; request mbuf chains; more than one request; the
 * v3 CREATE path (see 1.83).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/stat.h>
#include "cbmc_harness.h"
/*
 * IFTOVT is a lookup in kern/vfs_subr.c's iftovt_tab (not compiled here;
 * CBMC cannot encode a symbolic lookup of an enum table); the same table
 * as comparisons.
 */
static enum vtype
model_iftovt(unsigned int mode)
{
	switch ((mode & S_IFMT) >> 12) {
	case 1: return (VFIFO);
	case 2: return (VCHR);
	case 4: return (VDIR);
	case 6: return (VBLK);
	case 8: return (VREG);
	case 10: return (VLNK);
	case 12: return (VSOCK);
	case 15: return (VBAD);
	default: return (VNON);
	}
}
#undef IFTOVT
#define IFTOVT(mode)	model_iftovt(mode)
/* direct call of the model, no function pointer through mnt_op */
static int model_vptofh(struct vnode *, struct fid *);
#undef VFS_VPTOFH
#define VFS_VPTOFH(VP, FIDP)	model_vptofh(VP, FIDP)
/* nfs_subs.c's table, not compiled here */
enum vtype nv3tov_type[8] =
    { VNON, VREG, VDIR, VBLK, VCHR, VLNK, VSOCK, VFIFO };
#include "nfs_serv.c"

#define NVN 4
static struct vnode *g_leaf[NVN];
static int g_nleaf;
static struct mount g_mnt;
static struct vfsops g_ops;
static char *g_pnbuf;
static int g_pnfreed;
static int g_mknod;
void model_pool_put(struct pool *, void *);
static unsigned int *g_buf;
static struct nfsrv_descript g_nfsd;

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

/* kern/vfs_lookup.c ndinitat(), as is: NDINIT sets nameiop and flags */
void
ndinitat(struct nameidata *ndp, u_long op, u_long flags,
    enum uio_seg segflg, int dirfd, const char *namep, struct proc *p)
{
	memset(ndp, 0, sizeof(*ndp));
	ndp->ni_cnd.cn_nameiop = op;
	ndp->ni_cnd.cn_flags = flags;
	ndp->ni_segflg = segflg;
	ndp->ni_dirfd = dirfd;
	ndp->ni_dirp = namep;
	ndp->ni_cnd.cn_proc = p;
}

int
VOP_ABORTOP(struct vnode *dvp, struct componentname *cnp)
{
	__CPROVER_assert(dvp->v_usecount > 0,
	    "VOP_ABORTOP on a released directory vnode");
	if ((cnp->cn_flags & (HASBUF | SAVESTART)) == HASBUF) {
		model_pool_put(&namei_pool, cnp->cn_pnbuf);
		cnp->cn_pnbuf = NULL;
	}
	return (0);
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
	if (g_mknod)
		*dposp = (caddr_t)(g_buf + 10);	/* type word */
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
	__CPROVER_assert(ndp->ni_cnd.cn_cred == &g_nfsd.nd_cr,
	    "second lookup uses the request credential");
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
	struct nfssvc_sock slp;
	struct proc p;
	struct mbuf *mrq = NULL, *md;
	unsigned int *buf;
	int i;

	g_ops.vfs_vptofh = model_vptofh;
	g_mnt.mnt_op = &g_ops;
	buf = CBMC_NEW_ARRAY(unsigned int, 24);
	g_buf = buf;
	buf[0] = htonl(NFSX_V3FH);	/* v3: file handle length (v2: handle byte) */
	buf[8] = htonl(1);		/* name length */
	buf[9] = nondet_uint();		/* v2 sattr: sa_mode (file type); size 0 */
	buf[10] = nondet_uint();	/* v3 mknod: file type */
	buf[11] = nondet_uint();	/* v3 mknod: major (sattr is modelled) */
	buf[12] = nondet_uint();	/* v3 mknod: minor */
	md = CBMC_NEW(struct mbuf);
	md->m_data = (caddr_t)buf;
	md->m_len = 96;
	memset(&g_nfsd, 0, sizeof(g_nfsd));
	g_nfsd.nd_md = md;
	g_nfsd.nd_dpos = (caddr_t)buf;
	g_nfsd.nd_nam = md;
	g_mknod = nondet_int();
	if (g_mknod) {
		g_nfsd.nd_flag = ND_NFSV3;
		(void)nfsrv_mknod(&g_nfsd, &slp, &p, &mrq);
	} else {
		g_nfsd.nd_flag = 0;
		(void)nfsrv_create(&g_nfsd, &slp, &p, &mrq);
	}

	for (i = 0; i < NVN; i++)
		__CPROVER_assert(i >= g_nleaf || g_leaf[i]->v_usecount == 0,
		    "leaf vnode released on return");
	return (0);
}
