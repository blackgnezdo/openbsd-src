/*
 * msdosfs/rename: msdosfs_rename (sys/msdosfs/msdosfs_vnops.c) with its
 * vnode references and locks as ghost state, called as dorenameat
 * (kern/vfs_syscalls.c) calls VOP_RENAME, and followed by what
 * dorenameat does after it (the vrele of both ni_startdir references).
 *
 * The vnodes on entry, as namei leaves them:
 *  fdvp  unlocked, 2 references (ni_dvp, and ni_startdir: SAVESTART);
 *  fvp   unlocked, 1 reference, plus 0 or 1 held by others;
 *  tdvp  locked, 2 references (ni_dvp, ni_startdir); either fdvp
 *        itself (same parent: both references counted on one vnode)
 *        or another directory;
 *  tvp   NULL, or locked with 1 reference plus 0 or 1 held by others,
 *        of the same kind (file or directory) as fvp (dorenameat checks).
 * fvp != tdvp, fvp != tvp (dorenameat checks).  fvp is a file or a
 * directory; its DE_RENAME may already be set by another rename.
 *
 * A vnode whose count drops to 0 may be reclaimed at once (another
 * thread recycles it): its denode is freed (msdosfs_reclaim), so a
 * later access through a saved denode pointer is a pointer failure.
 *
 * Models (replace):
 *  - vref, vrele, vput, vn_lock, VOP_UNLOCK: the count and R's lock;
 *    "vn_lock of a vnode R holds" (it would deadlock), "unlock of a
 *    vnode R holds", "vrele of a vnode with references";
 *  - vfs_relookup (kern/vfs_lookup.c): locks dvp, then VOP_LOOKUP
 *    finds: the original vnode (vget: referenced and locked), another
 *    vnode now at the name (a new vnode, locked, one reference), or
 *    nothing: for the source (DELETE) that is ENOENT, and the error
 *    path vputs dvp; for the target (RENAME) EJUSTRETURN, a return of
 *    0 with *vpp NULL.  On success SAVESTART takes another reference
 *    to dvp, which stays locked (LOCKPARENT), and the leaf stays locked
 *    (LOCKLEAF).  While the source directory has DE_RENAME set nobody
 *    else can remove or rename it (the comment in msdosfs_rename), so
 *    the source lookup then finds the original vnode; with
 *    RELOOKUP_EIO 1 the target's lookup may also fail with EIO (for
 *    the source an error takes the ENOENT path: the same accounting
 *    for a file; for a directory the "rename: lost dir entry" panic,
 *    so the source's lookup of a directory with DE_RENAME is not made
 *    to fail); with
 *    SRC_ENOENT 0 the source name is always found (no ENOENT);
 *  - doscheckpath: vputs the target directory once on every path (its
 *    loop vputs each directory it leaves and the last one at "out"),
 *    returns 0 or an error;
 *  - bread, brelse, bwrite: one buffer of a cluster; bwrite releases it.
 * Without a body (nobody, arbitrary results, no side effects):
 * VOP_ABORTOP, VOP_ACCESS, dosdirempty, removede, uniqdosname,
 * createde, pcbmap, reinsert, cache_purge, knote_locked.
 *
 * Properties: no use of freed memory (pointer checks), the models'
 * asserts, and after dorenameat's vreles:
 *  - "no vnode left locked";
 *  - "references balanced": every vnode holds exactly the references
 *    others held before (0 for fdvp, tdvp, and vnodes the lookups
 *    returned);
 *  - "DE_RENAME cleared when the directory rename ends", for a source
 *    directory whose denode was not freed and whose DE_RENAME this
 *    call set.
 * Not covered: the directory contents and FAT (removede, createde,
 * pcbmap have no bodies), the ".." rewrite's data, tdvp == tvp, a
 * lookup result that is one of the other argument vnodes, more than
 * one other holder, interleavings other than the lookup results.
 */
#include "cbmc_harness.h"
#include "msdosfs_vnops.c"

#ifndef RELOOKUP_EIO
#define RELOOKUP_EIO	0
#endif
#ifndef SRC_ENOENT
#define SRC_ENOENT	1	/* 0: the source name does not disappear */
#endif

