/*
 * Harness (series1 1.202): unveil_find_cover() of sys/kern/kern_unveil.c,
 * the walk from a directory up to the process root with another thread of
 * the same process calling chroot(2) meanwhile.
 *
 * Vnodes (g_vp[], CBMC_NEW): 0 = rootvnode, 1 = F (an unrelated vnode above the
 * old root, what a recycled vnode comes back as), 2 = R (the chroot
 * directory fd_rdir), 3 = C1, 4 = C2.  Parents: C2 -> C1 -> R -> rootvnode.
 * The walk starts at dp = R, C1 or C2, either chrooted to R (fd_rdir = R,
 * holding the only reference of R) or not (fd_rdir NULL, root =
 * rootvnode).  Optionally, an unveil entry (g_uv) is installed on either R or
 * C1 so real unveil_lookup() can match a cover ancestor.
 *
 * Models:
 *   vref:    asserts R is not recycled, increments v_usecount.
 *   vrele:   asserts v_usecount > 0, decrements v_usecount.
 *   vput:    asserts vnode is locked, unlocks it, calls model_vrele.
 *   vget:    may trigger concurrent chroot; may fail (ENOENT, no ref/lock
 *            taken); otherwise asserts R is not recycled, increments
 *            v_usecount and lock count.
 *   VOP_UNLOCK: asserts vnode is locked, unlocks it.
 *   VOP_LOOKUP: may trigger concurrent chroot; asserts dvp is locked and
 *            (when chrooted) below root; may fail (EIO) either keeping dvp
 *            locked or setting PDIRUNLOCK and unlocking dvp; on success
 *            unlocks dvp and returns parent ref'ed and locked (returning F
 *            instead of R if R was recycled).
 *
 * Properties (bidirectional):
 * - The walk never looks up (VOP_LOOKUP) a vnode above the process root it
 *   started with (F or rootvnode when chrooted), and never takes a reference
 *   on a recycled vnode.
 * - Return value equals 0 iff VOP_LOOKUP returned the unveiled ancestor
 *   (g_cover_returned), and -1 otherwise (no unveil, lookup error, or vget
 *   error).
 * - On every exit path (normal stop at root, vget error, VOP_LOOKUP error
 *   with or without PDIRUNLOCK, unveil cover match), every vnode reference
 *   count matches its starting count (minus R's ref if another thread
 *   dropped fd_rdir), and every vnode lock count is 0.
 *
 * Not covered: mountpoint crossing (VROOT / mnt_vnodecovered), multiple
 * unveil entries (ps_uvvcount > 1), vp == parent self-parent case on an
 * isolated filesystem root, a chroot that changes the root to a different
 * tree while the walk is below it, fchroot, other root changes, vnode
 * recycling semantics beyond "a recycled root comes back as F", and real
 * lock-wait ordering beyond per-vnode lock balance.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include "cbmc_harness.h"
#include "kern_unveil.c"

struct vnode *rootvnode;

static struct vnode *g_vp[5];
#define g_v(i)	(*g_vp[i])
static int g_parent[5] = { 0, 0, 0, 2, 3 };	/* index of '..' */
static int g_chrooted, g_chroot_done, g_recycled;
static int g_have_unveil, g_cover_idx, g_cover_returned;
static int g_start_use[5];
static int g_locked[5];
static struct unveil g_uv;

static int
idx(struct vnode *vp)
{
	int i;

	for (i = 0; i < 5; i++)
		if (vp == g_vp[i])
			return (i);
	__CPROVER_assert(0, "vnode is one of ours");
	return (0);
}

static void
maybe_chroot(void)
{
	if (g_chrooted && !g_chroot_done && nondet_int()) {
		/* other thread: chroot elsewhere, vrele(old fd_rdir) */
		g_chroot_done = 1;
		__CPROVER_assert(g_v(2).v_usecount > 0, "chroot drops a held reference");
		if (--g_v(2).v_usecount == 0)
			g_recycled = 1;
	}
}

void
model_vref(struct vnode *vp)
{
	__CPROVER_assert(!(vp == g_vp[2] && g_recycled),
	    "vref of a recycled vnode");
	vp->v_usecount++;
}

