/*
 * dev/s1_1_143_get_retain: VNDIOCGET against VNDIOCCLR, sys/dev/vnd.c
 * (patch 1.143).  vnd.c is included (softc, vndioctl, vndclear).
 *
 * Property: VNDIOCGET holds a reference on the backing vnode, and has
 * copied the configuration's file name, before VOP_GETATTR can sleep, so
 * a VNDIOCCLR that runs during the sleep (it closes the vnode and
 * clears the name) neither leaves GETATTR on an unreferenced vnode nor
 * makes the reply carry an empty name; and vndclear() clears VNF_INITED
 * before vn_close() can sleep, so no new GET starts on a vnode that is
 * being closed.
 *
 * Interleaving point: VOP_GETATTR is replaced by a model of the sleep:
 * it asserts the vnode is referenced, optionally runs the real
 * vndioctl(VNDIOCCLR) for the unit (no transfer active, no opens), and
 * asserts again that the vnode is referenced when it resumes.  vn_close
 * model: consumes the configuration's reference (the vnode had one from
 * VNDIOCSET), asserts VNF_INITED is clear on entry.  vref/vrele count.
 * Model: one configured vnd (INITED|HAVELABEL), file name "abc", no key;
 * suser, disk_lock, crfree models.
 * Not covered: a GET that starts after CLR finished (flag test only),
 * VOP_GETATTR failing, the real vnode code, other ioctls racing CLR,
 * true concurrency (one sleep point).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/errno.h>
#include "cbmc_harness.h"
#include <sys/proc.h>

static struct cpu_info g_ci;
#undef curcpu
#define curcpu() (&g_ci)
#include "vnd.c"

static struct vnd_softc g_sc;
static struct vnode g_vn;
static struct ucred g_cred;
static struct proc g_p0;

int
model_suser(struct proc *p)
{
	return (0);
}

int
model_disk_lock(struct disk *dk)
{
	return (0);
}

void
model_vref(struct vnode *vp)
{
	vp->v_usecount++;
}

int
model_vrele(struct vnode *vp)
{
	__CPROVER_assert(vp->v_usecount > 0, "vnd: vrele of unreferenced vnode");
	vp->v_usecount--;
	return (0);
}

int
model_vn_close(struct vnode *vp, int flag, struct ucred *c, struct proc *p)
{
	__CPROVER_assert((g_sc.sc_flags & VNF_INITED) == 0,
	    "vnd: VNF_INITED cleared before vn_close can sleep");
	__CPROVER_assert(vp->v_usecount > 0, "vnd: close of unreferenced vnode");
	vp->v_usecount--;
	return (0);
}

void
model_crfree(struct ucred *cr)
{
}

int
model_getattr(struct vnode *vp, struct vattr *va, struct ucred *c,
    struct proc *p)
{
	struct vnd_ioctl vio;

	__CPROVER_assert(vp->v_usecount > 0,
	    "vnd: VOP_GETATTR on a vnode nobody references");
	if (nondet_int())
		(void)vndioctl(makedev(0, 0), VNDIOCCLR, (caddr_t)&vio,
		    FWRITE, &g_p0);
	__CPROVER_assert(vp->v_usecount > 0,
	    "vnd: vnode still referenced after the sleep in VOP_GETATTR");
	memset(va, 0, sizeof(*va));
	va->va_fsid = nondet_uint();
	va->va_fileid = nondet_uint();
	return (0);
}

int
main(void)
{
	static struct vnd_user vnu;
	int error;

	g_ci.ci_curproc = &g_p0;
	g_p0.p_ucred = &g_cred;
	numvnd = 1;
	vnd_softc = &g_sc;
	g_sc.sc_flags = VNF_INITED | VNF_HAVELABEL;
	g_sc.sc_vp = &g_vn;
	g_sc.sc_cred = &g_cred;
	g_vn.v_usecount = 1;		/* the configuration's reference */
	strlcpy(g_sc.sc_file, "abc", sizeof(g_sc.sc_file));
	vnu.vnu_unit = 0;

	error = vndioctl(makedev(0, 0), VNDIOCGET, (caddr_t)&vnu, 0, &g_p0);

	if (error == 0)
		__CPROVER_assert(vnu.vnu_file[0] == 'a' &&
		    vnu.vnu_file[1] == 'b' && vnu.vnu_file[2] == 'c' &&
		    vnu.vnu_file[3] == '\0',
		    "vnd: GET reply carries the configuration's file name");
	return (0);
}
