/*
 * ext2fs/rename: ext2fs_rename (sys/ufs/ext2fs/ext2fs_vnops.c) with its
 * vnode references and locks as ghost state, called as dorenameat
 * (kern/vfs_syscalls.c) and nfsrv_rename (nfs/nfs_serv.c) call
 * VOP_RENAME, and followed by what both do after it (the vrele of both
 * ni_startdir references).  See also msdosfs/rename.
 *
 * The vnodes on entry, as namei leaves them:
 *  fdvp  unlocked, 2 references (ni_dvp, and ni_startdir: SAVESTART);
 *  fvp   unlocked, 1 reference, plus 0 or 1 held by others;
 *  tdvp  locked, 2 references (ni_dvp, ni_startdir); either fdvp
 *        itself (same parent: both references counted on one vnode)
 *        or another directory;
 *  tvp   NULL; or locked with 1 reference plus 0 or 1 held by others,
 *        of the same kind (file or directory) as fvp (the callers
 *        check); or fvp itself, then locked with 2 references plus 0
 *        or 1.  dorenameat does not call VOP_RENAME with fvp == tvp;
 *        nfsrv_rename does, unless directory and name are the same.
 * fvp != tdvp (the callers check).  fvp is a file or a directory; its
 * IN_RENAME may already be set by another rename.  A directory has
 * i_e2fs_nlink >= 2.
 *
 * A vnode whose count drops to 0 may be reclaimed at once (another
 * thread recycles it): its inode is freed (ext2fs_reclaim).
 *
 * Models (replace):
 *  - vref, vrele, vput, vn_lock, VOP_UNLOCK: the count and R's lock;
 *    vn_lock without LK_RETRY may fail;
 *  - VOP_REMOVE: ext2fs_remove (real), then its vputs of vp and dvp;
 *  - vfs_relookup (kern/vfs_lookup.c): locks dvp, then VOP_LOOKUP
 *    finds: the original source vnode (vget), another vnode now at the
 *    name, or nothing: for the source (DELETE) ENOENT, for the target
 *    (RENAME) EJUSTRETURN, a return of 0 with *vpp NULL.  Any error
 *    vputs dvp and sets *vpp to NULL.  On success SAVESTART takes
 *    another reference to dvp, which stays locked, as does the leaf.
 *    A source directory with IN_RENAME set is always found again
 *    (nobody else can remove or rename it).  Knobs:
 *    SRC_ERR 1: the source's lookup may fail (the name is gone);
 *    TGT_ERR 1: the target's may (EIO, EACCES, or ENOENT when the
 *    directory was removed while ext2fs_checkpath had it unlocked);
 *  - ext2fs_checkpath: vputs the target directory once on every path,
 *    returns 0 or an error.
 * Knob HARDLINK: 0 fvp != tvp, 1 fvp == tvp, 2 either.
 * Without a body (nobody, arbitrary results, no side effects):
 * VOP_ABORTOP, VOP_ACCESS, ext2fs_update, ext2fs_dirempty,
 * ext2fs_direnter, ext2fs_dirrewrite, ext2fs_dirremove,
 * ext2fs_truncate, ufs_dirbad, vn_rdwr, cache_purge.
 *
 * Properties: no use of freed memory or NULL (pointer checks), no
 * panic, the models' asserts, and after the callers' vreles:
 *  - "no vnode left locked";
 *  - "references balanced": every vnode holds exactly the references
 *    others held before;
 *  - "IN_RENAME cleared when the directory rename ends", for a source
 *    directory whose inode was not freed and whose IN_RENAME this call
 *    set.
 * Not covered: directory contents and link counts on disk, tdvp ==
 * tvp, a lookup result that is one of the other argument vnodes, a
 * source lookup error for a directory (the "lost dir entry" panic),
 * the vnode references inside ext2fs_checkpath's walk.
 */
/* CBMC 6.8 misreads i_e2din, not the first member of a union of
 * pointers (pitfalls.md); no code here reads a union's other member */
#define union	struct
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/lock.h>
#include <machine/cpu.h>
#include "cbmc_harness.h"

/* one CPU; curproc is only passed on */
static struct cpu_info ci0;
#undef curcpu
#define curcpu()	(&ci0)

#include "ext2fs_vnops.c"

#ifndef SRC_ERR
#define SRC_ERR		1
#endif
#ifndef TGT_ERR
#define TGT_ERR		1
#endif
#ifndef HARDLINK
#define HARDLINK	2
#endif

/* a vnode with its ghost state */
struct gv {
	struct vnode v;
	int locked;	/* R holds its lock */
	int others;	/* references held by others */
	int dead;	/* its inode was freed */
};
/* an inode with its dinode */
struct gi {
	struct inode i;
	struct ext2fs_dinode d;
};
#define G(vp)	((struct gv *)(vp))
#define NV	6
static struct gv *V[NV];
static int nv;

static struct mount *mp;
static struct vnode *fvp0, *fdvp0, *tdvp0;
static struct componentname *fcnp0, *tcnp0;

static struct vnode *
mkvnode(int dir, int refs, int others, int locked)
{
	struct gv *g = CBMC_NEW(struct gv);
	struct gi *gi = CBMC_NEW(struct gi);

	__CPROVER_assert(nv < NV, "vnode table");
	g->v.v_mount = mp;
	g->v.v_type = dir ? VDIR : VREG;
	g->v.v_data = &gi->i;
	g->v.v_usecount = refs + others;
	g->others = others;
	g->locked = locked;
	g->dead = 0;
	gi->i.i_vnode = &g->v;
	gi->i.i_e2din = &gi->d;
	gi->i.i_number = 10 + nv;
	gi->i.i_dev = 0;
	gi->i.i_flag = 0;
	gi->d.e2di_mode = (dir ? IFDIR : IFREG) | (nondet_int() & 07777);
	gi->d.e2di_nlink = nondet_int();
	__CPROVER_assume(gi->d.e2di_nlink >= (dir ? 2 : 1));
	gi->d.e2di_flags = nondet_int();
	V[nv++] = g;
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
		/* recycled: ext2fs_reclaim frees the inode */
		free(vp->v_data, M_TEMP, 0);
		vp->v_data = NULL;
		G(vp)->dead = 1;
	}
	return (0);
}

