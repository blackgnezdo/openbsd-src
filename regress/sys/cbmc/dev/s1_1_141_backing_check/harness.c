/*
 * dev/s1_1_141_backing_check: VNDIOCSET of vndioctl() in sys/dev/vnd.c
 * (patch 1.141) refuses a backing vnode that is a vnd block device and
 * accepts every other one.
 *
 * vnd.c is included.  Unit 0 of one vnd, valid geometry, no key.  The
 * rest of the ioctl is modelled so that the only things that decide the
 * result are the backing vnode and the check: suser, copyinstr, vn_open
 * (hands over a vnode of type VREG, VBLK or VCHR), VOP_GETATTR (arbitrary
 * va_fsid: the pre-patch check compared its major with the ioctl
 * device's), vndsetcred and disk_lock succeed.  VOP_BMAP for a VREG file
 * returns EOPNOTSUPP, a hard error (EIO), or 0 with the vnode the file
 * lives on: the file itself, NULL, or another vnode of arbitrary type
 * and device number (an MFS-style synthetic major above nblkdev
 * included).  A VBLK handed over by vn_open has a major below nblkdev
 * (vn_open of a device node fails otherwise).  bdevsw_lookup is a model
 * that asserts major < nblkdev and returns an entry whose d_strategy is
 * vndstrategy or not, as fixed before the call.
 *
 * Property: with the vnode the file's data lives on (the bmap vnode for
 * a regular file, the vnode itself otherwise) a block device whose
 * strategy routine is vndstrategy, the ioctl returns EINVAL, leaves the
 * vnd unconfigured and closes the vnode; a hard VOP_BMAP error is
 * returned and the vnd stays unconfigured; in every other case the ioctl
 * succeeds (no false EINVAL) and the vnd is configured on the vnode.
 * No bdevsw lookup is made with a major number outside the table.
 *
 * Not covered: character device backing (VCHR is accepted, see
 * dev/s1_1_141_vchr_gap), filesystems whose VOP_BMAP returns the file
 * itself (nfs: modelled as the "file itself" answer, which is a VREG
 * vnode and so passes), vndbdevsize's d_ioctl (NULL here), the other
 * failure exits of VNDIOCSET, locking, concurrent VNDIOCSET.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/namei.h>
#include "cbmc_harness.h"
#include "vnd.c"

int nblkdev;
/*
 * v_rdev is v_un.vu_specinfo->si_rdev.  CBMC reads that wrongly through
 * a pointer that may refer to either of two vnodes (README, "Known
 * limits": a pointer to a union; also with both in one array).  The
 * harness therefore makes v_rdev a plain field of the vnode (v_numoutput,
 * which vnd.c does not use; inc/sys/specdev.h, found before the kernel's) and sets it there; v_type is unaffected.
 */
static struct vnode g_vn, g_bvn;
static struct bdevsw g_bsw;
static int g_vnd_major;		/* the lookup answers "vnd" */
static int g_bmap_err;
static struct vnode *g_bmap_vp;
static int g_closed, g_lookups;

int
model_suser(struct proc *p)
{
	return (0);
}

int
model_copyinstr(const void *uaddr, void *kaddr, size_t len, size_t *done)
{
	return (0);
}

int
model_vn_open(struct nameidata *ndp, int fmode, int cmode)
{
	ndp->ni_vp = &g_vn;
	return (0);
}

int
model_getattr(struct vnode *vp, struct vattr *va, struct ucred *c,
    struct proc *p)
{
	memset(va, 0, sizeof(*va));
	va->va_fsid = nondet_uint();
	va->va_size = nondet_uint();
	return (0);
}

int
model_bmap(struct vnode *vp, daddr_t bn, struct vnode **vpp, daddr_t *bnp,
    int *runp)
{
	__CPROVER_assert(vp == &g_vn, "bmap: called on the backing vnode");
	__CPROVER_assert(vpp != NULL, "bmap: vpp given");
	if (g_bmap_err == 0)
		*vpp = g_bmap_vp;
	return (g_bmap_err);
}

int
model_setcred(struct proc *p, struct vnode *vp, struct vnd_ioctl *vio,
    struct ucred **cred)
{
	*cred = NULL;
	return (0);
}

int
model_disk_lock(struct disk *dk)
{
	return (0);
}

int
model_vn_close(struct vnode *vp, int flag, struct ucred *c, struct proc *p)
{
	g_closed++;
	return (0);
}

struct bdevsw *
model_bdevsw_lookup(dev_t dev)
{
	g_lookups++;
	__CPROVER_assert((u_int)major(dev) < (u_int)nblkdev,
	    "vnd: no bdevsw lookup outside the table");
	g_bsw.d_strategy = g_vnd_major ? vndstrategy : NULL;
	return (&g_bsw);
}

int
main(void)
{
	static struct vnd_softc sc;
	static struct vnd_ioctl vio;
	static struct proc p;
	struct vnode *eff;
	int error, isvnd = 0, hard = 0, t;

	nblkdev = 1 + (int)(nondet_uint() % 4);
	numvnd = 1;
	vnd_softc = &sc;
	p.p_ucred = NULL;
	vio.vnd_secsize = DEV_BSIZE;
	vio.vnd_ntracks = 1;
	vio.vnd_nsectors = 1;
	vio.vnd_keylen = 0;

	t = nondet_int() % 3;
	g_vn.v_type = t == 0 ? VREG : t == 1 ? VBLK : VCHR;
	g_vn.v_rdev = makedev(nondet_uint() % nblkdev, nondet_uint() & 0xff);
	g_bvn.v_type = nondet_int() & 1 ? VBLK : VREG;
	if (nondet_int() & 1)
		g_bvn.v_type = VCHR;
	g_bvn.v_rdev = makedev(nondet_uint() & 0xff, nondet_uint() & 0xff);
	g_vnd_major = nondet_int() & 1;

	t = nondet_int() % 3;
	g_bmap_err = t == 0 ? EOPNOTSUPP : t == 1 ? EIO : 0;
	t = nondet_int() % 3;
	g_bmap_vp = t == 0 ? NULL : t == 1 ? &g_vn : &g_bvn;

	error = vndioctl(makedev(0, 0), VNDIOCSET, (caddr_t)&vio, 0, &p);

	/* The vnode the file's data lives on, from the model's answers. */
	eff = NULL;
	if (g_vn.v_type != VREG)
		eff = &g_vn;
	else if (g_bmap_err == 0)
		eff = g_bmap_vp;
	if (g_vn.v_type == VREG && g_bmap_err == EIO)
		hard = 1;
	if (eff != NULL && eff->v_type == VBLK &&
	    (u_int)major(eff->v_rdev) < (u_int)nblkdev && g_vnd_major)
		isvnd = 1;

	if (hard) {
		__CPROVER_assert(error == EIO &&
		    (sc.sc_flags & VNF_INITED) == 0 && g_closed == 1,
		    "vnd: a VOP_BMAP error is returned, vnd stays unconfigured");
	} else if (isvnd) {
		__CPROVER_assert(error == EINVAL &&
		    (sc.sc_flags & VNF_INITED) == 0 && g_closed == 1,
		    "vnd: a vnd as backing device gives EINVAL, unconfigured");
	} else {
		__CPROVER_assert(error == 0 &&
		    (sc.sc_flags & VNF_INITED) != 0 && g_closed == 0 &&
		    sc.sc_vp == &g_vn,
		    "vnd: any other backing vnode is accepted");
	}
	return (0);
}