/* a vnode with its ghost state */
struct gv {
	struct vnode v;
	int locked;	/* R holds its lock */
	int others;	/* references held by others */
	int dead;	/* its denode was freed */
};
#define G(vp)	((struct gv *)(vp))
#define NV	6
static struct gv *V[NV];
static int nv;

static struct mount *mp;
static struct msdosfsmount *pmp;
static struct vnode *fvp0, *fdvp0, *tdvp0;
static struct componentname *fcnp0, *tcnp0;

static struct vnode *
mkvnode(int dir, uint32_t cluster, int refs, int others, int locked)
{
	struct gv *g = CBMC_NEW(struct gv);
	struct denode *de = CBMC_NEW(struct denode);

	__CPROVER_assert(nv < NV, "vnode table");
	V[nv++] = g;
	g->v.v_mount = mp;
	g->v.v_type = dir ? VDIR : VREG;
	g->v.v_data = de;
	g->v.v_usecount = refs + others;
	g->others = others;
	g->locked = locked;
	g->dead = 0;
	de->de_vnode = &g->v;
	de->de_pmp = pmp;
	de->de_Attributes = dir ? ATTR_DIRECTORY : 0;
	de->de_StartCluster = cluster;
	de->de_flag = 0;
	return (&g->v);
}

void
model_vref(struct vnode *vp)
{
	__CPROVER_assert(!G(vp)->dead && vp->v_usecount > 0,
	    "vref of a referenced vnode");
	vp->v_usecount++;
}

int
model_vrele(struct vnode *vp)
{
	__CPROVER_assert(vp->v_usecount > 0,
	    "vrele of a vnode with references");
	vp->v_usecount--;
	if (vp->v_usecount == 0 && !G(vp)->locked && nondet_bool()) {
		/* recycled: msdosfs_reclaim frees the denode */
		free(vp->v_data, M_MSDOSFSNODE, sizeof(struct denode));
		vp->v_data = NULL;
		G(vp)->dead = 1;
	}
	return (0);
}

int
model_vn_lock(struct vnode *vp, int flags)
{
	(void)flags;
	__CPROVER_assert(!G(vp)->locked, "vn_lock of a vnode R holds");
	__CPROVER_assert(vp->v_usecount > 0, "vn_lock of a referenced vnode");
	G(vp)->locked = 1;
	return (0);
}

int
model_VOP_UNLOCK(struct vnode *vp)
{
	__CPROVER_assert(G(vp)->locked, "unlock of a vnode R holds");
	G(vp)->locked = 0;
	return (0);
}

void
model_vput(struct vnode *vp)
{
	model_VOP_UNLOCK(vp);
	model_vrele(vp);
}

int
model_relookup(struct vnode *dvp, struct vnode **vpp,
    struct componentname *cnp)
{
	int src = cnp == fcnp0;
	int k = nondet_int();

	__CPROVER_assert(cnp->cn_flags & SAVESTART, "relookup with SAVESTART");
	model_vn_lock(dvp, LK_EXCLUSIVE | LK_RETRY);
	if (src && !G(fvp0)->dead && (VTODE(fvp0)->de_flag & DE_RENAME))
		k = 0;
	if (k == 0 && src && !G(fvp0)->dead && fvp0->v_usecount > 0) {
		/* the original vnode: vget */
		model_vref(fvp0);
		model_vn_lock(fvp0, LK_EXCLUSIVE);
		*vpp = fvp0;
	} else if (k == 1) {
		/* another file or directory is at the name now */
		*vpp = mkvnode(nondet_bool(), 50 + nv, 1, 0, 1);
	} else if (!src && k == 2) {
		/* RENAME, not found: EJUSTRETURN */
		*vpp = NULL;
		model_vref(dvp);
		return (0);
	} else if ((src && SRC_ENOENT) || (!src && RELOOKUP_EIO && k == 3)) {
		/* DELETE, not found (ENOENT), or an I/O error (target) */
		model_vput(dvp);
		*vpp = NULL;
		return (src ? ENOENT : EIO);
	} else {
		__CPROVER_assume(0);
	}
	model_vref(dvp);	/* SAVESTART */
	return (0);
}

