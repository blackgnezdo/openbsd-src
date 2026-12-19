/*
 * dev/s1_1_125_rebuild_active: sr_rebuild_init() against volume shutdown,
 * sys/dev/softraid.c (patch 1.125).
 *
 * Property: once sr_rebuild_init() has queued sr_rebuild_start() with
 * kthread_create_deferred(), sr_discipline_shutdown() (which frees the
 * discipline unless sd_reb_active is set) cannot free the discipline
 * before the queued function and the thread it starts have run: no use
 * after free of sd, and if the thread cannot be created the flag is
 * cleared again, so that shutdown does not wait for ever.
 *
 * Interleaving: the deferred call is held back by the model of
 * kthread_create_deferred; the harness then either runs it first, or
 * runs "shutdown" first.  Shutdown is the kernel's own logic quoted from
 * sr_discipline_shutdown(): "if (sd->sd_reb_active) { sd->sd_reb_abort =
 * 1; while (sd->sd_reb_active) tsleep(...); }" followed by freeing sd
 * (sr_discipline_free: explicit_bzero + free(9)).  The wait lets the
 * queued function and the rebuild thread run (they are the real
 * sr_rebuild_start and sr_rebuild_thread, sd_rebuild is a model that
 * returns); if the flag is still set after both ran, shutdown would
 * sleep for ever, asserted.  Otherwise shutdown frees sd at once and
 * the queued function runs on it afterwards: the use after free.
 *
 * Model: sd with SR_CAP_REBUILD, state degraded, two chunks (offline,
 * online with coerced size 100), a target partition of 100 blocks of
 * type RAID; bdevvp, VOP_OPEN, VOP_IOCTL, sr_chunk_in_use, sr_meta_save,
 * sr_meta_getdevname are models; sr_error/sr_warn/sr_checksum have no
 * body.  kthread_create succeeds or fails (arbitrary).
 * Not covered: the sr_ioctl_createraid site of the patch (same flag, same
 * deferral, not run here); sr_rebuild itself; other threads of the
 * discipline; real scheduling (the order is chosen, two cases).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include "cbmc_harness.h"
#include <sys/proc.h>

/* curproc is read through cpu_info_primary, an object this target does
 * not compile: a local cpu_info stands in for it */
static struct cpu_info g_ci;
static struct proc g_p0;
#undef curcpu
#define curcpu() (&g_ci)
#include "softraid.c"

static struct vnode g_vn;
static void (*g_fn)(void *);
static void *g_arg;
static void (*g_thr)(void *);
static void *g_thr_arg;
static int g_fn_ran;

int
model_bdevvp(dev_t dev, struct vnode **vpp)
{
	*vpp = &g_vn;
	return (0);
}

int
model_vop_open(struct vnode *vp, int mode, struct ucred *cred,
    struct proc *p)
{
	return (0);
}

int
model_vop_ioctl(struct vnode *vp, u_long com, void *data, int fflag,
    struct ucred *cred, struct proc *p)
{
	struct disklabel *lp = data;

	memset(lp, 0, sizeof(*lp));
	lp->d_secsize = DEV_BSIZE;
	/* the harness passes dev = makedev(0, 0): partition 0 */
	lp->d_partitions[0].p_fstype = FS_RAID;
	lp->d_partitions[0].p_size = 100;
	return (0);
}

int
model_chunk_in_use(struct sr_softc *sc, dev_t dev)
{
	return (BIOC_SDINVALID);
}

int
model_meta_save(struct sr_discipline *sd, u_int32_t flags)
{
	return (0);
}

void
model_getdevname(struct sr_softc *sc, dev_t dev, char *buf, int size)
{
	strlcpy(buf, "sd0a", size);
}

void
model_deferred(void (*func)(void *), void *arg)
{
	g_fn = func;
	g_arg = arg;
}

int
model_kthread_create(void (*func)(void *), void *arg, struct proc **newpp,
    const char *name)
{
	if (nondet_int())
		return (ENOMEM);
	g_thr = func;
	g_thr_arg = arg;
	return (0);
}

void
model_kthread_exit(int ecode)
{
	__CPROVER_assume(0);	/* does not return */
}

void
model_set_chunk_state(struct sr_discipline *sd, int c, int s)
{
}

void
model_rebuild(struct sr_discipline *sd)
{
}

static void
run_deferred(void)
{
	g_fn_ran = 1;
	sr_rebuild_start(g_arg);
}

static void
run_thread(void)
{
	if (g_thr != NULL)
		sr_rebuild_thread(g_thr_arg);
}

int
main(void)
{
	struct sr_discipline *sd = CBMC_NEW(struct sr_discipline);
	struct sr_softc *sc = CBMC_NEW(struct sr_softc);
	struct sr_chunk *c0 = CBMC_NEW(struct sr_chunk);
	struct sr_chunk *c1 = CBMC_NEW(struct sr_chunk);
	struct sr_chunk **chunks = CBMC_NEW_ARRAY(struct sr_chunk *, 2);
	struct sr_metadata *meta = CBMC_NEW(struct sr_metadata);
	int rv;

	sd->sd_sc = sc;
	sd->sd_meta = meta;
	sd->sd_capabilities = SR_CAP_REBUILD;
	sd->sd_vol_status = BIOC_SVDEGRADED;
	sd->sd_set_chunk_state = model_set_chunk_state;
	sd->sd_rebuild = model_rebuild;
	meta->ssdi.ssd_chunk_no = 2;
	meta->ssdi.ssd_secsize = DEV_BSIZE;
	meta->ssd_data_blkno = 0;
	chunks[0] = c0;
	chunks[1] = c1;
	c0->src_meta.scm_status = BIOC_SDOFFLINE;
	c1->src_meta.scm_status = BIOC_SDONLINE;
	c1->src_meta.scmi.scm_coerced_size = 100;
	sd->sd_vol.sv_chunks = chunks;

	g_ci.ci_curproc = &g_p0;
	rv = sr_rebuild_init(sd, makedev(0, 0), 0);
	if (rv != 0)
		return (0);
	__CPROVER_assert(g_fn == sr_rebuild_start && g_arg == sd,
	    "rebuild start queued");

	if (nondet_int()) {
		/* shutdown first (sr_discipline_shutdown) */
		if (sd->sd_reb_active) {
			sd->sd_reb_abort = 1;
			run_deferred();
			run_thread();
			__CPROVER_assert(sd->sd_reb_active == 0,
			    "shutdown would wait for ever on sd_reb_active");
		}
		explicit_bzero(sd, sizeof *sd);
		free(sd, M_DEVBUF, sizeof(*sd));
		if (!g_fn_ran)
			run_deferred();		/* on freed memory */
	} else {
		run_deferred();
		run_thread();
		if (sd->sd_reb_active)
			sd->sd_reb_abort = 1;
		__CPROVER_assert(sd->sd_reb_active == 0,
		    "shutdown would wait for ever on sd_reb_active");
		explicit_bzero(sd, sizeof *sd);
		free(sd, M_DEVBUF, sizeof(*sd));
	}
	return (0);
}
