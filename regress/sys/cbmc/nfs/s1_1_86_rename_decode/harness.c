/*
 * Harness (series1 1.86): nfsrv_rename() of sys/nfs/nfs_serv.c
 * (#included: its static inline dissect helpers keep their bodies).
 * Property: whatever happens after the source nfs_namei() succeeded
 * (malformed target file handle or name, target lookup failure, target
 * exists or not, rename success or failure), nfsrv_rename returns with
 * every reference taken by the lookups released: v_usecount 0 on the
 * source dvp, source vp, source startdir, the saved directory vnodes
 * (fdirp, tdirp) and the target vnodes, and each namei pathname buffer
 * freed exactly once (no leak, no double pool_put).  On a decode failure
 * the old nfsmout released dvp only when it differed from fdirp and never
 * freed the pathname buffer.
 *
 * Model:
 *  - request: v2 or v3 (arbitrary); one 96 byte mbuf.  Source part: valid
 *    file handle and name (words 0..8), the model nfs_namei moves the
 *    dissect position to word 9; target part: word 9 (v3: handle length,
 *    v2: handle byte) and word 17 (name length) arbitrary, so a wrong
 *    handle length or bad name length makes the decode fail.
 *  - nfs_namei, first call: fails (buffer freed as the real code does)
 *    or returns one reference each on dvp, vp, startdir and dirp (separate
 *    vnodes: the references are separate even when the vnode is the same)
 *    and a pathname buffer.  Second call: the same, with vp possibly
 *    NULL; dvp, vp locked.
 *  - VOP_RENAME releases the four vnodes it is given as ufs_rename does
 *    (dvp and vp of both sides, vp of the target if any).
 *  - VOP_ABORTOP, VOP_GETATTR, uvm_vnp_uncache, reply builders, nfsrv_access
 *    have no body (arbitrary results).
 * Not covered: the vnode types (all VNON, so the type-mismatch EEXIST/
 * EISDIR branches are not taken), real namei/ufs behind the models, the
 * same vnode being source and target, mbuf chains, the VM test.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include "cbmc_harness.h"
#include "nfs_serv.c"

#define NVN 12
static struct vnode *g_vn[NVN];
static int g_nvn;
static struct mount g_mnt;
static char *g_pn[2];
static int g_pnfreed[2];
static int g_ncall;
static unsigned int *g_buf;

static struct vnode *
newvn(void)
{
	struct vnode *vp = CBMC_NEW(struct vnode);

	__CPROVER_assert(g_nvn < NVN, "harness: vnode table");
	vp->v_usecount = 1;
	vp->v_mount = &g_mnt;
	g_vn[g_nvn++] = vp;
	return (vp);
}

int
vrele(struct vnode *vp)
{
	__CPROVER_assert(vp->v_usecount > 0, "vrele of an unreferenced vnode");
	vp->v_usecount--;
	return (0);
}

void
vput(struct vnode *vp)
{
	__CPROVER_assert(vp->v_usecount > 0, "vput of an unreferenced vnode");
	vp->v_usecount--;
}

void
model_pool_put(struct pool *pp, void *v)
{
	int i, found = 0;

	for (i = 0; i < 2; i++) {
		if (v == g_pn[i]) {
			__CPROVER_assert(!g_pnfreed[i],
			    "namei pathname buffer freed at most once");
			g_pnfreed[i] = 1;
			found = 1;
		}
	}
	__CPROVER_assert(found, "pool_put of a namei pathname buffer");
}

int
nfs_namei(struct nameidata *ndp, fhandle_t *fhp, int len,
    struct nfssvc_sock *slp, struct mbuf *nam, struct mbuf **mdp,
    caddr_t *dposp, struct vnode **retdirp, struct proc *p)
{
	int call = g_ncall++;

	__CPROVER_assert(call < 2, "harness: two lookups");
	*retdirp = NULL;
	g_pn[call] = CBMC_NEW_ARRAY(char, 8);
	ndp->ni_cnd.cn_pnbuf = g_pn[call];
	*dposp = (caddr_t)(g_buf + 9);	/* past the source file name */
	if (nondet_int()) {
		if (nondet_int())
			*retdirp = newvn();
		g_pnfreed[call] = 1;	/* out: pool_put in nfs_namei */
		return (nondet_int() ? ENOENT : EACCES);
	}
	*retdirp = newvn();
	ndp->ni_startdir = newvn();
	ndp->ni_dvp = newvn();
	ndp->ni_vp = NULL;
	if (call == 0 || nondet_int())
		ndp->ni_vp = newvn();
	ndp->ni_cnd.cn_flags |= HASBUF;
	return (0);
}

int
VOP_RENAME(struct vnode *fdvp, struct vnode *fvp, struct componentname *fcnp,
    struct vnode *tdvp, struct vnode *tvp, struct componentname *tcnp)
{
	/* ufs_rename releases all four, tvp only if there is one */
	if (tdvp == tvp)
		vrele(tdvp);
	else
		vput(tdvp);
	if (tvp)
		vput(tvp);
	vrele(fdvp);
	vrele(fvp);
	return (nondet_int() ? EIO : 0);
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

	g_mnt.mnt_op = NULL;
	buf = CBMC_NEW_ARRAY(unsigned int, 24);
	g_buf = buf;
	buf[0] = htonl(NFSX_V3FH);	/* v3: file handle length */
	buf[8] = htonl(1);		/* name length */
	buf[9] = nondet_uint();		/* target: v3 handle length */
	buf[17] = nondet_uint();	/* target: name length */
	md = CBMC_NEW(struct mbuf);
	md->m_data = (caddr_t)buf;
	md->m_len = 96;
	memset(&nfsd, 0, sizeof(nfsd));
	nfsd.nd_md = md;
	nfsd.nd_dpos = (caddr_t)buf;
	nfsd.nd_nam = md;
	if (nondet_int())
		nfsd.nd_flag |= ND_NFSV3;

	(void)nfsrv_rename(&nfsd, &slp, &p, &mrq);

	for (i = 0; i < NVN; i++)
		__CPROVER_assert(i >= g_nvn || g_vn[i]->v_usecount == 0,
		    "nfsrv_rename: every looked-up vnode released on return");
	for (i = 0; i < 2; i++)
		__CPROVER_assert(i >= g_ncall || g_pnfreed[i],
		    "nfsrv_rename: every namei pathname buffer freed");
	return (0);
}