int
model_vrele(struct vnode *vp)
{
	__CPROVER_assert(vp->v_usecount > 0, "vrele of an unreferenced vnode");
	vp->v_usecount--;
	return (0);
}

void
model_vput(struct vnode *vp)
{
	int i = idx(vp);

	__CPROVER_assert(g_locked[i] > 0, "vput of an unlocked vnode");
	g_locked[i]--;
	model_vrele(vp);
}

int
model_vget(struct vnode *vp, int flags)
{
	int i = idx(vp);

	maybe_chroot();
	if (nondet_int())
		return (ENOENT);
	__CPROVER_assert(!(vp == g_vp[2] && g_recycled),
	    "vget of a recycled vnode");
	vp->v_usecount++;
	g_locked[i]++;
	return (0);
}

int
model_unlock(struct vnode *vp)
{
	int i = idx(vp);

	__CPROVER_assert(g_locked[i] > 0, "VOP_UNLOCK of an unlocked vnode");
	g_locked[i]--;
	return (0);
}

int
model_lookup(struct vnode *vp, struct vnode **vpp, struct componentname *cnp)
{
	int i = idx(vp), p;

	maybe_chroot();
	__CPROVER_assert(g_locked[i] > 0, "VOP_LOOKUP with unlocked directory");
	if (g_chrooted)
		__CPROVER_assert(i != 1 && i != 0,
		    "unveil_find_cover: walk stays at or below the process root");
	if (nondet_int()) {
		if (nondet_int()) {
			cnp->cn_flags |= PDIRUNLOCK;
			g_locked[i]--;
		}
		*vpp = NULL;
		return (EIO);
	}
	g_locked[i]--;
	p = g_parent[i];
	if (p == 2 && g_recycled)
		p = 1;		/* R was recycled: '..' of C1 finds F */
	if (g_have_unveil && p == g_cover_idx)
		g_cover_returned = 1;
	*vpp = g_vp[p];
	g_v(p).v_usecount++;
	g_locked[p]++;
	return (0);
}

int
main(void)
{
	struct proc *p0 = CBMC_NEW(struct proc);
	struct filedesc *fd = CBMC_NEW(struct filedesc);
	struct process *pr = CBMC_NEW(struct process);
	int dpi = 2 + nondet_uint() % 3, i;
	ssize_t r;

	for (i = 0; i < 5; i++) {
		g_vp[i] = CBMC_NEW(struct vnode);
		g_locked[i] = 0;
	}
	g_chrooted = nondet_int();
	g_have_unveil = nondet_int();
	g_cover_idx = 2 + (nondet_uint() % 2);	/* R or C1 */
	rootvnode = g_vp[0];
	g_v(0).v_usecount = 1;
	g_v(1).v_usecount = 0;
	g_v(2).v_usecount = 1;
	g_v(3).v_usecount = 1;
	g_v(4).v_usecount = 1;
	if (g_have_unveil) {
		g_uv.uv_vp = g_vp[g_cover_idx];
		g_v(g_cover_idx).v_uvcount = 1;
		pr->ps_uvpaths = &g_uv;
		pr->ps_uvvcount = 1;
	}
	fd->fd_rdir = g_chrooted ? g_vp[2] : NULL;
	p0->p_fd = fd;
	p0->p_p = pr;
	for (i = 0; i < 5; i++)
		g_start_use[i] = g_v(i).v_usecount;

	r = unveil_find_cover(g_vp[dpi], p0);

	__CPROVER_assert(r == (g_cover_returned ? 0 : -1),
	    "unveil_find_cover: returns cover index iff unveiled ancestor reached");
	for (i = 0; i < 5; i++) {
		int want = g_start_use[i];

		if (i == 2 && g_chroot_done)
			want--;
		__CPROVER_assert(g_v(i).v_usecount == want,
		    "unveil_find_cover: references balanced");
		__CPROVER_assert(g_locked[i] == 0,
		    "unveil_find_cover: locks released");
	}
	return (0);
}
