/*
 * dev/s1_1_144_label_active: label ioctls against VNDIOCCLR, sys/dev/vnd.c
 * (patch 1.144, builds on 1.24's sc_active).  vnd.c is included.
 *
 * Property: DIOCRLDINFO and DIOCGPDINFO keep the vnd's configuration
 * (backing vnode, label) alive across the sleeping disk I/O of
 * readdisklabel, because a VNDIOCCLR that runs meanwhile is refused; a
 * label read failure is returned and leaves the current label alone,
 * a successful one replaces it; DIOCWDINFO/DIOCSDINFO, which sleep in
 * disk_lock, re-test VNF_HAVELABEL afterwards and never use a label a
 * CLR freed meanwhile.
 *
 * Interleaving points: readdisklabel (scenarios 0, 1) and disk_lock
 * (scenario 2) are replaced by models that may first run the real
 * vndioctl(VNDIOCCLR) for the unit (raw open of partition 0 only, so
 * the open masks do not refuse it).  disk_detach is a model that frees
 * dk_label as subr_disk.c:1474 does; vn_close records the close.
 * setdisklabel/writedisklabel models read the label they are given
 * (freed memory is a CBMC failure).
 *
 * Model: one configured vnd (INITED|HAVELABEL, no key, label from
 * malloc(9) with d_secsize 777 as a marker), readdisklabel returns 0
 * or EIO without touching the label (vndgetdisklabel's memset/fields
 * produce the new label with d_secsize 512).  suser, crfree models.
 * Not covered: label contents, DIOCSDINFO's setdisklabel logic,
 * strategy requests (1.24), true concurrency (one sleep point).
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
static int g_closed, g_detached, g_in_other, g_rd_called, g_rd_err;

static void
other_process_clr(void)
{
	struct vnd_ioctl vio;

	if (g_in_other || !nondet_int())
		return;
	g_in_other = 1;
	(void)vndioctl(makedev(0, 0), VNDIOCCLR, (caddr_t)&vio, FWRITE, &g_p0);
	g_in_other = 0;
}

int
model_suser(struct proc *p)
{
	return (0);
}

int
model_disk_lock(struct disk *dk)
{
	other_process_clr();
	return (0);
}

int
model_vn_close(struct vnode *vp, int flag, struct ucred *c, struct proc *p)
{
	g_closed++;
	return (0);
}

void
model_crfree(struct ucred *cr)
{
}

void
model_disk_detach(struct disk *dk)
{
	g_detached++;
	free(dk->dk_label, M_DEVBUF, sizeof(*dk->dk_label));
}

int
model_readdisklabel(dev_t dev, void (*strat)(struct buf *),
    struct disklabel *lp, int spoof)
{
	g_rd_called = 1;
	other_process_clr();
	__CPROVER_assert(g_closed == 0 && g_detached == 0,
	    "vnd: configuration kept under a sleeping label read");
	g_rd_err = nondet_int() ? EIO : 0;
	return (g_rd_err);
}

int
model_setdisklabel(struct disklabel *olp, struct disklabel *nlp,
    u_int64_t openmask)
{
	volatile u_int32_t c = olp->d_secsize;

	(void)c;
	return (nondet_int() ? EINVAL : 0);
}

int
model_writedisklabel(dev_t dev, void (*strat)(struct buf *),
    struct disklabel *lp)
{
	volatile u_int32_t c = lp->d_secsize;

	(void)c;
	return (nondet_int() ? EIO : 0);
}

int
main(void)
{
	static struct disklabel plabel, newlabel;
	int scen = nondet_uint() % 3;
	int error;

	g_ci.ci_curproc = &g_p0;
	numvnd = 1;
	vnd_softc = &g_sc;
	g_sc.sc_flags = VNF_INITED | VNF_HAVELABEL;
	g_sc.sc_vp = &g_vn;
	g_sc.sc_cred = &g_cred;
	g_sc.sc_secsize = 512;
	g_sc.sc_dk.dk_label = malloc(sizeof(struct disklabel), M_DEVBUF,
	    M_WAITOK);
	g_sc.sc_dk.dk_label->d_secsize = 777;
	g_sc.sc_dk.dk_openmask = 1;
	g_sc.sc_dk.dk_copenmask = 1;

	if (scen == 0) {
		error = vndioctl(makedev(0, 0), DIOCRLDINFO, NULL, FWRITE,
		    &g_p0);
		if (g_rd_called && g_detached == 0) {
			if (g_rd_err) {
				__CPROVER_assert(error == g_rd_err,
				    "vnd: label read error returned");
				__CPROVER_assert(
				    g_sc.sc_dk.dk_label->d_secsize == 777,
				    "vnd: label kept after a failed read");
			} else {
				__CPROVER_assert(error == 0 &&
				    g_sc.sc_dk.dk_label->d_secsize == 512,
				    "vnd: label replaced after a good read");
			}
		}
	} else if (scen == 1) {
		error = vndioctl(makedev(0, 0), DIOCGPDINFO,
		    (caddr_t)&plabel, FWRITE, &g_p0);
		if (g_rd_called)
			__CPROVER_assert(error == g_rd_err,
			    "vnd: spoofed label read result returned");
	} else {
		error = vndioctl(makedev(0, 0),
		    nondet_int() ? DIOCWDINFO : DIOCSDINFO,
		    (caddr_t)&newlabel, FWRITE, &g_p0);
		/* a CLR that won the lock race makes the ioctl fail */
		if (g_detached)
			__CPROVER_assert(error == ENOTTY,
			    "vnd: label write after CLR refused");
	}
	return (0);
}
