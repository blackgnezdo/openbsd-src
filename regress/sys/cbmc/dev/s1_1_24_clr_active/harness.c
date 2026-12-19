/*
 * dev/s1_1_24_clr_active: vndstrategy() against VNDIOCCLR, sys/dev/vnd.c
 * (patch 1.24).  vnd.c is included (softc and vndstrategy are private).
 *
 * Property: a vnd transfer that has passed the configuration check in
 * vndstrategy() keeps the backing vnode, the credential and the key it
 * uses across its sleep in vn_rdwr(): nothing it uses is closed, freed
 * or cleared by a VNDIOCCLR that runs meanwhile.
 *
 * The sleep is the interleaving point: vn_rdwr is replaced by a model of
 * what another process may do while the transfer sleeps, using the
 * kernel's own code: it calls vndioctl(VNDIOCCLR) for the same unit, as
 * a process with the device open on the one partition (raw access:
 * copenmask only, so the open masks do not refuse it).  After that it
 * asserts that the vnode was not closed (vn_close model), the cred was
 * not released (crfree model), and when the strategy resumes it
 * touches the key through vndencrypt (model: a read of the key
 * context, which is freed memory if CLR released it).
 *
 * Model: one configured, encrypted vnd (VNF_INITED|HAVELABEL, key from
 * malloc(9) so VNDIOCCLR's free(9) is the real one), one 512 byte read
 * or write.  suser, disk_lock, bounds_check_with_label (no change),
 * biodone, vn_close, crfree are models; vndencrypt does not run
 * blowfish.  A request whose strategy leaves through "bad" (not
 * configured) does not count and does not sleep.
 * Not covered: a second transfer or label ioctl (1.144), the
 * unencrypted path (no key to free; vnode and cred are covered), mounted
 * (block) access, locking.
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
static int g_closed, g_cred_freed, g_in_rdwr;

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

int
model_vn_close(struct vnode *vp, int flag, struct ucred *c, struct proc *p)
{
	g_closed++;
	return (0);
}

void
model_crfree(struct ucred *cr)
{
	g_cred_freed++;
}

int
model_bounds_check(struct buf *bp, struct disklabel *lp)
{
	return (0);
}

void
model_biodone(struct buf *bp)
{
}

void
model_vndencrypt(struct vnd_softc *sc, caddr_t addr, size_t size,
    daddr_t off, int encrypt)
{
	/* blowfish reads the key context */
	volatile char c = *(char *)sc->sc_keyctx;

	(void)c;
}

int
model_vn_rdwr(enum uio_rw rw, struct vnode *vp, caddr_t base, int len,
    off_t offset, enum uio_seg segflg, int ioflg, struct ucred *cred,
    size_t *aresid, struct proc *p)
{
	struct vnd_ioctl vio;
	int error;

	__CPROVER_assert(g_closed == 0 && vp == &g_vn,
	    "vnd: transfer starts on an open backing vnode");
	/* another process runs VNDIOCCLR while this one sleeps */
	if (nondet_int()) {
		error = vndioctl(makedev(0, 0), VNDIOCCLR, (caddr_t)&vio,
		    FWRITE, p);
		(void)error;
	}
	__CPROVER_assert(g_closed == 0,
	    "vnd: backing vnode not closed under a sleeping transfer");
	__CPROVER_assert(g_cred_freed == 0 && cred == &g_cred,
	    "vnd: credential not released under a sleeping transfer");
	*aresid = 0;
	return (0);
}

int
main(void)
{
	static struct disklabel dl;
	static struct buf bp;
	static struct proc p0;
	static char data[DEV_BSIZE];

	g_ci.ci_curproc = &p0;
	numvnd = 1;
	vnd_softc = &g_sc;
	g_sc.sc_flags = VNF_INITED | VNF_HAVELABEL;
	g_sc.sc_keyctx = malloc(sizeof(*g_sc.sc_keyctx), M_DEVBUF, M_WAITOK);
	g_sc.sc_vp = &g_vn;
	g_sc.sc_cred = &g_cred;
	g_sc.sc_secsize = DEV_BSIZE;
	dl.d_secsize = DEV_BSIZE;
	g_sc.sc_dk.dk_label = &dl;
	/* raw access to partition 0 */
	g_sc.sc_dk.dk_openmask = 1;
	g_sc.sc_dk.dk_copenmask = 1;

	bp.b_dev = makedev(0, 0);
	bp.b_data = data;
	bp.b_bcount = DEV_BSIZE;
	bp.b_flags = nondet_int() ? B_READ : 0;
	bp.b_blkno = 0;

	vndstrategy(&bp);
	return (0);
}