int
model_doscheckpath(struct denode *source, struct denode *target)
{
	(void)source;
	model_vput(DETOV(target));
	return (nondet_bool() ? 0 : EINVAL);
}

int
model_bread(struct vnode *vp, daddr_t blkno, int size, struct buf **bpp)
{
	struct buf *bp = CBMC_NEW(struct buf);

	(void)vp;
	(void)blkno;
	__CPROVER_assert(size == pmp->pm_bpcluster, "bread of a cluster");
	bp->b_data = (caddr_t)CBMC_NEW_ARRAY(char, 512);
	*bpp = bp;
	return (nondet_bool() ? 0 : EIO);
}

void
model_brelse(struct buf *bp)
{
	free(bp->b_data, M_TEMP, 0);
	free(bp, M_TEMP, 0);
}

int
model_bwrite(struct buf *bp)
{
	model_brelse(bp);
	return (nondet_bool() ? 0 : EIO);
}

int
main(void)
{
	struct vop_rename_args a;
	struct componentname fcn, tcn;
	char fname[2], tname[2];
	struct vnode *tvp = NULL;
	int fdir = nondet_bool(), same = nondet_bool();
	int k, dir_set;

	mp = CBMC_NEW(struct mount);
	pmp = CBMC_NEW(struct msdosfsmount);
	mp->mnt_data = pmp;
	pmp->pm_mountp = mp;
	pmp->pm_bpcluster = 512;
	pmp->pm_bnshift = 9;
	pmp->pm_cnshift = 9;
	pmp->pm_firstcluster = 100;
	pmp->pm_devvp = CBMC_NEW(struct vnode);

	fdvp0 = mkvnode(1, 10, same ? 4 : 2, 0, same);
	tdvp0 = same ? fdvp0 : mkvnode(1, 20, 2, 0, 1);
	fvp0 = mkvnode(fdir, 30, 1, nondet_bool(), 0);
	if (nondet_bool()) {
		VTODE(fvp0)->de_flag = DE_RENAME;	/* another rename */
		__CPROVER_assume(fdir);
	}
	dir_set = !(VTODE(fvp0)->de_flag & DE_RENAME);
	if (nondet_bool())
		tvp = mkvnode(fdir, 40, 1, nondet_bool(), 1);

	fname[0] = nondet_char();
	fname[1] = '\0';
	tname[0] = nondet_char();
	tname[1] = '\0';
	fcn.cn_nameiop = DELETE;
	fcn.cn_flags = HASBUF | WANTPARENT | SAVESTART | ISLASTCN;
	fcn.cn_nameptr = fname;
	fcn.cn_namelen = 1;
	tcn.cn_nameiop = RENAME;
	tcn.cn_flags = HASBUF | LOCKPARENT | LOCKLEAF | NOCACHE | SAVESTART |
	    ISLASTCN;
	tcn.cn_nameptr = tname;
	tcn.cn_namelen = 1;
	fcnp0 = &fcn;
	tcnp0 = &tcn;

	a.a_fdvp = fdvp0;
	a.a_fvp = fvp0;
	a.a_fcnp = &fcn;
	a.a_tdvp = tdvp0;
	a.a_tvp = tvp;
	a.a_tcnp = &tcn;
	(void)msdosfs_rename(&a);

	/* dorenameat: the ni_startdir references */
	model_vrele(tdvp0);
	model_vrele(fdvp0);

	for (k = 0; k < NV; k++) {
		if (k >= nv)
			break;
		__CPROVER_assert(!V[k]->locked, "no vnode left locked");
		__CPROVER_assert(V[k]->v.v_usecount == V[k]->others,
		    "references balanced");
	}
	if (fdir && dir_set && !G(fvp0)->dead)
		__CPROVER_assert(!(VTODE(fvp0)->de_flag & DE_RENAME),
		    "DE_RENAME cleared when the directory rename ends");

	for (k = 0; k < NV; k++) {
		if (k >= nv)
			break;
		if (!V[k]->dead)
			free(V[k]->v.v_data, M_MSDOSFSNODE, 0);
		free(V[k], M_TEMP, 0);
	}
	free(pmp->pm_devvp, M_TEMP, 0);
	free(pmp, M_TEMP, 0);
	free(mp, M_TEMP, 0);
	return (0);
}
