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
 * rootvnode).  vref/vrele/vput/vget count references (vrele of an
 * unreferenced vnode is asserted); vget and VOP_LOOKUP are the sleeping
 * steps: at each of them the other thread may, once, chroot elsewhere,
 * dropping fd_rdir's reference on R.  An unreferenced R is recycled: from
 * then on a lookup of R's child returns F instead (the vnode came back as
 * something else), and a vnode that is recycled must never be handed a
 * new reference.
 * Properties: the walk never looks up (VOP_LOOKUP) a vnode above the
 * process root it started with (F or rootvnode when chrooted), it returns
 * -1 (no unveils), and when it finishes every reference it took has been
 * dropped (counts equal the start, except R's reference the other thread
 * dropped).
 * Not covered: unveils (unveil_lookup finds none: v_uvcount 0), mountpoint
 * crossing (VROOT), lookup errors other than none, a chroot that changes
 * the root to a different tree while the walk is below it, vget failure,
 * locking (VOP_UNLOCK is a no-op), fchroot, other root changes.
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
static int g_start_use[5];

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
	model_vrele(vp);
}

int
model_vget(struct vnode *vp, int flags)
{
	maybe_chroot();
	__CPROVER_assert(!(vp == g_vp[2] && g_recycled),
	    "vget of a recycled vnode");
	vp->v_usecount++;
	return (0);
}

int
model_unlock(struct vnode *vp)
{
	return (0);
}

int
model_lookup(struct vnode *vp, struct vnode **vpp, struct componentname *cnp)
{
	int i = idx(vp), p;

	maybe_chroot();
	if (g_chrooted)
		__CPROVER_assert(i != 1 && i != 0,
		    "unveil_find_cover: walk stays at or below the process root");
	p = g_parent[i];
	if (p == 2 && g_recycled)
		p = 1;		/* R was recycled: '..' of C1 finds F */
	*vpp = g_vp[p];
	g_v(p).v_usecount++;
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

	for (i = 0; i < 5; i++)
		g_vp[i] = CBMC_NEW(struct vnode);
	g_chrooted = nondet_int();
	rootvnode = g_vp[0];
	g_v(0).v_usecount = 1;
	g_v(1).v_usecount = 0;
	g_v(2).v_usecount = 1;
	g_v(3).v_usecount = 1;
	g_v(4).v_usecount = 1;
	fd->fd_rdir = g_chrooted ? g_vp[2] : NULL;
	p0->p_fd = fd;
	p0->p_p = pr;
	for (i = 0; i < 5; i++)
		g_start_use[i] = g_v(i).v_usecount;

	r = unveil_find_cover(g_vp[dpi], p0);

	__CPROVER_assert(r == -1, "unveil_find_cover: no unveil found");
	for (i = 0; i < 5; i++) {
		int want = g_start_use[i];

		if (i == 2 && g_chroot_done)
			want--;
		__CPROVER_assert(g_v(i).v_usecount == want,
		    "unveil_find_cover: references balanced");
	}
	return (0);
}