int
model_vn_lock(struct vnode *vp, int flags)
{
	__CPROVER_assert(!G(vp)->locked, "vn_lock of a vnode R holds");
	__CPROVER_assert(vp->v_usecount > 0, "vn_lock of a referenced vnode");
	if (!(flags & LK_RETRY) && nondet_bool())
		return (ENOENT);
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
model_VOP_REMOVE(struct vnode *dvp, struct vnode *vp,
    struct componentname *cnp)
{
	struct vop_remove_args a;
	int error;

	__CPROVER_assert(vp != NULL, "VOP_REMOVE of a vnode");
	__CPROVER_assume(vp != NULL);
	__CPROVER_assert(G(dvp)->locked && G(vp)->locked,
	    "VOP_REMOVE with both vnodes locked");
	a.a_dvp = dvp;
	a.a_vp = vp;
	a.a_cnp = cnp;
	error = ext2fs_remove(&a);
	if (dvp == vp)
		model_vrele(vp);
	else
		model_vput(vp);
	model_vput(dvp);
	return (error);
}

int
model_relookup(struct vnode *dvp, struct vnode **vpp,
    struct componentname *cnp)
{
	int src = cnp == fcnp0;
	int k = nondet_int();

	__CPROVER_assert(cnp->cn_flags & SAVESTART, "relookup with SAVESTART");
	model_vn_lock(dvp, LK_EXCLUSIVE | LK_RETRY);
	if (src && !G(fvp0)->dead && (VTOI(fvp0)->i_flag & IN_RENAME))
		k = 0;
	if (k == 0 && src && !G(fvp0)->dead) {
		/* the original vnode: vget, which may revive count 0 */
		fvp0->v_usecount++;
		model_vn_lock(fvp0, LK_EXCLUSIVE | LK_RETRY);
		*vpp = fvp0;
	} else if (k == 1) {
		/* another file or directory is at the name now */
		*vpp = mkvnode(nondet_bool(), 1, 0, 1);
	} else if (!src && k == 2) {
		/* RENAME, not found: EJUSTRETURN */
		*vpp = NULL;
	} else if (k == 3 && (src ? SRC_ERR : TGT_ERR)) {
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
model_checkpath(struct inode *source, struct inode *target,
    struct ucred *cred)
{
	(void)source;
	(void)cred;
	model_vput(ITOV(target));
	return (nondet_bool() ? 0 : EINVAL);
}

int
main(void)
{
	struct vop_rename_args a;
	struct componentname fcn, tcn;
	struct ucred cr;
	char fname[2], tname[2];
	struct vnode *tvp = NULL;
	int fdir = nondet_bool(), same = nondet_bool();
	int hard = HARDLINK == 2 ? nondet_bool() : HARDLINK;
	int k, dir_set;

	mp = CBMC_NEW(struct mount);

	fdvp0 = mkvnode(1, same ? 4 : 2, 0, same);
	tdvp0 = same ? fdvp0 : mkvnode(1, 2, 0, 1);
	fvp0 = mkvnode(fdir, hard ? 2 : 1, nondet_bool(), hard);
	if (nondet_bool()) {
		VTOI(fvp0)->i_flag = IN_RENAME;	/* another rename */
		__CPROVER_assume(fdir);
	}
	dir_set = !(VTOI(fvp0)->i_flag & IN_RENAME);
	if (hard)
		tvp = fvp0;
	else if (nondet_bool())
		tvp = mkvnode(fdir, 1, nondet_bool(), 1);

	fname[0] = nondet_char();
	fname[1] = '\0';
	tname[0] = nondet_char();
	tname[1] = '\0';
	cr.cr_uid = nondet_uint();
	fcn.cn_nameiop = DELETE;
	fcn.cn_flags = HASBUF | WANTPARENT | SAVESTART | ISLASTCN;
	fcn.cn_nameptr = fname;
	fcn.cn_namelen = 1;
	fcn.cn_cred = &cr;
	tcn.cn_nameiop = RENAME;
	tcn.cn_flags = HASBUF | LOCKPARENT | LOCKLEAF | NOCACHE | SAVESTART |
	    ISLASTCN;
	tcn.cn_nameptr = tname;
	tcn.cn_namelen = 1;
	tcn.cn_cred = &cr;
	fcnp0 = &fcn;
	tcnp0 = &tcn;

	a.a_fdvp = fdvp0;
	a.a_fvp = fvp0;
	a.a_fcnp = &fcn;
	a.a_tdvp = tdvp0;
	a.a_tvp = tvp;
	a.a_tcnp = &tcn;
	(void)ext2fs_rename(&a);

	/* the callers: the ni_startdir references */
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
		__CPROVER_assert(!(VTOI(fvp0)->i_flag & IN_RENAME),
		    "IN_RENAME cleared when the directory rename ends");

	for (k = 0; k < NV; k++) {
		if (k >= nv)
			break;
		if (!V[k]->dead)
			free(V[k]->v.v_data, M_TEMP, 0);
		free(V[k], M_TEMP, 0);
	}
	free(mp, M_TEMP, 0);
	return (0);
}
