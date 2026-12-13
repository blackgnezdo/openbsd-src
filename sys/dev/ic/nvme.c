/*	$OpenBSD: nvme.c,v 1.132 2026/11/06 05:18:53 jmatthew Exp $ */

/*
 * Copyright (c) 2014 David Gwynne <dlg@openbsd.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include "bio.h"

#include <sys/param.h>
#include <sys/mpstorage.h>
#if defined(NVME_MP_ENABLED) || defined(UPC)
#include <sys/bus_dma.h>
#endif
#include <sys/ioctl.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/kernel.h>
#include <sys/time.h>
#include <sys/malloc.h>
#include <sys/device.h>
#include <sys/queue.h>
#include <sys/mutex.h>
#include <sys/pool.h>
#include <sys/disk.h>

#include <sys/atomic.h>
#include <machine/bus.h>

#if defined(NVME_MP_ENABLED) && defined(__HAVE_MPSTORAGE_CPU_TOPOLOGY)
#include <machine/cpu.h>
#endif

#include <scsi/scsi_all.h>
#include <scsi/scsi_disk.h>
#include <scsi/scsiconf.h>
#include <scsi/sdvar.h>

#include <dev/biovar.h>
#include <dev/ic/nvmereg.h>
#include <dev/ic/nvmevar.h>
#include <dev/ic/nvmeio.h>

struct cfdriver nvme_cd = {
	NULL,
	"nvme",
	DV_DULL
};

int	nvme_ready(struct nvme_softc *, u_int32_t);
int	nvme_enable(struct nvme_softc *);
int	nvme_disable(struct nvme_softc *);
int	nvme_shutdown(struct nvme_softc *);
int	nvme_resume(struct nvme_softc *);
#ifdef NVME_MP_ENABLED
int	nvme_intr_start(struct nvme_softc *);
void	nvme_intr_mask(struct nvme_softc *, int);
int	nvme_intr_stop(struct nvme_softc *);
int	nvme_intr_enter(struct nvme_softc *, u_int, int);
void	nvme_intr_leave(struct nvme_softc *, u_int, int);
int	nvme_submit_enter(struct nvme_softc *, u_int);
void	nvme_submit_leave(struct nvme_softc *, u_int);
void	nvme_dispatch_block(struct nvme_softc *);
void	nvme_dispatch_pause(struct nvme_softc *);
void	nvme_dispatch_resume(struct nvme_softc *);
void	nvme_mpsafe_fail(struct nvme_softc *);
int	nvme_mpsafe_shutdown(struct nvme_softc *);
int	nvme_mpsafe_resume(struct nvme_softc *);
int	nvme_lifecycle_enter(struct nvme_softc *);
void	nvme_lifecycle_leave(struct nvme_softc *);
void	nvme_mpsafe_free(struct nvme_softc *);
int	nvme_mpsafe_drain(struct nvme_softc *);
void	nvme_mpsafe_quiesce(struct nvme_softc *);
void	nvme_watchdog(void *);
void	nvme_watchdog_start(struct nvme_softc *);
u_int32_t nvme_aer_options(struct nvme_softc *);
void	nvme_aer_schedule(struct nvme_softc *);
void	nvme_aer_done(struct nvme_softc *, struct nvme_ccb *);
void	nvme_aer_task(void *);
void	nvme_aer_stop(struct nvme_softc *);
void	nvme_aer_cancel(struct nvme_softc *);
void	nvme_aer_namespace_stop(struct nvme_softc *);
void	nvme_recovery_pause(struct nvme_softc *, u_int *);
void	nvme_bufq_drain(void *);
void	nvme_bufq_thaw(void *);
void	nvme_recovery_task(void *);
void	nvme_recovery_request(struct nvme_softc *, u_int);
void	nvme_recover(struct nvme_softc *, struct nvme_ccb *, u_int);
void	nvme_retire(struct nvme_softc *);
void	nvme_retire_commands(struct nvme_softc *, int);
void	nvme_replay_reads(struct nvme_softc *);
struct nvme_ccb *nvme_expired(struct nvme_softc *, u_int *);
int	nvme_ccb_active(struct nvme_ccb *);
void	nvme_ccb_shard(struct nvme_softc *);
static void *nvme_lane_get(void *);
static void nvme_lane_put(void *, void *);
static struct scsi_xfer *nvme_lane_xs(void *, void *);
static struct scsi_iopool *nvme_lane_pool(void *, u_int);
static u_int nvme_lane_select(void *);
int	nvme_recovery_cmd(struct nvme_softc *, struct nvme_sqe *);
int	nvme_recovery_q_create(struct nvme_softc *, struct nvme_queue *);
int	nvme_control_enter(struct nvme_softc *);
void	nvme_control_leave(struct nvme_softc *);
int	nvme_admin_wait(struct nvme_softc *, struct nvme_ccb *,
	    void (*)(struct nvme_softc *, struct nvme_ccb *, void *), u_int32_t);
int	nvme_emergency_alloc(struct nvme_softc *);
int	nvme_queue_negotiate(struct nvme_softc *, int);
int	nvme_ioq_configure(struct nvme_softc *, u_int64_t);
int	nvme_ioq_alloc(struct nvme_softc *);
int	nvme_ioq_create(struct nvme_softc *, int);
int	nvme_ioq_reset(struct nvme_softc *);
int	nvme_ioq_delete(struct nvme_softc *);
int	nvme_ioq_complete(struct nvme_softc *);
void	nvme_ioq_free(struct nvme_softc *);
struct nvme_queue *nvme_ioq_select(struct nvme_softc *);
int	nvme_emergency_cmd(struct nvme_softc *, const struct nvme_sqe *);
int	nvme_emergency_shutdown(struct nvme_softc *);
int	nvme_scsi_dump(struct scsi_link *, uint64_t, caddr_t, size_t, u_int32_t);
#endif

void	nvme_dumpregs(struct nvme_softc *);
int	nvme_identify(struct nvme_softc *, u_int);
void	nvme_fill_identify(struct nvme_softc *, struct nvme_ccb *, void *);

#ifndef SMALL_KERNEL
void	nvme_refresh_sensors(void *);
#endif

int	nvme_ccbs_alloc(struct nvme_softc *, u_int);
void	nvme_ccbs_free(struct nvme_softc *, u_int);

void *	nvme_ccb_get(void *);
void	nvme_ccb_put(void *, void *);
#ifdef NVME_MP_ENABLED
static struct scsi_xfer *nvme_ccb_xs(void *, void *);
#endif

int	nvme_poll(struct nvme_softc *, struct nvme_queue *, struct nvme_ccb *,
	    void (*)(struct nvme_softc *, struct nvme_ccb *, void *), u_int32_t);
void	nvme_poll_fill(struct nvme_softc *, struct nvme_ccb *, void *);
void	nvme_poll_done(struct nvme_softc *, struct nvme_ccb *);
void	nvme_sqe_fill(struct nvme_softc *, struct nvme_ccb *, void *);
void	nvme_empty_done(struct nvme_softc *, struct nvme_ccb *);

struct nvme_queue *
	nvme_q_alloc(struct nvme_softc *, u_int16_t, u_int, u_int);
int	nvme_q_create(struct nvme_softc *, struct nvme_queue *);
int	nvme_q_reset(struct nvme_softc *, struct nvme_queue *);
int	nvme_q_delete(struct nvme_softc *, struct nvme_queue *);
void	nvme_q_submit(struct nvme_softc *,
	    struct nvme_queue *, struct nvme_ccb *,
	    void (*)(struct nvme_softc *, struct nvme_ccb *, void *));
int	nvme_q_complete(struct nvme_softc *, struct nvme_queue *);
void	nvme_q_free(struct nvme_softc *, struct nvme_queue *);

void	nvme_scsi_cmd(struct scsi_xfer *);
void	nvme_minphys(struct buf *, struct scsi_link *);
int	nvme_scsi_probe(struct scsi_link *);
void	nvme_scsi_free(struct scsi_link *);
uint64_t nvme_scsi_size(const struct nvm_identify_namespace *);
int	nvme_scsi_ioctl(struct scsi_link *, u_long, caddr_t, int);
int	nvme_passthrough_cmd(struct nvme_softc *, struct nvme_pt_cmd *,
	int, int);

#ifdef HIBERNATE
#include <uvm/uvm_extern.h>
#include <sys/hibernate.h>
#include <sys/disklabel.h>

int	nvme_hibernate_io(dev_t, daddr_t, vaddr_t, size_t, int, void *);
#endif

#if NBIO > 0
void	nvme_bio_status(struct bio_status *, const char *, ...);

const char *nvme_bioctl_sdname(const struct nvme_softc *, int);

int	nvme_bioctl(struct device *, u_long, caddr_t);
int	nvme_bioctl_inq(struct nvme_softc *, struct bioc_inq *);
int	nvme_bioctl_vol(struct nvme_softc *, struct bioc_vol *);
int	nvme_bioctl_disk(struct nvme_softc *, struct bioc_disk *);
#endif	/* NBIO > 0 */

const struct scsi_adapter nvme_switch = {
	nvme_scsi_cmd, nvme_minphys, nvme_scsi_probe, nvme_scsi_free,
	nvme_scsi_ioctl
};

void	nvme_scsi_io(struct scsi_xfer *, int);
void	nvme_scsi_io_fill(struct nvme_softc *, struct nvme_ccb *, void *);
void	nvme_scsi_io_done(struct nvme_softc *, struct nvme_ccb *);

void	nvme_scsi_sync(struct scsi_xfer *);
void	nvme_scsi_sync_fill(struct nvme_softc *, struct nvme_ccb *, void *);
void	nvme_scsi_sync_done(struct nvme_softc *, struct nvme_ccb *);

void	nvme_scsi_inq(struct scsi_xfer *);
void	nvme_scsi_inquiry(struct scsi_xfer *);
void	nvme_scsi_capacity16(struct scsi_xfer *);
void	nvme_scsi_capacity(struct scsi_xfer *);

uint32_t	nvme_op_sq_enter(struct nvme_softc *,
		    struct nvme_queue *, struct nvme_ccb *);
void		nvme_op_sq_leave(struct nvme_softc *,
		    struct nvme_queue *, struct nvme_ccb *);
uint32_t	nvme_op_sq_enter_locked(struct nvme_softc *,
		    struct nvme_queue *, struct nvme_ccb *);
void		nvme_op_sq_leave_locked(struct nvme_softc *,
		    struct nvme_queue *, struct nvme_ccb *);

void		nvme_op_cq_done(struct nvme_softc *,
		    struct nvme_queue *, struct nvme_ccb *);

static const struct nvme_ops nvme_ops = {
	.op_sq_enter		= nvme_op_sq_enter,
	.op_sq_leave		= nvme_op_sq_leave,
	.op_sq_enter_locked	= nvme_op_sq_enter_locked,
	.op_sq_leave_locked	= nvme_op_sq_leave_locked,

	.op_cq_done		= nvme_op_cq_done,
};

#define NVME_TIMO_QOP			5000	/* ms to create/delete queue */
#define NVME_TIMO_PT			5000	/* ms to complete passthrough */
#define NVME_TIMO_IDENT			10000	/* ms to probe/identify */
#define NVME_TIMO_LOG_PAGE		5000	/* ms to read log pages */
#define NVME_TIMO_DELAYNS		10 /* microseconds per poll iteration */
#ifdef NVME_MP_ENABLED
#define NVME_RECOVERY_ATTEMPTS		3
#define NVME_RECOVER_FAULT		0x01
#define NVME_RECOVER_TIMEOUT		0x02
#define NVME_EMERG_FUA			(1U << 14)
#endif

/*
 * Some controllers, at least Apple NVMe, always require split
 * transfers, so don't use bus_space_{read,write}_8() on LP64.
 */
u_int64_t
nvme_read8(struct nvme_softc *sc, bus_size_t r)
{
	u_int64_t v;

	v = (u_int64_t)nvme_read4(sc, r) |
	    (u_int64_t)nvme_read4(sc, r + 4) << 32;

	return (v);
}

void
nvme_write8(struct nvme_softc *sc, bus_size_t r, u_int64_t v)
{
	nvme_write4(sc, r, v);
	nvme_write4(sc, r + 4, v >> 32);
}

void
nvme_dumpregs(struct nvme_softc *sc)
{
	u_int64_t r8;
	u_int32_t r4;

	r8 = nvme_read8(sc, NVME_CAP);
	printf("%s: cap  0x%016llx\n", DEVNAME(sc), nvme_read8(sc, NVME_CAP));
	printf("%s:  mpsmax %u (%u)\n", DEVNAME(sc),
	    (u_int)NVME_CAP_MPSMAX(r8), (1 << NVME_CAP_MPSMAX(r8)));
	printf("%s:  mpsmin %u (%u)\n", DEVNAME(sc),
	    (u_int)NVME_CAP_MPSMIN(r8), (1 << NVME_CAP_MPSMIN(r8)));
	printf("%s:  css %llu\n", DEVNAME(sc), NVME_CAP_CSS(r8));
	printf("%s:  nssrs %llu\n", DEVNAME(sc), NVME_CAP_NSSRS(r8));
	printf("%s:  dstrd %u\n", DEVNAME(sc), NVME_CAP_DSTRD(r8));
	printf("%s:  to %llu msec\n", DEVNAME(sc), NVME_CAP_TO(r8));
	printf("%s:  ams %llu\n", DEVNAME(sc), NVME_CAP_AMS(r8));
	printf("%s:  cqr %llu\n", DEVNAME(sc), NVME_CAP_CQR(r8));
	printf("%s:  mqes %llu\n", DEVNAME(sc), NVME_CAP_MQES(r8));

	printf("%s: vs   0x%04x\n", DEVNAME(sc), nvme_read4(sc, NVME_VS));

	r4 = nvme_read4(sc, NVME_CC);
	printf("%s: cc   0x%04x\n", DEVNAME(sc), r4);
	printf("%s:  iocqes %u\n", DEVNAME(sc), NVME_CC_IOCQES_R(r4));
	printf("%s:  iosqes %u\n", DEVNAME(sc), NVME_CC_IOSQES_R(r4));
	printf("%s:  shn %u\n", DEVNAME(sc), NVME_CC_SHN_R(r4));
	printf("%s:  ams %u\n", DEVNAME(sc), NVME_CC_AMS_R(r4));
	printf("%s:  mps %u\n", DEVNAME(sc), NVME_CC_MPS_R(r4));
	printf("%s:  css %u\n", DEVNAME(sc), NVME_CC_CSS_R(r4));
	printf("%s:  en %u\n", DEVNAME(sc), ISSET(r4, NVME_CC_EN));

	printf("%s: csts 0x%08x\n", DEVNAME(sc), nvme_read4(sc, NVME_CSTS));
	printf("%s: aqa  0x%08x\n", DEVNAME(sc), nvme_read4(sc, NVME_AQA));
	printf("%s: asq  0x%016llx\n", DEVNAME(sc), nvme_read8(sc, NVME_ASQ));
	printf("%s: acq  0x%016llx\n", DEVNAME(sc), nvme_read8(sc, NVME_ACQ));
}

int
nvme_ready(struct nvme_softc *sc, u_int32_t rdy)
{
	u_int i = 0;
	u_int32_t csts;

	for (;;) {
		csts = nvme_read4(sc, NVME_CSTS);
		/*
		 * An absent register confirms neither RDY=1 nor stopped DMA.
		 */
		if (csts == 0xffffffff)
			return (1);
		if ((csts & NVME_CSTS_RDY) == rdy)
			break;
		if (i > sc->sc_rdy_to)
			return (1);

#ifdef NVME_MP_ENABLED
		if (sc->sc_mpsafe)
			nvme_recovery_pause(sc, &i);
		else
#endif
		{
			delay(1000);
			i++;
		}
		nvme_barrier(sc, NVME_CSTS, 4, BUS_SPACE_BARRIER_READ);
	}

	return (0);
}

int
nvme_enable(struct nvme_softc *sc)
{
	u_int32_t cc;

	cc = nvme_read4(sc, NVME_CC);
	if (ISSET(cc, NVME_CC_EN))
		return (nvme_ready(sc, NVME_CSTS_RDY));

	if (sc->sc_ops->op_enable != NULL)
		sc->sc_ops->op_enable(sc);

	nvme_write4(sc, NVME_AQA, NVME_AQA_ACQS(sc->sc_admin_q->q_entries) |
	    NVME_AQA_ASQS(sc->sc_admin_q->q_entries));
	nvme_barrier(sc, 0, sc->sc_ios, BUS_SPACE_BARRIER_WRITE);

	nvme_write8(sc, NVME_ASQ, NVME_DMA_DVA(sc->sc_admin_q->q_sq_dmamem));
	nvme_barrier(sc, 0, sc->sc_ios, BUS_SPACE_BARRIER_WRITE);
	nvme_write8(sc, NVME_ACQ, NVME_DMA_DVA(sc->sc_admin_q->q_cq_dmamem));
	nvme_barrier(sc, 0, sc->sc_ios, BUS_SPACE_BARRIER_WRITE);

	CLR(cc, NVME_CC_IOCQES_MASK | NVME_CC_IOSQES_MASK | NVME_CC_SHN_MASK |
	    NVME_CC_AMS_MASK | NVME_CC_MPS_MASK | NVME_CC_CSS_MASK);
	SET(cc, NVME_CC_IOSQES(6));	/* Submission queue size == 2**6 (64) */
	SET(cc, NVME_CC_IOCQES(4));	/* Completion queue size == 2**4 (16) */
	SET(cc, NVME_CC_SHN(NVME_CC_SHN_NONE));
	SET(cc, NVME_CC_CSS(NVME_CC_CSS_NVM));
	SET(cc, NVME_CC_AMS(NVME_CC_AMS_RR));
	SET(cc, NVME_CC_MPS(ffs(sc->sc_mps) - 1));
	SET(cc, NVME_CC_EN);

	nvme_write4(sc, NVME_CC, cc);
	nvme_barrier(sc, 0, sc->sc_ios,
	    BUS_SPACE_BARRIER_READ | BUS_SPACE_BARRIER_WRITE);

	return (nvme_ready(sc, NVME_CSTS_RDY));
}

int
nvme_disable(struct nvme_softc *sc)
{
	u_int32_t cc, csts;

	cc = nvme_read4(sc, NVME_CC);
	if (ISSET(cc, NVME_CC_EN)) {
		csts = nvme_read4(sc, NVME_CSTS);
		if (!ISSET(csts, NVME_CSTS_CFS) &&
		    nvme_ready(sc, NVME_CSTS_RDY) != 0)
			return (1);
	}

	CLR(cc, NVME_CC_EN);

	nvme_write4(sc, NVME_CC, cc);
	nvme_barrier(sc, 0, sc->sc_ios,
	    BUS_SPACE_BARRIER_READ | BUS_SPACE_BARRIER_WRITE);

	if (nvme_ready(sc, 0) != 0)
		return 1;
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe && sc->sc_ops->op_fence != NULL)
		return sc->sc_ops->op_fence(sc);
#endif
	return 0;
}

int
nvme_attach(struct nvme_softc *sc)
{
	struct scsibus_attach_args saa;
	u_int64_t cap;
	u_int32_t reg;
	u_int nccbs = 0;

	mtx_init(&sc->sc_ccb_mtx, IPL_BIO);
	rw_init(&sc->sc_lock, "nvme_lock");
	SIMPLEQ_INIT(&sc->sc_ccb_list);
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe) {
		scsi_iopool_init_mpsafe(&sc->sc_iopool, sc,
		    nvme_ccb_get, nvme_ccb_put);
		sc->sc_iopool.io_xs = nvme_ccb_xs;
		sc->sc_iopool.flags |= SCSI_IOPOOL_MPSAFE_SUBMIT |
		    SCSI_IOPOOL_MAPPED_BIO | SCSI_IOPOOL_NONROTATIONAL;
		sc->sc_iopool.io_dump = nvme_scsi_dump;
	} else
#endif
		scsi_iopool_init(&sc->sc_iopool, sc,
		    nvme_ccb_get, nvme_ccb_put);
#if defined(UPC) || defined(NVME_MP_ENABLED)
	SET(sc->sc_iopool.flags, SCSI_IOPOOL_LEAF);
#endif
	if (sc->sc_ops == NULL)
		sc->sc_ops = &nvme_ops;
	if (sc->sc_openings == 0)
		sc->sc_openings = 64;

	reg = nvme_read4(sc, NVME_VS);
	if (reg == 0xffffffff) {
		printf("invalid mapping\n");
		return (1);
	}

	printf("NVMe %d.%d\n", NVME_VS_MJR(reg), NVME_VS_MNR(reg));
#ifdef NVME_MP_ENABLED
	sc->sc_version = reg;
#endif

	cap = nvme_read8(sc, NVME_CAP);
	sc->sc_dstrd = NVME_CAP_DSTRD(cap);
	if (NVME_CAP_MPSMIN(cap) > PAGE_SHIFT) {
		printf("%s: NVMe minimum page size %u "
		    "is greater than CPU page size %u\n", DEVNAME(sc),
		    1 << NVME_CAP_MPSMIN(cap), 1 << PAGE_SHIFT);
		return (1);
	}
	if (NVME_CAP_MPSMAX(cap) < PAGE_SHIFT)
		sc->sc_mps = 1 << NVME_CAP_MPSMAX(cap);
	else
		sc->sc_mps = 1 << PAGE_SHIFT;

	sc->sc_rdy_to = NVME_CAP_TO(cap);
	sc->sc_mdts = MAXPHYS;
	sc->sc_max_prpl = sc->sc_mdts / sc->sc_mps;

	if (nvme_disable(sc) != 0) {
		printf("%s: unable to disable controller\n", DEVNAME(sc));
		return (1);
	}

	sc->sc_admin_q = nvme_q_alloc(sc, NVME_ADMIN_Q,
#ifdef NVME_MP_ENABLED
	    sc->sc_mpsafe && sc->sc_fixed_qentries != 0 ? sc->sc_fixed_qentries :
#endif
	    128, sc->sc_dstrd);
	if (sc->sc_admin_q == NULL) {
		printf("%s: unable to allocate admin queue\n", DEVNAME(sc));
		return (1);
	}

	if (nvme_ccbs_alloc(sc, 16) != 0) {
		printf("%s: unable to allocate initial ccbs\n", DEVNAME(sc));
		goto free_admin_q;
	}
	nccbs = 16;

	if (nvme_enable(sc) != 0) {
		printf("%s: unable to enable controller\n", DEVNAME(sc));
		goto free_ccbs;
	}

	if (nvme_identify(sc, NVME_CAP_MPSMIN(cap)) != 0) {
		printf("%s: unable to identify controller\n", DEVNAME(sc));
		goto disable;
	}

#ifdef NVME_MP_ENABLED
	/*
	 * Identify reports whether a volatile cache exists regardless of its
	 * current setting. The recorded capability stays with this controller
	 * across reset and resume.
	 */
	if (sc->sc_mpsafe &&
	    !ISSET(sc->sc_identify.vwc, NVM_ID_CTRL_VWC_PRESENT))
		sc->sc_iopool.flags |= SCSI_IOPOOL_NOVOLATILECACHE;

	/*
	 * The bootstrap pool handles queue negotiation before the data command
	 * pool is sized.
	 */
	if (sc->sc_mpsafe && nvme_ioq_configure(sc, cap) != 0) {
		printf("%s: unable to configure I/O queues\n", DEVNAME(sc));
		goto disable;
	}
#endif
	/*
	 * The transfer limit and negotiated queue count now determine the size
	 * of the data CCB pool.
	 */
	nvme_ccbs_free(sc, nccbs);
	nccbs = 64;
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		/* Reserve control and, where supported, event commands. */
		nccbs = sc->sc_openings + (sc->sc_fixed_qentries ? 1 : 2);
#endif
	if (nvme_ccbs_alloc(sc, nccbs) != 0) {
		printf("%s: unable to allocate ccbs\n", DEVNAME(sc));
		goto free_admin_q;
	}
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe) {
		sc->sc_admin_ccb = nvme_ccb_get(sc);
		/* newly allocated and inaccessible to submitters */
		KASSERT(sc->sc_admin_ccb != NULL);
		/* ANS has no asynchronous event requests. */
		if (sc->sc_fixed_qentries == 0) {
			sc->sc_aer_ccb = nvme_ccb_get(sc);
			KASSERT(sc->sc_aer_ccb != NULL);
			sc->sc_aer_mem = nvme_dmamem_alloc(sc, 4096);
			if (sc->sc_aer_mem == NULL)
				goto disable;
		}
	}
#endif

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe) {
		if (nvme_ioq_alloc(sc) != 0 || nvme_ioq_create(sc, 0) != 0)
			goto free_q;
		nvme_ccb_shard(sc);
	} else
#endif
	{
		sc->sc_q = nvme_q_alloc(sc, NVME_IO_Q, 128, sc->sc_dstrd);
		if (sc->sc_q == NULL) {
			printf("%s: unable to allocate io q\n", DEVNAME(sc));
			goto disable;
		}

		if (nvme_q_create(sc, sc->sc_q) != 0) {
			printf("%s: unable to create io q\n", DEVNAME(sc));
			goto free_q;
		}
	}

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe && nvme_emergency_alloc(sc) != 0)
		goto free_q;
#endif

#ifdef HIBERNATE
	sc->sc_hib_q = nvme_q_alloc(sc,
#ifdef NVME_MP_ENABLED
	    sc->sc_mpsafe ? sc->sc_nioq + 2 :
#endif
	    NVME_HIB_Q,
#ifdef NVME_MP_ENABLED
	    sc->sc_mpsafe ? MIN(4, sc->sc_ioq_entries) :
#endif
	    4, sc->sc_dstrd);
	if (sc->sc_hib_q == NULL) {
		printf("%s: unable to allocate hibernate io queue\n",
		    DEVNAME(sc));
	}
#endif

#ifdef NVME_MP_ENABLED
	if (!sc->sc_mpsafe)
#endif
		nvme_write4(sc, NVME_INTMC, 1);

#ifdef NVME_MP_ENABLED
	/* PCI may have additional queue interrupt vectors to establish. */
	if (sc->sc_mpsafe && sc->sc_queue_irq_setup != NULL &&
	    sc->sc_queue_irq_setup(sc) != 0)
		goto free_q;
#endif

	sc->sc_namespaces = mallocarray(sc->sc_nn + 1,
	    sizeof(*sc->sc_namespaces), M_DEVBUF, M_WAITOK|M_ZERO);

	saa.saa_adapter = &nvme_switch;
	saa.saa_adapter_softc = sc;
	saa.saa_adapter_buswidth = sc->sc_nn + 1;
	saa.saa_luns = 1;
	saa.saa_adapter_target = 0;
	saa.saa_openings = sc->sc_openings;
	saa.saa_pool = &sc->sc_iopool;
	saa.saa_quirks = saa.saa_flags = 0;
	saa.saa_wwpn = saa.saa_wwnn = 0;

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		bufq_drainhook_register(&sc->sc_drainhook, nvme_bufq_drain,
		    nvme_bufq_thaw, sc);
#endif
#ifdef NVME_MP_ENABLED
	/* Completion queues are checked before the sensor task can run. */
	if (sc->sc_mpsafe && !nvme_intr_start(sc))
		goto free_q;
#endif
	strlcpy(sc->sc_sensordev.xname, DEVNAME(sc), sizeof(sc->sc_sensordev.xname));

#ifndef SMALL_KERNEL
	sc->sc_temp_sensor.type = SENSOR_TEMP;
	sc->sc_temp_sensor.status = SENSOR_S_UNKNOWN;
	sensor_attach(&sc->sc_sensordev, &sc->sc_temp_sensor);

	sc->sc_usage_sensor.type = SENSOR_PERCENT;
	sc->sc_usage_sensor.status = SENSOR_S_UNKNOWN;
	strlcpy(sc->sc_usage_sensor.desc, "endurance used",
	    sizeof(sc->sc_usage_sensor.desc));
	sensor_attach(&sc->sc_sensordev, &sc->sc_usage_sensor);

	sc->sc_spare_sensor.type = SENSOR_PERCENT;
	sc->sc_spare_sensor.status = SENSOR_S_UNKNOWN;
	strlcpy(sc->sc_spare_sensor.desc, "available spare",
	    sizeof(sc->sc_spare_sensor.desc));
	sensor_attach(&sc->sc_sensordev, &sc->sc_spare_sensor);

	sc->sc_sensor_task = sensor_task_register(sc, nvme_refresh_sensors, 60);
	if (sc->sc_sensor_task == NULL)
		goto free_q;

	sensordev_install(&sc->sc_sensordev);
#endif

#ifdef NVME_MP_ENABLED
	/* Periodic polling starts after queue setup. */
	if (sc->sc_mpsafe) {
		nvme_watchdog_start(sc);
		mtx_enter(&sc->sc_intr_mtx);
		sc->sc_aer_enabled = 1;
		mtx_leave(&sc->sc_intr_mtx);
		nvme_aer_schedule(sc);
	}
#endif
	sc->sc_scsibus = (struct scsibus_softc *)config_found(&sc->sc_dev,
	    &saa, scsiprint);
#if NBIO > 0
	if (bio_register(&sc->sc_dev, nvme_bioctl) != 0)
		printf("%s: unable to register bioctl\n", DEVNAME(sc));
#endif	/* NBIO > 0 */

	return (0);

free_q:
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		goto mpsafe_fail;
#endif
	nvme_q_free(sc, sc->sc_q);
disable:
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		goto mpsafe_fail;
#endif
	nvme_disable(sc);
free_ccbs:
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		goto mpsafe_fail;
#endif
	nvme_ccbs_free(sc, nccbs);
free_admin_q:
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		goto mpsafe_fail;
#endif
	nvme_q_free(sc, sc->sc_admin_q);

	return (1);
#ifdef NVME_MP_ENABLED
mpsafe_fail:
	/* DMA may continue after an enable or queue command fails. */
	if (nvme_intr_stop(sc) != 0 || nvme_disable(sc) != 0)
		panic("%s: cannot quiesce DMA after attach failure", DEVNAME(sc));
	nvme_mpsafe_free(sc);
	return (1);
#endif
}

#ifdef NVME_MP_ENABLED
/* Attach failed before any child or callback could retain these fields. */
void
nvme_retry_legacy(struct nvme_softc *sc)
{
	bus_space_tag_t iot = sc->sc_iot;
	bus_space_handle_t ioh = sc->sc_ioh;
	bus_size_t ios = sc->sc_ios;

	bus_dma_tag_t dmat = sc->sc_dmat;
	const struct nvme_ops *ops = sc->sc_ops;
	u_int sqe_size = sc->sc_sqe_size;

	KASSERT(sc->sc_ih == NULL && sc->sc_admin_q == NULL &&
	    sc->sc_q == NULL && sc->sc_ccbs == NULL && sc->sc_scsibus == NULL);

	/*
	 * Driver state is reset while the autoconfiguration fields are
	 * preserved.
	 */
	memset((char *)sc + offsetof(struct nvme_softc, sc_ops), 0,
	    sizeof(*sc) - offsetof(struct nvme_softc, sc_ops));
	sc->sc_iot = iot;
	sc->sc_ioh = ioh;
	sc->sc_ios = ios;
	sc->sc_dmat = dmat;
	sc->sc_sqe_size = sqe_size;
	sc->sc_ops = ops;
}
#endif

int
nvme_resume(struct nvme_softc *sc)
{
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		return (nvme_mpsafe_resume(sc));
#endif
	if (nvme_disable(sc) != 0) {
		printf("%s: unable to disable controller\n", DEVNAME(sc));
		return (1);
	}

	if (nvme_q_reset(sc, sc->sc_admin_q) != 0) {
		printf("%s: unable to reset admin queue\n", DEVNAME(sc));
		return (1);
	}

	if (nvme_enable(sc) != 0) {
		printf("%s: unable to enable controller\n", DEVNAME(sc));
		return (1);
	}

	if (nvme_q_reset(sc, sc->sc_q) != 0) {
		printf("%s: unable to reset io q\n", DEVNAME(sc));
		goto free_q;
	}

	if (nvme_q_create(sc, sc->sc_q) != 0) {
		printf("%s: unable to create io q\n", DEVNAME(sc));
		goto free_q;
	}

	nvme_write4(sc, NVME_INTMC, 1);

	return (0);

free_q:
	nvme_q_free(sc, sc->sc_q);
	nvme_disable(sc);

	return (1);
}

int
nvme_scsi_probe(struct scsi_link *link)
{
	struct nvme_softc *sc = link->bus->sb_adapter_softc;
	struct nvme_sqe sqe;
	struct nvm_identify_namespace *identify;
	struct nvme_dmamem *mem;
	struct nvme_ccb *ccb;
	int rv;

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe && !nvme_control_enter(sc))
		return ENXIO;
#endif
	ccb = scsi_io_get(&sc->sc_iopool, 0);
	KASSERT(ccb != NULL);

	mem = nvme_dmamem_alloc(sc, sizeof(*identify));
	if (mem == NULL) {
		scsi_io_put(&sc->sc_iopool, ccb);
#ifdef NVME_MP_ENABLED
		if (sc->sc_mpsafe)
			nvme_control_leave(sc);
#endif
		return (ENOMEM);
	}

	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = NVM_ADMIN_IDENTIFY;
	htolem32(&sqe.nsid, link->target);
	htolem64(&sqe.entry.prp[0], NVME_DMA_DVA(mem));
	htolem32(&sqe.cdw10, 0);

	ccb->ccb_done = nvme_empty_done;
	ccb->ccb_cookie = &sqe;

	nvme_dmamem_sync(sc, mem, BUS_DMASYNC_PREREAD);
	rv = nvme_poll(sc, sc->sc_admin_q, ccb, nvme_sqe_fill, NVME_TIMO_IDENT);
	nvme_dmamem_sync(sc, mem, BUS_DMASYNC_POSTREAD);

	scsi_io_put(&sc->sc_iopool, ccb);

	identify = NVME_DMA_KVA(mem);
	if (rv == 0) {
		if (nvme_scsi_size(identify) > 0) {
			/* Commit namespace if it has a size greater than zero. */
			identify = malloc(sizeof(*identify), M_DEVBUF, M_WAITOK);
			memcpy(identify, NVME_DMA_KVA(mem), sizeof(*identify));
			sc->sc_namespaces[link->target].ident = identify;
		} else {
			/* Don't attach a namespace if its size is zero. */
			rv = ENXIO;
		}
	}

	nvme_dmamem_free(sc, mem);

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		nvme_control_leave(sc);
#endif
	return (rv);
}

int
nvme_shutdown(struct nvme_softc *sc)
{
	u_int32_t cc, csts;
	int i;

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		return (nvme_mpsafe_shutdown(sc));
#endif
	nvme_write4(sc, NVME_INTMC, 0);

	if (nvme_q_delete(sc, sc->sc_q) != 0) {
		printf("%s: unable to delete q, disabling\n", DEVNAME(sc));
		goto disable;
	}

	cc = nvme_read4(sc, NVME_CC);
	CLR(cc, NVME_CC_SHN_MASK);
	SET(cc, NVME_CC_SHN(NVME_CC_SHN_NORMAL));
	nvme_write4(sc, NVME_CC, cc);

	for (i = 0; i < 4000; i++) {
		nvme_barrier(sc, 0, sc->sc_ios,
		    BUS_SPACE_BARRIER_READ | BUS_SPACE_BARRIER_WRITE);
		csts = nvme_read4(sc, NVME_CSTS);
		if ((csts & NVME_CSTS_SHST_MASK) == NVME_CSTS_SHST_DONE)
			return (0);

		delay(1000);
	}

	printf("%s: unable to shutdown, disabling\n", DEVNAME(sc));

disable:
	nvme_disable(sc);
	return (0);
}

int
nvme_activate(struct nvme_softc *sc, int act)
{
	int rv;

#ifdef NVME_MP_ENABLED
	/*
	 * Emergency powerdown bypasses child and pool locks that other CPUs may
	 * have held when they stopped.
	 */
	if (sc->sc_mpsafe && (panicstr != NULL || db_active ||
	    (cold == 1 && !sc->sc_frozen))) {
		if (act == DVACT_POWERDOWN)
			return (nvme_emergency_shutdown(sc));
		if (act == DVACT_RESUME)
			return (EBUSY);
	}
#endif

	switch (act) {
#ifdef NVME_MP_ENABLED
	case DVACT_QUIESCE:
		if (sc->sc_mpsafe)
			nvme_mpsafe_quiesce(sc);
		rv = config_activate_children(&sc->sc_dev, act);
		break;
	case DVACT_WAKEUP:
		/* Also runs after an aborted QUIESCE, without a RESUME. */
		if (sc->sc_mpsafe && !sc->sc_dead && !sc->sc_stopping &&
		    !sc->sc_frozen) {
			sc->sc_quiescing = 0;
			nvme_watchdog_start(sc);
			mtx_enter(&sc->sc_intr_mtx);
			sc->sc_aer_enabled = 1;
			mtx_leave(&sc->sc_intr_mtx);
			nvme_aer_schedule(sc);
		}
		rv = config_activate_children(&sc->sc_dev, act);
		break;
#endif
	case DVACT_POWERDOWN:
		rv = config_activate_children(&sc->sc_dev, act);
#ifdef NVME_MP_ENABLED
		if (sc->sc_mpsafe) {
			if (nvme_shutdown(sc) != 0 && rv == 0)
				rv = EBUSY;
		} else
#endif
			nvme_shutdown(sc);
		break;
	case DVACT_RESUME:
		rv = nvme_resume(sc);
		if (rv == 0)
			rv = config_activate_children(&sc->sc_dev, act);
		break;
	default:
		rv = config_activate_children(&sc->sc_dev, act);
		break;
	}

	return (rv);
}

void
nvme_scsi_cmd(struct scsi_xfer *xs)
{
#ifdef NVME_MP_ENABLED
	struct nvme_softc *sc = xs->sc_link->bus->sb_adapter_softc;

	if (ISSET(xs->flags, SCSI_MPSAFE_SUBMIT)) {
		KASSERT(sc->sc_mpsafe);
		KASSERT((xs->flags & (SCSI_NOSLEEP | SCSI_POLL |
		    SCSI_MPSAFE_DONE)) == (SCSI_NOSLEEP | SCSI_MPSAFE_DONE));
		/*
		 * Only asynchronous data commands can submit without the
		 * kernel lock.
		 */
		switch (xs->cmd.opcode) {
		case READ_COMMAND:
		case READ_10:
		case READ_12:
		case READ_16:
		case WRITE_COMMAND:
		case WRITE_10:
		case WRITE_12:
		case WRITE_16:
			break;
		default:
			goto stuffup;
		}
	} else if (sc->sc_mpsafe) {
		if (panicstr == NULL)
			KERNEL_ASSERT_LOCKED();
		if (sc->sc_dead || sc->sc_detaching ||
		    (sc->sc_recovering && ISSET(xs->flags, SCSI_POLL)) ||
		    READ_ONCE(sc->sc_emergency) ||
		    READ_ONCE(sc->sc_topology_stale) ||
		    (sc->sc_stopping && !(cold && ISSET(xs->flags, SCSI_POLL))))
			goto stuffup;
	}
#endif
#ifdef UPC
	if (xs->data_pages != NULL) {
		switch (xs->cmd.opcode) {
		case READ_COMMAND: case READ_10: case READ_12: case READ_16:
		case WRITE_COMMAND: case WRITE_10: case WRITE_12: case WRITE_16:
			break;
		default:
			xs->error = XS_DRIVER_STUFFUP;
			scsi_done(xs);
			return;
		}
	}
#endif

	switch (xs->cmd.opcode) {
	case READ_COMMAND:
	case READ_10:
	case READ_12:
	case READ_16:
		nvme_scsi_io(xs, SCSI_DATA_IN);
		return;
	case WRITE_COMMAND:
	case WRITE_10:
	case WRITE_12:
	case WRITE_16:
		nvme_scsi_io(xs, SCSI_DATA_OUT);
		return;

	case SYNCHRONIZE_CACHE:
		nvme_scsi_sync(xs);
		return;

	case INQUIRY:
		nvme_scsi_inq(xs);
		return;
	case READ_CAPACITY_16:
		nvme_scsi_capacity16(xs);
		return;
	case READ_CAPACITY:
		nvme_scsi_capacity(xs);
		return;

	case TEST_UNIT_READY:
	case PREVENT_ALLOW:
	case START_STOP:
		xs->error = XS_NOERROR;
		scsi_done(xs);
		return;

	default:
		break;
	}

#ifdef NVME_MP_ENABLED
stuffup:
#endif
	xs->error = XS_DRIVER_STUFFUP;
	scsi_done(xs);
}

void
nvme_minphys(struct buf *bp, struct scsi_link *link)
{
	struct nvme_softc *sc = link->bus->sb_adapter_softc;

	if (bp->b_bcount > sc->sc_mdts)
		bp->b_bcount = sc->sc_mdts;
}

void
nvme_scsi_io(struct scsi_xfer *xs, int dir)
{
	struct scsi_link *link = xs->sc_link;
	struct nvme_softc *sc = link->bus->sb_adapter_softc;
	struct nvme_ccb *ccb = xs->io;
	bus_dmamap_t dmap = ccb->ccb_dmamap;
	int i, error, flags;
	void *data = xs->data;
#ifdef NVME_MP_ENABLED
	struct nvme_queue *q = sc->sc_q;
	u_int lane = 0;
	int admitted = 0;
#endif

	if ((xs->flags & (SCSI_DATA_IN|SCSI_DATA_OUT)) != dir)
		goto stuffup;

	flags = ISSET(xs->flags, SCSI_NOSLEEP) ? BUS_DMA_NOWAIT : BUS_DMA_WAITOK;
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe) {
		q = ccb->ccb_home;
		flags = BUS_DMA_NOWAIT;
		if (ISSET(xs->flags, SCSI_MPSAFE_SUBMIT))
			flags |= BUS_DMA_MPSAFE;
	}
	if (sc->sc_mpsafe && !ISSET(xs->flags, SCSI_POLL)) {
		lane = q->q_vector;
		if (!nvme_submit_enter(sc, lane))
			goto stuffup;
		admitted = 1;
	}
	if (sc->sc_data_mem != NULL) {
#ifdef UPC
		if (xs->data_pages != NULL)
			goto stuffup;
#endif
		if (data == NULL || xs->datalen <= 0 ||
		    xs->datalen > sc->sc_data_mem->ndm_size)
			goto stuffup;
	}
	if (sc->sc_data_mem != NULL &&
	    (((vaddr_t)data | xs->datalen) & PAGE_MASK) != 0) {
		data = NVME_DMA_KVA(sc->sc_data_mem);
		if (dir == SCSI_DATA_OUT)
			memcpy(data, xs->data, xs->datalen);
	}
#endif
	ccb->ccb_done = nvme_scsi_io_done;
	ccb->ccb_cookie = xs;
#ifdef NVME_MP_ENABLED
	ccb->ccb_timeout = xs->timeout;
#endif

#ifdef UPC
	if (xs->data_pages != NULL)
		error = bus_dmamap_load_pages(sc->sc_dmat, dmap,
		    xs->data_pages, xs->data_npages, xs->data_offset,
		    xs->datalen, BUS_DMA_NOWAIT);
	else
#endif
		error = bus_dmamap_load(sc->sc_dmat, dmap,
		    data, xs->datalen, NULL, flags);
	if (error != 0)
		goto stuffup;

	bus_dmamap_sync(sc->sc_dmat, dmap, 0, dmap->dm_mapsize,
	    ISSET(xs->flags, SCSI_DATA_IN) ?
	    BUS_DMASYNC_PREREAD : BUS_DMASYNC_PREWRITE);

	if (dmap->dm_nsegs > 2) {
		for (i = 1; i < dmap->dm_nsegs; i++) {
			htolem64(&ccb->ccb_prpl[i - 1],
			    dmap->dm_segs[i].ds_addr);
		}
		bus_dmamap_sync(sc->sc_dmat,
		    NVME_DMA_MAP(sc->sc_ccb_prpls),
		    ccb->ccb_prpl_off,
		    sizeof(*ccb->ccb_prpl) * (dmap->dm_nsegs - 1),
		    BUS_DMASYNC_PREWRITE);
	}

	if (ISSET(xs->flags, SCSI_POLL)) {
		nvme_poll(sc,
#ifdef NVME_MP_ENABLED
		    q,
#else
		    sc->sc_q,
#endif
		    ccb, nvme_scsi_io_fill, xs->timeout);
		return;
	}

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		nvme_q_submit(sc, q, ccb, nvme_scsi_io_fill);
	else
#endif
	nvme_q_submit(sc, sc->sc_q, ccb, nvme_scsi_io_fill);
#ifdef NVME_MP_ENABLED
	/*
	 * The device may already have completed and recycled both xs and ccb.
	 */
	if (admitted)
		nvme_submit_leave(sc, lane);
#endif
	return;

stuffup:
#ifdef NVME_MP_ENABLED
	/*
	 * A synchronous completion may refill or enter a locked lifecycle path.
	 */
	if (admitted)
		nvme_submit_leave(sc, lane);
#endif
	xs->error = XS_DRIVER_STUFFUP;
	scsi_done(xs);
}

void
nvme_scsi_io_fill(struct nvme_softc *sc, struct nvme_ccb *ccb, void *slot)
{
	struct nvme_sqe_io *sqe = slot;
	struct scsi_xfer *xs = ccb->ccb_cookie;
	struct scsi_link *link = xs->sc_link;
	bus_dmamap_t dmap = ccb->ccb_dmamap;
	u_int64_t lba;
	u_int32_t blocks;

	scsi_cmd_rw_decode(&xs->cmd, &lba, &blocks);

	sqe->opcode = ISSET(xs->flags, SCSI_DATA_IN) ?
	    NVM_CMD_READ : NVM_CMD_WRITE;
	htolem32(&sqe->nsid, link->target);

	htolem64(&sqe->entry.prp[0], dmap->dm_segs[0].ds_addr);
	switch (dmap->dm_nsegs) {
	case 1:
		break;
	case 2:
		htolem64(&sqe->entry.prp[1], dmap->dm_segs[1].ds_addr);
		break;
	default:
		/* the prp list is already set up and synced */
		htolem64(&sqe->entry.prp[1], ccb->ccb_prpl_dva);
		break;
	}

	htolem64(&sqe->slba, lba);
	htolem16(&sqe->nlb, blocks - 1);
}

void
nvme_scsi_io_done(struct nvme_softc *sc, struct nvme_ccb *ccb)
{
	struct scsi_xfer *xs = ccb->ccb_cookie;
	bus_dmamap_t dmap = ccb->ccb_dmamap;

	if (dmap->dm_nsegs > 2) {
		bus_dmamap_sync(sc->sc_dmat,
		    NVME_DMA_MAP(sc->sc_ccb_prpls),
		    ccb->ccb_prpl_off,
		    sizeof(*ccb->ccb_prpl) * (dmap->dm_nsegs - 1),
		    BUS_DMASYNC_POSTWRITE);
	}

	bus_dmamap_sync(sc->sc_dmat, dmap, 0, dmap->dm_mapsize,
	    ISSET(xs->flags, SCSI_DATA_IN) ?
	    BUS_DMASYNC_POSTREAD : BUS_DMASYNC_POSTWRITE);

	bus_dmamap_unload(sc->sc_dmat, dmap);

	xs->error = (NVME_CQE_SCT(ccb->ccb_cqe_flags) == NVME_CQE_SCT_GENERIC &&
	    NVME_CQE_SC(ccb->ccb_cqe_flags) == NVME_CQE_SC_SUCCESS) ? XS_NOERROR : XS_DRIVER_STUFFUP;
#ifdef NVME_MP_ENABLED
	if (sc->sc_data_mem != NULL && xs->error != XS_NOERROR) {
		xs->resid = xs->datalen;
		xs->status = SCSI_OK;
		scsi_done(xs);
		return;
	}
	if (sc->sc_data_mem != NULL &&
	    ISSET(xs->flags, SCSI_DATA_IN) &&
	    (((vaddr_t)xs->data | xs->datalen) & PAGE_MASK) != 0)
		memcpy(xs->data, NVME_DMA_KVA(sc->sc_data_mem), xs->datalen);
#endif
	xs->status = SCSI_OK;
	xs->resid = 0;
	scsi_done(xs);
}

void
nvme_scsi_sync(struct scsi_xfer *xs)
{
	struct scsi_link *link = xs->sc_link;
	struct nvme_softc *sc = link->bus->sb_adapter_softc;
	struct nvme_ccb *ccb = xs->io;
#ifdef NVME_MP_ENABLED
	struct nvme_queue *q = sc->sc_mpsafe ? ccb->ccb_home : sc->sc_q;
	u_int lane = q->q_vector;
#endif

	ccb->ccb_done = nvme_scsi_sync_done;
	ccb->ccb_cookie = xs;
#ifdef NVME_MP_ENABLED
	ccb->ccb_timeout = xs->timeout;
#endif

	if (ISSET(xs->flags, SCSI_POLL)) {
		nvme_poll(sc,
#ifdef NVME_MP_ENABLED
		    q,
#else
		    sc->sc_q,
#endif
		    ccb, nvme_scsi_sync_fill, xs->timeout);
		return;
	}

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe && !nvme_submit_enter(sc, lane)) {
		xs->error = XS_DRIVER_STUFFUP;
		scsi_done(xs);
		return;
	}
	if (sc->sc_mpsafe)
		nvme_q_submit(sc, q, ccb, nvme_scsi_sync_fill);
	else
#endif
		nvme_q_submit(sc, sc->sc_q, ccb, nvme_scsi_sync_fill);
#ifdef NVME_MP_ENABLED
	/* Completion may reuse the CCB before this submitter returns. */
	if (sc->sc_mpsafe)
		nvme_submit_leave(sc, lane);
#endif
}

void
nvme_scsi_sync_fill(struct nvme_softc *sc, struct nvme_ccb *ccb, void *slot)
{
	struct nvme_sqe *sqe = slot;
	struct scsi_xfer *xs = ccb->ccb_cookie;
	struct scsi_link *link = xs->sc_link;

	sqe->opcode = NVM_CMD_FLUSH;
	htolem32(&sqe->nsid, link->target);
}

void
nvme_scsi_sync_done(struct nvme_softc *sc, struct nvme_ccb *ccb)
{
	struct scsi_xfer *xs = ccb->ccb_cookie;

	xs->error = (NVME_CQE_SCT(ccb->ccb_cqe_flags) == NVME_CQE_SCT_GENERIC &&
	    NVME_CQE_SC(ccb->ccb_cqe_flags) == NVME_CQE_SC_SUCCESS) ? XS_NOERROR : XS_DRIVER_STUFFUP;
	xs->status = SCSI_OK;
	xs->resid = 0;
	scsi_done(xs);
}

void
nvme_scsi_inq(struct scsi_xfer *xs)
{
	struct scsi_inquiry *inq = (struct scsi_inquiry *)&xs->cmd;

	if (!ISSET(inq->flags, SI_EVPD)) {
		nvme_scsi_inquiry(xs);
		return;
	}

	switch (inq->pagecode) {
	default:
		/* printf("%s: %d\n", __func__, inq->pagecode); */
		break;
	}

	xs->error = XS_DRIVER_STUFFUP;
	scsi_done(xs);
}

void
nvme_scsi_inquiry(struct scsi_xfer *xs)
{
	struct scsi_inquiry_data inq;
	struct scsi_link *link = xs->sc_link;
	struct nvme_softc *sc = link->bus->sb_adapter_softc;
	struct nvm_identify_namespace *ns;

	ns = sc->sc_namespaces[link->target].ident;

	memset(&inq, 0, sizeof(inq));

	inq.device = T_DIRECT;
	inq.version = SCSI_REV_SPC4;
	inq.response_format = SID_SCSI2_RESPONSE;
	inq.additional_length = SID_SCSI2_ALEN;
	inq.flags |= SID_CmdQue;
	memcpy(inq.vendor, "NVMe    ", sizeof(inq.vendor));
	memcpy(inq.product, sc->sc_identify.mn, sizeof(inq.product));
	memcpy(inq.revision, sc->sc_identify.fr, sizeof(inq.revision));

	scsi_copy_internal_data(xs, &inq, sizeof(inq));

	xs->error = XS_NOERROR;
	scsi_done(xs);
}

void
nvme_scsi_capacity16(struct scsi_xfer *xs)
{
	struct scsi_read_cap_data_16 rcd;
	struct scsi_link *link = xs->sc_link;
	struct nvme_softc *sc = link->bus->sb_adapter_softc;
	struct nvm_identify_namespace *ns;
	struct nvm_namespace_format *f;
	u_int64_t addr;
	u_int16_t tpe = READ_CAP_16_TPE;

	ns = sc->sc_namespaces[link->target].ident;

	if (xs->cmdlen != sizeof(struct scsi_read_capacity_16)) {
		xs->error = XS_DRIVER_STUFFUP;
		scsi_done(xs);
		return;
	}

	addr = nvme_scsi_size(ns) - 1;
	f = &ns->lbaf[NVME_ID_NS_FLBAS(ns->flbas)];

	memset(&rcd, 0, sizeof(rcd));
	_lto8b(addr, rcd.addr);
	_lto4b(1 << f->lbads, rcd.length);
	_lto2b(tpe, rcd.lowest_aligned);

	memcpy(xs->data, &rcd, MIN(sizeof(rcd), xs->datalen));

	xs->error = XS_NOERROR;
	scsi_done(xs);
}

void
nvme_scsi_capacity(struct scsi_xfer *xs)
{
	struct scsi_read_cap_data rcd;
	struct scsi_link *link = xs->sc_link;
	struct nvme_softc *sc = link->bus->sb_adapter_softc;
	struct nvm_identify_namespace *ns;
	struct nvm_namespace_format *f;
	u_int64_t addr;

	ns = sc->sc_namespaces[link->target].ident;

	if (xs->cmdlen != sizeof(struct scsi_read_capacity)) {
		xs->error = XS_DRIVER_STUFFUP;
		scsi_done(xs);
		return;
	}

	addr = nvme_scsi_size(ns) - 1;
	if (addr > 0xffffffff)
		addr = 0xffffffff;

	f = &ns->lbaf[NVME_ID_NS_FLBAS(ns->flbas)];

	memset(&rcd, 0, sizeof(rcd));
	_lto4b(addr, rcd.addr);
	_lto4b(1 << f->lbads, rcd.length);

	memcpy(xs->data, &rcd, MIN(sizeof(rcd), xs->datalen));

	xs->error = XS_NOERROR;
	scsi_done(xs);
}

void
nvme_scsi_free(struct scsi_link *link)
{
	struct nvme_softc *sc = link->bus->sb_adapter_softc;
	struct nvm_identify_namespace *identify;

	identify = sc->sc_namespaces[link->target].ident;
	sc->sc_namespaces[link->target].ident = NULL;

	free(identify, M_DEVBUF, sizeof(*identify));
}

uint64_t
nvme_scsi_size(const struct nvm_identify_namespace *ns)
{
	uint64_t		ncap, nsze;

	ncap = lemtoh64(&ns->ncap); /* Max allowed allocation. */
	nsze = lemtoh64(&ns->nsze);

	if ((ns->nsfeat & NVME_ID_NS_NSFEAT_THIN_PROV) && ncap < nsze)
		return ncap;
	else
		return nsze;
}

int
nvme_passthrough_cmd(struct nvme_softc *sc, struct nvme_pt_cmd *pt, int dv_unit,
    int nsid)
{
	struct nvme_pt_status		 pt_status;
	struct nvme_sqe			 sqe;
	struct nvme_dmamem		*mem = NULL;
	struct nvme_ccb			*ccb = NULL;
	int				 flags;
	int				 rv = 0;

	ccb = scsi_io_get(&sc->sc_iopool, 0);
	KASSERT(ccb != NULL);

	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = pt->pt_opcode;
	htolem32(&sqe.nsid, pt->pt_nsid);
	htolem32(&sqe.cdw10, pt->pt_cdw10);
	htolem32(&sqe.cdw11, pt->pt_cdw11);
	htolem32(&sqe.cdw12, pt->pt_cdw12);
	htolem32(&sqe.cdw13, pt->pt_cdw13);
	htolem32(&sqe.cdw14, pt->pt_cdw14);
	htolem32(&sqe.cdw15, pt->pt_cdw15);

	ccb->ccb_done = nvme_empty_done;
	ccb->ccb_cookie = &sqe;

	switch (pt->pt_opcode) {
	case NVM_ADMIN_IDENTIFY:
	case NVM_ADMIN_GET_LOG_PG:
	case NVM_ADMIN_SELFTEST:
		break;

	default:
		rv = ENOTTY;
		goto done;
	}

	if (pt->pt_databuflen > 0) {
		mem = nvme_dmamem_alloc(sc, pt->pt_databuflen);
		if (mem == NULL) {
			rv = ENOMEM;
			goto done;
		}
		htolem64(&sqe.entry.prp[0], NVME_DMA_DVA(mem));
		nvme_dmamem_sync(sc, mem, BUS_DMASYNC_PREREAD);
	}

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		flags = nvme_admin_wait(sc, ccb, nvme_sqe_fill, NVME_TIMO_PT);
	else
#endif
		flags = nvme_poll(sc, sc->sc_admin_q, ccb, nvme_sqe_fill, NVME_TIMO_PT);

	if (pt->pt_databuflen > 0) {
		nvme_dmamem_sync(sc, mem, BUS_DMASYNC_POSTREAD);
		if (flags == 0)
			rv = copyout(NVME_DMA_KVA(mem), pt->pt_databuf,
			    pt->pt_databuflen);
	}

	if (rv == 0 && pt->pt_statuslen > 0) {
		pt_status.ps_dv_unit = dv_unit;
		pt_status.ps_nsid = nsid;
		pt_status.ps_flags = flags;
		pt_status.ps_cc = nvme_read4(sc, NVME_CC);
		pt_status.ps_csts = nvme_read4(sc, NVME_CSTS);
		rv = copyout(&pt_status, pt->pt_status, pt->pt_statuslen);
	}

 done:
	if (mem)
		nvme_dmamem_free(sc, mem);
	if (ccb)
		scsi_io_put(&sc->sc_iopool, ccb);

	return rv;
}

int
nvme_scsi_ioctl(struct scsi_link *link, u_long cmd, caddr_t addr, int flag)
{
	struct nvme_softc		*sc = link->bus->sb_adapter_softc;
	struct nvme_pt_cmd		*pt = (struct nvme_pt_cmd *)addr;
	int				 rv;

	switch (cmd) {
	case NVME_PASSTHROUGH_CMD:
		break;
	default:
		return ENOTTY;
	}

	if ((pt->pt_cdw10 & 0xff) == 0)
		pt->pt_nsid = link->target;

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe && !nvme_control_enter(sc))
		return ENXIO;
#endif
	rw_enter_write(&sc->sc_lock);
	rv = nvme_passthrough_cmd(sc, pt, sc->sc_dev.dv_unit, link->target);
	rw_exit_write(&sc->sc_lock);
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		nvme_control_leave(sc);
#endif
	if (rv)
		goto done;

 done:
	return rv;
}

uint32_t
nvme_op_sq_enter(struct nvme_softc *sc,
    struct nvme_queue *q, struct nvme_ccb *ccb)
{
	mtx_enter(&q->q_sq_mtx);
	return (nvme_op_sq_enter_locked(sc, q, ccb));
}

uint32_t
nvme_op_sq_enter_locked(struct nvme_softc *sc,
    struct nvme_queue *q, struct nvme_ccb *ccb)
{
	return (q->q_sq_tail);
}

void
nvme_op_sq_leave_locked(struct nvme_softc *sc,
    struct nvme_queue *q, struct nvme_ccb *ccb)
{
	uint32_t tail;

	tail = ++q->q_sq_tail;
	if (tail >= q->q_entries)
		tail = 0;
	q->q_sq_tail = tail;
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe && ccb != NULL &&
	    ccb->ccb_done == nvme_scsi_io_done) {
		struct scsi_xfer *xs = ccb->ccb_cookie;

		if (xs->bp != NULL && !ISSET(xs->flags, SCSI_POLL))
			bufq_wb_submit(xs->bp->b_bq, xs->bp);
	}
#endif
	nvme_write4(sc, q->q_sqtdbl, tail);
}

void
nvme_op_sq_leave(struct nvme_softc *sc,
    struct nvme_queue *q, struct nvme_ccb *ccb)
{
	nvme_op_sq_leave_locked(sc, q, ccb);
	mtx_leave(&q->q_sq_mtx);
}

void
nvme_q_submit(struct nvme_softc *sc, struct nvme_queue *q, struct nvme_ccb *ccb,
    void (*fill)(struct nvme_softc *, struct nvme_ccb *, void *))
{
	struct nvme_sqe *sqe;
	u_int32_t tail;
	u_int sqe_size;

	sqe_size = (q->q_id == NVME_ADMIN_Q) ? sizeof(struct nvme_sqe) :
	    sc->sc_sqe_size;

	tail = sc->sc_ops->op_sq_enter(sc, q, ccb);

	sqe = (struct nvme_sqe *)((char *)NVME_DMA_KVA(q->q_sq_dmamem) +
	    (tail * sqe_size));

	bus_dmamap_sync(sc->sc_dmat, NVME_DMA_MAP(q->q_sq_dmamem),
	    sqe_size * tail, sqe_size, BUS_DMASYNC_POSTWRITE);
	memset(sqe, 0, sqe_size);
	(*fill)(sc, ccb, sqe);
	sqe->cid = ccb->ccb_id;
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe) {
		/*
		 * All submitters must leave before the controller is disabled
		 * or DMA maps are unloaded.
		 */
		mtx_enter(&ccb->ccb_home->q_state_mtx);
		KASSERT(!ccb->ccb_active);
		ccb->ccb_generation++;
		ccb->ccb_qid = q->q_id;
		ccb->ccb_deadline = (u_int)ticks + MIN((uint64_t)INT_MAX / 2,
		    MAX(1, (uint64_t)MAX(ccb->ccb_timeout, 1) * hz / 1000));
		ccb->ccb_active = 1;
		mtx_leave(&ccb->ccb_home->q_state_mtx);
	}
#endif
	bus_dmamap_sync(sc->sc_dmat, NVME_DMA_MAP(q->q_sq_dmamem),
	    sqe_size * tail, sqe_size, BUS_DMASYNC_PREWRITE);

	sc->sc_ops->op_sq_leave(sc, q, ccb);
}

/*
 * Locks used to protect struct members in struct nvme_poll_state:
 *	I	immutable after initialization
 *	a	atomic access
 */
struct nvme_poll_state {
	struct nvme_sqe s;
	struct nvme_cqe c;
#ifdef NVME_MP_ENABLED
	/* release store paired with the waiter's acquire load */
	u_int complete; /* [a] */
	u_int sleeping; /* [I] immutable before submission */
#endif
};

int
nvme_poll(struct nvme_softc *sc, struct nvme_queue *q, struct nvme_ccb *ccb,
    void (*fill)(struct nvme_softc *, struct nvme_ccb *, void *), u_int32_t ms)
{
	struct nvme_poll_state state;
	void (*done)(struct nvme_softc *, struct nvme_ccb *);
	void *cookie;
	int64_t us;
	u_int16_t flags;
	int rv;

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe) {
		if (panicstr != NULL || db_active) {
			/*
			 * No emergency reset protocol: fail before handing DMA
			 * to hardware.
			 */
			ccb->ccb_cqe_flags = NVME_CQE_SC_INTERNAL_DEV_ERR;
			ccb->ccb_done(sc, ccb);
			return (NVME_CQE_SC_INTERNAL_DEV_ERR);
		}
		KERNEL_ASSERT_LOCKED();
#ifdef __HAVE_MPSTORAGE_CPU_TOPOLOGY
		/* A polled command cannot wait for its interrupt handler. */
		if (curcpu()->ci_idepth != 0) {
			ccb->ccb_cqe_flags = NVME_CQE_SC_INTERNAL_DEV_ERR;
			ccb->ccb_done(sc, ccb);
			return (NVME_CQE_SC_INTERNAL_DEV_ERR);
		}
#endif
		if (sc->sc_dead || sc->sc_detaching || sc->sc_recovering ||
		    sc->sc_emergency || READ_ONCE(sc->sc_topology_stale) ||
		    (sc->sc_quiescing && cold == 0)) {
			ccb->ccb_cqe_flags = NVME_CQE_SC_INTERNAL_DEV_ERR;
			ccb->ccb_done(sc, ccb);
			return (NVME_CQE_SC_INTERNAL_DEV_ERR);
		}
	}
#endif
	memset(&state, 0, sizeof(state));
#ifdef NVME_MP_ENABLED
	ccb->ccb_timeout = ms;
#endif
	(*fill)(sc, ccb, &state.s);

	done = ccb->ccb_done;
	cookie = ccb->ccb_cookie;

	ccb->ccb_done = nvme_poll_done;
	ccb->ccb_cookie = &state;

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe) {
		mtx_enter(&sc->sc_intr_mtx);
		sc->sc_poll_active++;
		mtx_leave(&sc->sc_intr_mtx);
	}
#endif
	nvme_q_submit(sc, q, ccb, nvme_poll_fill);
	for (us = (int64_t)ms * 1000; ms == 0 || us > 0;
	    us -= NVME_TIMO_DELAYNS) {
#ifdef NVME_MP_ENABLED
		if (sc->sc_mpsafe) {
			if (READ_ONCE(state.complete))
				break;
		} else
#endif
		if (ISSET(state.c.flags, NVME_CQE_PHASE))
			break;
		rv = nvme_q_complete(sc, q);
#ifdef NVME_MP_ENABLED
		if (sc->sc_mpsafe) {
			/*
			 * Contended/unrelated CQ work must not spend elapsed
			 * budget.
			 */
			if (!READ_ONCE(state.complete))
				delay(NVME_TIMO_DELAYNS);
		} else
#endif
		if (rv == 0)
			delay(NVME_TIMO_DELAYNS);
		nvme_barrier(sc, NVME_CSTS, 4, BUS_SPACE_BARRIER_READ);
	}

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe) {
		if (!READ_ONCE(state.complete)) {
			/*
			 * Abort completion alone never releases the original
			 * command.
			 */
			nvme_recover(sc, ccb, ccb->ccb_generation);
		}
		membar_consumer();
		KASSERT(READ_ONCE(state.complete));
	}
#endif
	flags = ccb->ccb_cqe_flags & ~NVME_CQE_PHASE;
	ccb->ccb_cookie = cookie;
	ccb->ccb_done = done;
	done(sc, ccb);
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe) {
		mtx_enter(&sc->sc_intr_mtx);
		KASSERT(sc->sc_poll_active != 0);
		if (--sc->sc_poll_active == 0)
			wakeup(&sc->sc_poll_active);
		mtx_leave(&sc->sc_intr_mtx);
	}
#endif

	/* done() may recycle both xs and ccb immediately. */
	return (flags);
}

void
nvme_poll_fill(struct nvme_softc *sc, struct nvme_ccb *ccb, void *slot)
{
	struct nvme_sqe *sqe = slot;
	struct nvme_poll_state *state = ccb->ccb_cookie;

	*sqe = state->s;
}

void
nvme_poll_done(struct nvme_softc *sc, struct nvme_ccb *ccb)
{
	struct nvme_poll_state *state = ccb->ccb_cookie;

	state->c.flags = ccb->ccb_cqe_flags;
	SET(state->c.flags, NVME_CQE_PHASE);
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe) {
		if (state->sleeping) {
			mtx_enter(&sc->sc_intr_mtx);
			membar_producer();
			WRITE_ONCE(state->complete, 1);
			wakeup(state);
			mtx_leave(&sc->sc_intr_mtx);
		} else {
			membar_producer();
			WRITE_ONCE(state->complete, 1);
		}
	}
#endif
}

void
nvme_sqe_fill(struct nvme_softc *sc, struct nvme_ccb *ccb, void *slot)
{
	struct nvme_sqe *src = ccb->ccb_cookie;
	struct nvme_sqe *dst = slot;

	*dst = *src;
}

void
nvme_empty_done(struct nvme_softc *sc, struct nvme_ccb *ccb)
{
}

void
nvme_op_cq_done(struct nvme_softc *sc,
    struct nvme_queue *q, struct nvme_ccb *ccb)
{
	/* nop */
}

int
nvme_q_complete(struct nvme_softc *sc, struct nvme_queue *q)
{
	struct nvme_ccb *ccb, *ccbtmp;
	struct nvme_cqe *ring = NVME_DMA_KVA(q->q_cq_dmamem), *cqe;
	u_int32_t head;
	u_int16_t flags;
	struct nvme_ccb_list done_list;
#ifdef NVME_MP_ENABLED
	struct nvme_ccb_list poll_list;
#endif
	int rv = 0;

	if (!mtx_enter_try(&q->q_cq_mtx))
		return (-1);

	SIMPLEQ_INIT(&done_list);
#ifdef NVME_MP_ENABLED
	if (sc->sc_db_mtx != NULL)
		mtx_enter(sc->sc_db_mtx);
	SIMPLEQ_INIT(&poll_list);
#endif
	head = q->q_cq_head;

	nvme_dmamem_sync(sc, q->q_cq_dmamem, BUS_DMASYNC_POSTREAD);
	for (;;) {
		cqe = &ring[head];
		flags = lemtoh16(&cqe->flags);
		if ((flags & NVME_CQE_PHASE) != q->q_cq_phase)
			break;

		membar_consumer();

#ifdef NVME_MP_ENABLED
		if (sc->sc_mpsafe && (lemtoh16(&cqe->cid) >= sc->sc_nccbs ||
		    lemtoh16(&cqe->sqid) != q->q_id)) {
			nvme_recovery_request(sc, NVME_RECOVER_FAULT);
			/*
			 * A bad command or queue ID must never be used to
			 * access a CCB.
			 */
			break;
		}
#endif
		ccb = &sc->sc_ccbs[lemtoh16(&cqe->cid)];
#ifdef NVME_MP_ENABLED
		if (sc->sc_mpsafe) {
			mtx_enter(&ccb->ccb_home->q_state_mtx);
			if (!ccb->ccb_active || ccb->ccb_qid != q->q_id) {
				mtx_leave(&ccb->ccb_home->q_state_mtx);
				nvme_recovery_request(sc, NVME_RECOVER_FAULT);
				break;
			}
			if (sc->sc_ops->op_cq_invalidate != NULL &&
			    sc->sc_ops->op_cq_invalidate(sc, q, ccb) != 0) {
				mtx_leave(&ccb->ccb_home->q_state_mtx);
				nvme_recovery_request(sc, NVME_RECOVER_FAULT);
				break;
			}
			ccb->ccb_active = 0;
			mtx_leave(&ccb->ccb_home->q_state_mtx);
		}
#endif
#ifdef NVME_MP_ENABLED
		if (!sc->sc_mpsafe || sc->sc_ops->op_cq_invalidate == NULL)
#endif
			sc->sc_ops->op_cq_done(sc, q, ccb);
		ccb->ccb_cqe_flags = lemtoh16(&cqe->flags);
#ifdef NVME_MP_ENABLED
		ccb->ccb_cqe_result = lemtoh32(&cqe->cdw0);
#endif
#ifdef NVME_MP_ENABLED
		if (sc->sc_mpsafe && ccb->ccb_done == nvme_poll_done)
			SIMPLEQ_INSERT_TAIL(&poll_list, ccb, ccb_entry);
		else
#endif
			SIMPLEQ_INSERT_TAIL(&done_list, ccb, ccb_entry);

		if (++head >= q->q_entries) {
			head = 0;
			q->q_cq_phase ^= NVME_CQE_PHASE;
		}

		rv = 1;
	}
	nvme_dmamem_sync(sc, q->q_cq_dmamem, BUS_DMASYNC_PREREAD);

	if (rv) {
		nvme_write4(sc, q->q_cqhdbl, q->q_cq_head = head);
#ifdef NVME_MP_ENABLED
		if (sc->sc_db_mtx != NULL)
			nvme_barrier(sc, q->q_cqhdbl, 4, BUS_SPACE_BARRIER_WRITE);
#endif
	}
#ifdef NVME_MP_ENABLED
	if (sc->sc_db_mtx != NULL)
		mtx_leave(sc->sc_db_mtx);
#endif
	mtx_leave(&q->q_cq_mtx);

#ifdef NVME_MP_ENABLED
	/*
	 * Pollers are woken before callbacks that may need the kernel lock.
	 */
	SIMPLEQ_FOREACH_SAFE(ccb, &poll_list, ccb_entry, ccbtmp)
		ccb->ccb_done(sc, ccb);
#endif
	SIMPLEQ_FOREACH_SAFE(ccb, &done_list, ccb_entry, ccbtmp) {
		ccb->ccb_done(sc, ccb);
	}

	return (rv);
}

int
nvme_identify(struct nvme_softc *sc, u_int mpsmin)
{
	char sn[41], mn[81], fr[17];
	struct nvm_identify_controller *identify;
	struct nvme_dmamem *mem;
	struct nvme_ccb *ccb;
	int rv = 1;

	ccb = nvme_ccb_get(sc);
	if (ccb == NULL)
		panic("nvme_identify: nvme_ccb_get returned NULL");

	mem = nvme_dmamem_alloc(sc, sizeof(*identify));
	if (mem == NULL) {
		nvme_ccb_put(sc, ccb);
		return (1);
	}

	ccb->ccb_done = nvme_empty_done;
	ccb->ccb_cookie = mem;

	nvme_dmamem_sync(sc, mem, BUS_DMASYNC_PREREAD);
	rv = nvme_poll(sc, sc->sc_admin_q, ccb, nvme_fill_identify,
	    NVME_TIMO_IDENT);
	nvme_dmamem_sync(sc, mem, BUS_DMASYNC_POSTREAD);

	nvme_ccb_put(sc, ccb);

	if (rv != 0)
		goto done;

	identify = NVME_DMA_KVA(mem);

	scsi_strvis(sn, identify->sn, sizeof(identify->sn));
	scsi_strvis(mn, identify->mn, sizeof(identify->mn));
	scsi_strvis(fr, identify->fr, sizeof(identify->fr));

	printf("%s: %s, firmware %s, serial %s\n", DEVNAME(sc), mn, fr, sn);

	if (identify->mdts > 0) {
		/* The controller's exponent must fit before the shift. */
		sc->sc_mdts = NVME_MAXPHYS;
		if (identify->mdts < 32 && mpsmin < 32U - identify->mdts)
			sc->sc_mdts = MIN(sc->sc_mdts,
			    1U << (mpsmin + identify->mdts));
		sc->sc_max_prpl = sc->sc_mdts / sc->sc_mps;
	}

	sc->sc_nn = lemtoh32(&identify->nn);

	if (sc->sc_sqe_size == 0)
		sc->sc_sqe_size = sizeof(struct nvme_sqe);

	/*
	 * At least one Apple NVMe device presents a second, bogus disk that is
	 * inaccessible, so cap targets at 1.
	 *
	 * sd1 at scsibus1 targ 2 lun 0: <NVMe, APPLE SSD AP0512, 16.1> [..]
	 * sd1: 0MB, 4096 bytes/sector, 2 sectors
	 */
	if (sc->sc_nn > 1 &&
	    mn[0] == 'A' && mn[1] == 'P' && mn[2] == 'P' && mn[3] == 'L' &&
	    mn[4] == 'E')
		sc->sc_nn = 1;

	memcpy(&sc->sc_identify, identify, sizeof(sc->sc_identify));

done:
	nvme_dmamem_free(sc, mem);

	return (rv);
}

int
nvme_q_create(struct nvme_softc *sc, struct nvme_queue *q)
{
	struct nvme_sqe_q sqe;
	struct nvme_ccb *ccb;
	int rv;

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		ccb = sc->sc_admin_ccb;
	else
#endif
		ccb = nvme_ccb_get(sc);
	KASSERT(ccb != NULL);

	ccb->ccb_done = nvme_empty_done;
	ccb->ccb_cookie = &sqe;

	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = NVM_ADMIN_ADD_IOCQ;
	htolem64(&sqe.prp1, NVME_DMA_DVA(q->q_cq_dmamem));
	htolem16(&sqe.qsize, q->q_entries - 1);
	htolem16(&sqe.qid, q->q_id);
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		htolem16(&sqe.cqid, q->q_vector);
#endif
	sqe.qflags = NVM_SQE_Q_PC;
#ifdef NVME_MP_ENABLED
	if (!sc->sc_mpsafe || q != sc->sc_emerg_q)
#endif
		sqe.qflags |= NVM_SQE_CQ_IEN;

	rv = nvme_poll(sc, sc->sc_admin_q, ccb, nvme_sqe_fill, NVME_TIMO_QOP);
	if (rv != 0)
		goto fail;

	ccb->ccb_done = nvme_empty_done;
	ccb->ccb_cookie = &sqe;

	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = NVM_ADMIN_ADD_IOSQ;
	htolem64(&sqe.prp1, NVME_DMA_DVA(q->q_sq_dmamem));
	htolem16(&sqe.qsize, q->q_entries - 1);
	htolem16(&sqe.qid, q->q_id);
	htolem16(&sqe.cqid, q->q_id);
	sqe.qflags = NVM_SQE_Q_PC;

	rv = nvme_poll(sc, sc->sc_admin_q, ccb, nvme_sqe_fill, NVME_TIMO_QOP);
	if (rv != 0)
		goto fail;

fail:
#ifdef NVME_MP_ENABLED
	if (!sc->sc_mpsafe)
#endif
		nvme_ccb_put(sc, ccb);
	return (rv);
}

int
nvme_q_delete(struct nvme_softc *sc, struct nvme_queue *q)
{
	struct nvme_sqe_q sqe;
	struct nvme_ccb *ccb;
	int rv;

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		ccb = sc->sc_admin_ccb;
	else
#endif
		ccb = nvme_ccb_get(sc);
	KASSERT(ccb != NULL);

	ccb->ccb_done = nvme_empty_done;
	ccb->ccb_cookie = &sqe;

	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = NVM_ADMIN_DEL_IOSQ;
	htolem16(&sqe.qid, q->q_id);

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		rv = nvme_recovery_cmd(sc, (struct nvme_sqe *)&sqe);
	else
#endif
		rv = nvme_poll(sc, sc->sc_admin_q, ccb, nvme_sqe_fill, NVME_TIMO_QOP);
	if (rv != 0)
		goto fail;

	ccb->ccb_done = nvme_empty_done;
	ccb->ccb_cookie = &sqe;

	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = NVM_ADMIN_DEL_IOCQ;
	htolem16(&sqe.qid, q->q_id);

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		rv = nvme_recovery_cmd(sc, (struct nvme_sqe *)&sqe);
	else
#endif
		rv = nvme_poll(sc, sc->sc_admin_q, ccb, nvme_sqe_fill, NVME_TIMO_QOP);

fail:
#ifdef NVME_MP_ENABLED
	if (!sc->sc_mpsafe)
#endif
		nvme_ccb_put(sc, ccb);
	return (rv);
}

void
nvme_fill_identify(struct nvme_softc *sc, struct nvme_ccb *ccb, void *slot)
{
	struct nvme_sqe *sqe = slot;
	struct nvme_dmamem *mem = ccb->ccb_cookie;

	sqe->opcode = NVM_ADMIN_IDENTIFY;
	htolem64(&sqe->entry.prp[0], NVME_DMA_DVA(mem));
	htolem32(&sqe->cdw10, 1);
}

#ifdef NVME_MP_ENABLED
static int
nvme_dmamap_ok(struct nvme_softc *sc, bus_dmamap_t map)
{
	if (sc->sc_ops->op_dmamap_ok != NULL)
		return sc->sc_ops->op_dmamap_ok(map);
	return bus_dmamap_mpsafe(sc->sc_dmat, map) &&
	    bus_dmamap_nobounce(sc->sc_dmat, map);
}
#endif

int
nvme_ccbs_alloc(struct nvme_softc *sc, u_int nccbs)
{
	struct nvme_ccb *ccb;
	bus_addr_t off;
	u_int64_t *prpl;
	u_int i;

#ifdef UPC
	/*
	 * All maps must support this operation before SCSI can use the pools.
	 */
	SET(sc->sc_iopool.flags, SCSI_IOPOOL_UNMAPPED);
#ifdef NVME_MP_ENABLED
	/* The dump bounce buffer requires a virtual data address. */
	if (sc->sc_mpsafe && sc->sc_ops->op_dump_start != NULL)
		CLR(sc->sc_iopool.flags, SCSI_IOPOOL_UNMAPPED);
#endif
#endif
	sc->sc_ccbs = mallocarray(nccbs, sizeof(*ccb), M_DEVBUF,
	    M_WAITOK | M_CANFAIL | M_ZERO);
	if (sc->sc_ccbs == NULL)
		return (1);

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe) {
		KASSERT(sc->sc_xfers == NULL);
		/*
		 * Cold autoconfiguration cannot sleep to provision this
		 * reserve.
		 */
		sc->sc_xfers = mallocarray(nccbs, sizeof(*sc->sc_xfers),
		    M_DEVBUF, (cold ? M_NOWAIT : M_WAITOK) | M_CANFAIL);
		if (sc->sc_xfers == NULL)
			goto free_ccbs;
	}
#endif
	sc->sc_ccb_prpls = nvme_dmamem_alloc(sc,
	    sizeof(*prpl) * sc->sc_max_prpl * nccbs);
	if (sc->sc_ccb_prpls == NULL)
		goto free_ccbs;

	prpl = NVME_DMA_KVA(sc->sc_ccb_prpls);
	off = 0;

	for (i = 0; i < nccbs; i++) {
		ccb = &sc->sc_ccbs[i];

		if (bus_dmamap_create(sc->sc_dmat, sc->sc_mdts,
		    sc->sc_max_prpl + 1, /* we get a free prp in the sqe */
		    sc->sc_mps, sc->sc_mps,
		    BUS_DMA_WAITOK | BUS_DMA_ALLOCNOW | BUS_DMA_64BIT,
		    &ccb->ccb_dmamap) != 0)
			goto free_maps;
#ifdef NVME_MP_ENABLED
		if (sc->sc_mpsafe && !nvme_dmamap_ok(sc, ccb->ccb_dmamap))
			goto free_maps; /* includes the current unqueued map */
#endif

#ifdef UPC
		if (!bus_dmamap_pages_supported(sc->sc_dmat, ccb->ccb_dmamap))
			CLR(sc->sc_iopool.flags, SCSI_IOPOOL_UNMAPPED);
#endif
		ccb->ccb_id = i;
#ifdef NVME_MP_ENABLED
		ccb->ccb_active = ccb->ccb_generation = ccb->ccb_timeout = 0;
		ccb->ccb_deadline = 0;
		ccb->ccb_qid = 0;
		ccb->ccb_replay = ccb->ccb_retries = 0;
		ccb->ccb_home = sc->sc_admin_q;
		if (sc->sc_mpsafe)
			SIMPLEQ_INSERT_TAIL(&sc->sc_admin_q->q_ccbs, ccb,
			    ccb_queue_entry);
#endif
		ccb->ccb_prpl = prpl;
		ccb->ccb_prpl_off = off;
		ccb->ccb_prpl_dva = NVME_DMA_DVA(sc->sc_ccb_prpls) + off;

		SIMPLEQ_INSERT_TAIL(&sc->sc_ccb_list, ccb, ccb_entry);

		prpl += sc->sc_max_prpl;
		off += sizeof(*prpl) * sc->sc_max_prpl;
	}

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		sc->sc_nccbs = nccbs;
#endif
	return (0);

free_maps:
	nvme_ccbs_free(sc, nccbs);
	return (1);

free_ccbs:
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe && sc->sc_xfers != NULL) {
		free(sc->sc_xfers, M_DEVBUF, nccbs * sizeof(*sc->sc_xfers));
		sc->sc_xfers = NULL;
	}
	sc->sc_nccbs = 0;
#endif
	free(sc->sc_ccbs, M_DEVBUF, nccbs * sizeof(*ccb));
	sc->sc_ccbs = NULL;
	return (1);
}

#ifdef NVME_MP_ENABLED
static struct scsi_xfer *
nvme_ccb_xs(void *cookie, void *io)
{
	struct nvme_softc *sc = cookie;
	struct nvme_ccb *ccb = io;

	KASSERT(sc->sc_mpsafe && sc->sc_xfers != NULL);
	KASSERT(ccb->ccb_id < sc->sc_nccbs);
	return &sc->sc_xfers[ccb->ccb_id];
}
#endif

#ifdef NVME_MP_ENABLED
static void *
nvme_lane_get(void *cookie)
{
	struct nvme_queue *q = cookie;
	struct nvme_ccb *ccb;

	mtx_enter(&q->q_state_mtx);
	ccb = SIMPLEQ_FIRST(&q->q_ccb_free);
	if (ccb != NULL) {
		SIMPLEQ_REMOVE_HEAD(&q->q_ccb_free, ccb_entry);
		KASSERT(ccb->ccb_home == q && !ccb->ccb_active && !ccb->ccb_replay);
		ccb->ccb_retries = 0;
	}
	mtx_leave(&q->q_state_mtx);
	return ccb;
}

static void
nvme_lane_put(void *cookie, void *io)
{
	struct nvme_queue *q = cookie;
	struct nvme_ccb *ccb = io;

	KASSERT(ccb->ccb_home == q);
	nvme_ccb_put(q->q_sc, io);
}

static struct scsi_xfer *
nvme_lane_xs(void *cookie, void *io)
{
	struct nvme_queue *q = cookie;

	return nvme_ccb_xs(q->q_sc, io);
}

static struct scsi_iopool *
nvme_lane_pool(void *cookie, u_int lane)
{
	struct nvme_softc *sc = cookie;

	KASSERT(lane < sc->sc_nioq);
	return lane == 0 ? &sc->sc_iopool : &sc->sc_ioq[lane]->q_iopool;
}

static u_int
nvme_lane_select(void *cookie)
{
	return nvme_ioq_select(cookie)->q_vector;
}
#endif

void *
nvme_ccb_get(void *cookie)
{
	struct nvme_softc *sc = cookie;
	struct nvme_ccb *ccb;
#ifdef NVME_MP_ENABLED
	struct nvme_queue *q;

	if (sc->sc_mpsafe && sc->sc_ccb_sharded) {
		/*
		 * Control commands use lane zero. Each lane has its own
		 * credits.
		 */
		q = sc->sc_ioq[0];
		return nvme_lane_get(q);
	}
#endif
	mtx_enter(&sc->sc_ccb_mtx);
	ccb = SIMPLEQ_FIRST(&sc->sc_ccb_list);
	if (ccb != NULL)
		SIMPLEQ_REMOVE_HEAD(&sc->sc_ccb_list, ccb_entry);
	mtx_leave(&sc->sc_ccb_mtx);
	return (ccb);
}

void
nvme_ccb_put(void *cookie, void *io)
{
	struct nvme_softc *sc = cookie;
	struct nvme_ccb *ccb = io;
#ifdef NVME_MP_ENABLED
	struct nvme_queue *q;

	if (sc->sc_mpsafe && sc->sc_ccb_sharded) {
		q = ccb->ccb_home;
		mtx_enter(&q->q_state_mtx);
		KASSERT(!ccb->ccb_active && !ccb->ccb_replay);
		SIMPLEQ_INSERT_HEAD(&q->q_ccb_free, ccb, ccb_entry);
		mtx_leave(&q->q_state_mtx);
		return;
	}
#endif
	mtx_enter(&sc->sc_ccb_mtx);
	SIMPLEQ_INSERT_HEAD(&sc->sc_ccb_list, ccb, ccb_entry);
	mtx_leave(&sc->sc_ccb_mtx);
}

void
nvme_ccbs_free(struct nvme_softc *sc, unsigned int nccbs)
{
	struct nvme_ccb *ccb;

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe) {
		u_int i;

		/*
		 * ccb_home may point to a freed queue and must not be
		 * dereferenced.
		 */
		for (i = 0; i < nccbs; i++) {
			ccb = &sc->sc_ccbs[i];
			if (ccb->ccb_dmamap != NULL)
				bus_dmamap_destroy(sc->sc_dmat, ccb->ccb_dmamap);
		}
		SIMPLEQ_INIT(&sc->sc_ccb_list);
		if (sc->sc_admin_q != NULL)
			SIMPLEQ_INIT(&sc->sc_admin_q->q_ccbs);
		sc->sc_ccb_sharded = 0;
	} else
#endif
	while ((ccb = SIMPLEQ_FIRST(&sc->sc_ccb_list)) != NULL) {
		SIMPLEQ_REMOVE_HEAD(&sc->sc_ccb_list, ccb_entry);
		bus_dmamap_destroy(sc->sc_dmat, ccb->ccb_dmamap);
	}

	nvme_dmamem_free(sc, sc->sc_ccb_prpls);
	free(sc->sc_ccbs, M_DEVBUF, nccbs * sizeof(*ccb));
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe) {
		free(sc->sc_xfers, M_DEVBUF, nccbs * sizeof(*sc->sc_xfers));
		sc->sc_xfers = NULL;
		sc->sc_ccbs = NULL;
		sc->sc_nccbs = 0;
		sc->sc_ccb_prpls = NULL;
	}
#endif
}

struct nvme_queue *
nvme_q_alloc(struct nvme_softc *sc, u_int16_t id, u_int entries, u_int dstrd)
{
	struct nvme_queue *q;

	q = malloc(sizeof(*q), M_DEVBUF, M_WAITOK | M_CANFAIL);
	if (q == NULL)
		return (NULL);

	q->q_sq_dmamem = nvme_dmamem_alloc(sc,
	    (id == NVME_ADMIN_Q ? sizeof(struct nvme_sqe) : sc->sc_sqe_size) *
	    entries);
	if (q->q_sq_dmamem == NULL)
		goto free;

	q->q_cq_dmamem = nvme_dmamem_alloc(sc,
	    sizeof(struct nvme_cqe) * entries);
	if (q->q_cq_dmamem == NULL)
		goto free_sq;

	memset(NVME_DMA_KVA(q->q_sq_dmamem), 0, NVME_DMA_LEN(q->q_sq_dmamem));
	memset(NVME_DMA_KVA(q->q_cq_dmamem), 0, NVME_DMA_LEN(q->q_cq_dmamem));

	mtx_init(&q->q_sq_mtx, IPL_BIO);
	mtx_init(&q->q_cq_mtx, IPL_BIO);
	q->q_sqtdbl = NVME_SQTDBL(id, dstrd);
	q->q_cqhdbl = NVME_CQHDBL(id, dstrd);

	q->q_id = id;
#ifdef NVME_MP_ENABLED
	q->q_vector = 0;
	mtx_init(&q->q_state_mtx, IPL_BIO);
	SIMPLEQ_INIT(&q->q_ccbs);
	SIMPLEQ_INIT(&q->q_ccb_free);
#endif
	q->q_entries = entries;
	q->q_sq_tail = 0;
	q->q_cq_head = 0;
	q->q_cq_phase = NVME_CQE_PHASE;

	if (sc->sc_ops->op_q_alloc != NULL) {
		if (sc->sc_ops->op_q_alloc(sc, q) != 0)
			goto free_cq;
	}

	nvme_dmamem_sync(sc, q->q_sq_dmamem, BUS_DMASYNC_PREWRITE);
	nvme_dmamem_sync(sc, q->q_cq_dmamem, BUS_DMASYNC_PREREAD);

	return (q);

free_cq:
	nvme_dmamem_free(sc, q->q_cq_dmamem);
free_sq:
	nvme_dmamem_free(sc, q->q_sq_dmamem);
free:
	free(q, M_DEVBUF, sizeof *q);

	return (NULL);
}

int
nvme_q_reset(struct nvme_softc *sc, struct nvme_queue *q)
{
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe) {
		/*
		 * Once RDY clears and handlers have drained, the rings are
		 * synchronized for CPU access before being cleared.
		 */
		nvme_dmamem_sync(sc, q->q_cq_dmamem, BUS_DMASYNC_POSTREAD);
		nvme_dmamem_sync(sc, q->q_sq_dmamem, BUS_DMASYNC_POSTWRITE);
	}
#endif
	memset(NVME_DMA_KVA(q->q_sq_dmamem), 0, NVME_DMA_LEN(q->q_sq_dmamem));
	memset(NVME_DMA_KVA(q->q_cq_dmamem), 0, NVME_DMA_LEN(q->q_cq_dmamem));

	q->q_sq_tail = 0;
	q->q_cq_head = 0;
	q->q_cq_phase = NVME_CQE_PHASE;

	nvme_dmamem_sync(sc, q->q_sq_dmamem, BUS_DMASYNC_PREWRITE);
	nvme_dmamem_sync(sc, q->q_cq_dmamem, BUS_DMASYNC_PREREAD);

	return (0);
}

void
nvme_q_free(struct nvme_softc *sc, struct nvme_queue *q)
{
	nvme_dmamem_sync(sc, q->q_cq_dmamem, BUS_DMASYNC_POSTREAD);
	nvme_dmamem_sync(sc, q->q_sq_dmamem, BUS_DMASYNC_POSTWRITE);

	if (sc->sc_ops->op_q_free != NULL)
		sc->sc_ops->op_q_free(sc, q);

	nvme_dmamem_free(sc, q->q_cq_dmamem);
	nvme_dmamem_free(sc, q->q_sq_dmamem);
	free(q, M_DEVBUF, sizeof *q);
}

int
nvme_intr(void *xsc)
{
	struct nvme_softc *sc = xsc;
	int a, b;

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe && !nvme_intr_enter(sc, 0, 0))
		return (0);
#endif
	a = nvme_q_complete(sc, sc->sc_q);
	b = nvme_q_complete(sc, sc->sc_admin_q);
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe) {
		if (a == 0 && b == 0) {
			u_int32_t csts = nvme_read4(sc, NVME_CSTS);

			if (csts == 0xffffffff || ISSET(csts, NVME_CSTS_CFS))
				nvme_recovery_request(sc, NVME_RECOVER_FAULT);
		}
		nvme_intr_leave(sc, 0, 0);
	}
#endif
	return (a > 0 || b > 0 ? 1 : (a < 0 || b < 0 ? -1 : 0));
}

int
nvme_intr_intx(void *xsc)
{
	struct nvme_softc *sc = xsc;
	int rv;
#ifdef NVME_MP_ENABLED
	int a, b;

	if (sc->sc_mpsafe) {
		if (!nvme_intr_enter(sc, 0, 1))
			return (0);
		a = nvme_q_complete(sc, sc->sc_q);
		b = nvme_q_complete(sc, sc->sc_admin_q);
		if (a == 0 && b == 0) {
			u_int32_t csts = nvme_read4(sc, NVME_CSTS);

			if (csts == 0xffffffff || ISSET(csts, NVME_CSTS_CFS))
				nvme_recovery_request(sc, NVME_RECOVER_FAULT);
		}
		nvme_intr_leave(sc, 0, 1);
		return (a > 0 || b > 0 ? 1 : (a < 0 || b < 0 ? -1 : 0));
	}
#endif
	nvme_write4(sc, NVME_INTMS, 1);
	rv = nvme_intr(sc);
	nvme_write4(sc, NVME_INTMC, 1);
	return (rv);
}

#ifdef NVME_MP_ENABLED
/*
 * PCI can offer more queues than the controller grants. Negotiation uses the
 * bootstrap CCBs before data maps, PRPs and SCSI transfers are allocated. Each
 * credit reserves a slot in its queue. One unused ring entry distinguishes a
 * full ring from an empty one.
 */
int
nvme_ioq_configure(struct nvme_softc *sc, u_int64_t cap)
{
	int error;

	CTASSERT(NVME_MAX_IO_QUEUES * NVME_IOQ_CCBS + 2 <= 0x10000);
	KASSERT(sc->sc_mpsafe && !sc->sc_ccb_sharded && sc->sc_q == NULL);
	KASSERT(sc->sc_admin_ccb == NULL);

	sc->sc_ioq_entries = MIN(NVME_IOQ_ENTRIES, NVME_CAP_MQES(cap));
	if (sc->sc_fixed_qentries != 0) {
		sc->sc_ioq_entries = MIN(sc->sc_ioq_entries, sc->sc_fixed_qentries);
		/* A single linear I/O queue indexes its SQ by global CID. */
		return sc->sc_ioq_entries < sc->sc_openings + 1;
	}
	if (sc->sc_ioq_entries < 2)
		return (1);
	sc->sc_admin_ccb = nvme_ccb_get(sc);
	KASSERT(sc->sc_admin_ccb != NULL);
	error = nvme_queue_negotiate(sc, 0);
	nvme_ccb_put(sc, sc->sc_admin_ccb);
	sc->sc_admin_ccb = NULL;
	if (error != 0)
		return (1);
	sc->sc_openings = sc->sc_nioq *
	    MIN(NVME_IOQ_CCBS, sc->sc_ioq_entries - 1);
	return (0);
}

/* A reset preserves the queue numbers and their command credits. */
int
nvme_ioq_alloc(struct nvme_softc *sc)
{
	u_int i;

	KASSERT(sc->sc_nioq > 0 && sc->sc_nioq <= NVME_MAX_IO_QUEUES);

	for (i = 0; i < sc->sc_nioq; i++) {
		sc->sc_ioq[i] = nvme_q_alloc(sc, i + 1,
		    sc->sc_ioq_entries, sc->sc_dstrd);
		if (sc->sc_ioq[i] == NULL)
			/*
			 * earlier queues are released only after the controller
			 * is disabled
			 */
			return (1);
		sc->sc_ioq[i]->q_vector = i;
		if (i == 0)
			sc->sc_q = sc->sc_ioq[0];
	}
	return (0);
}

int
nvme_ioq_create(struct nvme_softc *sc, int recovery)
{
	u_int i;

	for (i = 0; i < sc->sc_nioq; i++) {
		if (recovery ? nvme_recovery_q_create(sc, sc->sc_ioq[i]) != 0 :
		    nvme_q_create(sc, sc->sc_ioq[i]) != 0)
			return (1);
	}
	return (0);
}

int
nvme_ioq_reset(struct nvme_softc *sc)
{
	u_int i;

	for (i = 0; i < sc->sc_nioq; i++) {
		if (nvme_q_reset(sc, sc->sc_ioq[i]) != 0)
			return (1);
	}
	return (0);
}

int
nvme_ioq_delete(struct nvme_softc *sc)
{
	u_int i;

	for (i = 0; i < sc->sc_nioq; i++) {
		if (nvme_q_delete(sc, sc->sc_ioq[i]) != 0)
			return (1); /* caller disables every queue on failure */
	}
	return (0);
}

int
nvme_ioq_complete(struct nvme_softc *sc)
{
	u_int i;
	int done, rv = 0;

	for (i = 0; i < sc->sc_nioq; i++) {
		done = nvme_q_complete(sc, sc->sc_ioq[i]);
		if (done > 0)
			rv = 1;
		else if (done < 0 && rv == 0)
			rv = -1;
	}
	return (rv);
}

void
nvme_ioq_free(struct nvme_softc *sc)
{
	u_int i;

	/*
	 * PCI retains the interrupt contexts in its softc and drains handlers
	 * before freeing queues.
	 */
	if (sc->sc_queue_irq_teardown != NULL)
		sc->sc_queue_irq_teardown(sc);
	for (i = 0; i < sc->sc_nioq; i++) {
		if (sc->sc_ioq[i] != NULL)
			nvme_q_free(sc, sc->sc_ioq[i]);
		sc->sc_ioq[i] = NULL;
	}
	sc->sc_q = NULL;
}

struct nvme_queue *
nvme_ioq_select(struct nvme_softc *sc)
{
	u_int index = 0;

#ifdef __HAVE_MPSTORAGE_CPU_TOPOLOGY
	u_int cpu = cpu_number();

	/* CPU can change before this sample. The chosen queue remains valid. */
	if (sc->sc_cpumap != NULL && cpu < sc->sc_cpumap_count)
		index = sc->sc_cpumap[cpu];
#endif
	KASSERT(index < sc->sc_nioq);
	return (sc->sc_ioq[index]);
}

/* PCI keeps the vector context valid even when the queue array is freed. */
int
nvme_intr_queue(struct nvme_softc *sc, u_int index)
{
	u_int32_t csts;
	int rv;

	KASSERT(index > 0 && index < NVME_MAX_IO_QUEUES);

	if (!nvme_intr_enter(sc, index, 0))
		return (0);
	KASSERT(index < sc->sc_nioq);
	rv = nvme_q_complete(sc, sc->sc_ioq[index]);

	/* Productive and contended CQs need no PCIe register read. */
	if (rv == 0) {
		csts = nvme_read4(sc, NVME_CSTS);
		if (csts == 0xffffffff || ISSET(csts, NVME_CSTS_CFS))
			nvme_recovery_request(sc, NVME_RECOVER_FAULT);
	}
	nvme_intr_leave(sc, index, 0);
	return (rv);
}

/* MSI-X uses the permanently mapped PCI table, never NVMe INTMS/INTMC. */
void
nvme_intr_mask(struct nvme_softc *sc, int mask)
{
	if (sc->sc_intr_mask_fn != NULL)
		sc->sc_intr_mask_fn(sc, mask);
	else {
		nvme_write4(sc, mask ? NVME_INTMS : NVME_INTMC, sc->sc_intr_mask);
		(void)nvme_read4(sc, mask ? NVME_INTMS : NVME_INTMC);
	}
}

/*
 * This state is initialized with interrupts blocked, before
 * establishing the interrupt.
 */
void
nvme_mpsafe_init(struct nvme_softc *sc)
{
	u_int i;

	mtx_init(&sc->sc_intr_mtx, IPL_BIO);
	for (i = 0; i < NVME_MAX_IO_QUEUES; i++)
		mtx_init(&sc->sc_gate[i].ng_mtx, IPL_BIO);
	sc->sc_nioq = 1;
	sc->sc_intr_mask = 1;
	sc->sc_xfers = NULL;
	timeout_set(&sc->sc_watchdog, nvme_watchdog, sc);
	task_set(&sc->sc_recovery_task, nvme_recovery_task, sc);
	task_set(&sc->sc_aer_task, nvme_aer_task, sc);

	/*
	 * Every vector is closed before the first interrupt handler is
	 * established.
	 */
	nvme_intr_mask(sc, 1);
	sc->sc_mpsafe = 1;
}

int
nvme_intr_start(struct nvme_softc *sc)
{
	u_int i;

	KERNEL_ASSERT_LOCKED();

	mtx_enter(&sc->sc_intr_mtx);
	if (sc->sc_recovery_reasons != 0 || sc->sc_topology_stale ||
	    sc->sc_emergency || sc->sc_stopping || sc->sc_detaching) {
		mtx_leave(&sc->sc_intr_mtx);
		return (0);
	}
	KASSERT(!sc->sc_dead && !sc->sc_frozen);
	for (i = 0; i < sc->sc_nioq; i++) {
		mtx_enter(&sc->sc_gate[i].ng_mtx);
		KASSERT(sc->sc_gate[i].ng_intr_active == 0 &&
		    sc->sc_gate[i].ng_submit_active == 0);
		mtx_leave(&sc->sc_gate[i].ng_mtx);
	}

	/* The fault check and queue restart share sc_intr_mtx. */
	membar_producer();
	WRITE_ONCE(sc->sc_intr_enabled, 1);
	nvme_intr_mask(sc, 0);
	mtx_leave(&sc->sc_intr_mtx);

	/*
	 * A previously delivered edge may have been rejected before masking,
	 * leaving completions on the ring.
	 */
	for (i = 0; i < sc->sc_nioq; i++) {
		if (!nvme_intr_enter(sc, i, 0))
			break;
		nvme_q_complete(sc, sc->sc_ioq[i]);
		if (i == 0)
			nvme_q_complete(sc, sc->sc_admin_q);
		nvme_intr_leave(sc, i, 0);
	}
	return (READ_ONCE(sc->sc_intr_enabled) != 0);
}

int
nvme_intr_stop(struct nvme_softc *sc)
{
	struct nvme_gate *gate;
	u_int active, i, lane;
#ifdef MULTIPROCESSOR
	int depth = 0;
#endif

	if (panicstr != NULL || db_active)
		return (1);
#ifdef __HAVE_MPSTORAGE_CPU_TOPOLOGY
	if (cold && curcpu()->ci_idepth != 0)
		return (1);
#endif
	KERNEL_ASSERT_LOCKED();
	mtx_enter(&sc->sc_intr_mtx);
	WRITE_ONCE(sc->sc_intr_enabled, 0);
	nvme_intr_mask(sc, 1);
	mtx_leave(&sc->sc_intr_mtx);

	/*
	 * Clearing sc_intr_enabled prevents new users. Under each lane's
	 * ng_mtx, a caller that saw the old value has already incremented its
	 * count. The drain waits for that count. Drop SQ, CQ and controller
	 * locks before waiting for callbacks or the kernel lock.
	 */
	for (lane = 0; lane < sc->sc_nioq; lane++) {
		gate = &sc->sc_gate[lane];
		mtx_enter(&gate->ng_mtx);
		while (gate->ng_intr_active != 0 || gate->ng_submit_active != 0) {
			if (cold) {
				mtx_leave(&gate->ng_mtx);
#ifdef MULTIPROCESSOR
				depth = __mp_release_all(&kernel_lock);
#endif
				for (i = 0; i < NVME_TIMO_QOP; i++) {
					mtx_enter(&gate->ng_mtx);
					active = gate->ng_intr_active != 0 ||
					    gate->ng_submit_active != 0;
					mtx_leave(&gate->ng_mtx);
					if (active == 0)
						break;
					delay(1000);
				}
#ifdef MULTIPROCESSOR
				__mp_acquire_count(&kernel_lock, depth);
#endif
				if (active != 0)
					return (1);
				mtx_enter(&gate->ng_mtx);
				continue;
			}
			msleep_nsec(gate, &gate->ng_mtx, PRIBIO,
			    "nvmeintr", INFSLP);
		}
		mtx_leave(&gate->ng_mtx);
	}
	return (0);
}

int
nvme_intr_enter(struct nvme_softc *sc, u_int lane, int intx)
{
	struct nvme_gate *gate = &sc->sc_gate[lane];

	if (READ_ONCE(sc->sc_emergency))
		return (0);
	mtx_enter(&gate->ng_mtx);
	if (!READ_ONCE(sc->sc_intr_enabled)) {
		mtx_leave(&gate->ng_mtx);
		return (0);
	}
	membar_consumer();
	gate->ng_intr_active++;
	mtx_leave(&gate->ng_mtx);
	if (intx) {
		mtx_enter(&sc->sc_intr_mtx);
		nvme_intr_mask(sc, 1);
		mtx_leave(&sc->sc_intr_mtx);
	}
	return (1);
}

void
nvme_intr_leave(struct nvme_softc *sc, u_int lane, int intx)
{
	struct nvme_gate *gate = &sc->sc_gate[lane];

	if (intx) {
		mtx_enter(&sc->sc_intr_mtx);
		if (sc->sc_intr_enabled)
			nvme_intr_mask(sc, 0);
		mtx_leave(&sc->sc_intr_mtx);
	}
	mtx_enter(&gate->ng_mtx);
	KASSERT(gate->ng_intr_active != 0);
	if (--gate->ng_intr_active == 0 && !READ_ONCE(sc->sc_intr_enabled))
		wakeup(gate);
	mtx_leave(&gate->ng_mtx);
}

/*
 * Interrupts and asynchronous submissions start after attach or resume has
 * initialized all queues. Both remain enabled for the VFS flush after QUIESCE.
 * Stop excludes new submitters and waits for DMA setup before disabling the
 * controller or examining CCBs.
 */
int
nvme_submit_enter(struct nvme_softc *sc, u_int lane)
{
	struct nvme_gate *gate = &sc->sc_gate[lane];

	if (READ_ONCE(sc->sc_emergency))
		return (0);
	mtx_enter(&gate->ng_mtx);
	if (!READ_ONCE(sc->sc_intr_enabled)) {
		mtx_leave(&gate->ng_mtx);
		return (0);
	}
	membar_consumer();
	gate->ng_submit_active++;
	mtx_leave(&gate->ng_mtx);
	return (1);
}

void
nvme_submit_leave(struct nvme_softc *sc, u_int lane)
{
	struct nvme_gate *gate = &sc->sc_gate[lane];

	mtx_enter(&gate->ng_mtx);
	KASSERT(gate->ng_submit_active != 0);
	if (--gate->ng_submit_active == 0 && !READ_ONCE(sc->sc_intr_enabled))
		wakeup(gate);
	mtx_leave(&gate->ng_mtx);
}

/* Caller holds sc_intr_mtx. The pool never calls a backend under pool->mtx. */
void
nvme_dispatch_block(struct nvme_softc *sc)
{
	MUTEX_ASSERT_LOCKED(&sc->sc_intr_mtx);

	if (!sc->sc_pool_blocked) {
		u_int i;

		scsi_iopool_block(&sc->sc_iopool);
		for (i = 1; i < sc->sc_iopool.io_nlanes; i++)
			scsi_iopool_block(&sc->sc_ioq[i]->q_iopool);
		sc->sc_pool_blocked = 1;
	}
}

void
nvme_dispatch_pause(struct nvme_softc *sc)
{
	u_int i;

	KERNEL_ASSERT_LOCKED();

	mtx_enter(&sc->sc_intr_mtx);
	nvme_dispatch_block(sc);
	mtx_leave(&sc->sc_intr_mtx);
	scsi_iopool_barrier(&sc->sc_iopool);
	for (i = 1; i < sc->sc_iopool.io_nlanes; i++)
		scsi_iopool_barrier(&sc->sc_ioq[i]->q_iopool);
}

void
nvme_dispatch_resume(struct nvme_softc *sc)
{
	u_int blocked, i;

	KERNEL_ASSERT_LOCKED();

	mtx_enter(&sc->sc_intr_mtx);
	blocked = sc->sc_pool_blocked;
	if (!sc->sc_dead && !sc->sc_intr_enabled &&
	    (sc->sc_recovery_reasons != 0 || sc->sc_recovering))
		blocked = 0;
	else
		sc->sc_pool_blocked = 0;
	mtx_leave(&sc->sc_intr_mtx);

	/*
	 * A new IRQ blocker may race. Its independent pool count remains held.
	 */
	if (blocked) {
		scsi_iopool_resume(&sc->sc_iopool);
		for (i = 1; i < sc->sc_iopool.io_nlanes; i++)
			scsi_iopool_resume(&sc->sc_ioq[i]->q_iopool);
	}
}

void
nvme_mpsafe_fail(struct nvme_softc *sc)
{
	KERNEL_ASSERT_LOCKED();

	sc->sc_dead = 1;
	nvme_dispatch_pause(sc);
	if (nvme_intr_stop(sc) != 0 || nvme_disable(sc) != 0)
		panic("%s: timed out with DMA ownership unresolved", DEVNAME(sc));

	sc->sc_emerg_ready = 0;
	nvme_retire(sc);

	/* A dead controller must wake credit waiters so they can unwind. */
	nvme_dispatch_resume(sc);
}

/*
 * Waiting for tasks and interrupt handlers can drop the kernel lock before
 * reset starts. Count waiters so detach cannot free the softc. Serialize
 * activation and freeze operations with each other independently of recovery.
 */
int
nvme_lifecycle_enter(struct nvme_softc *sc)
{
	KERNEL_ASSERT_LOCKED();

	if (sc->sc_detaching)
		return (0);

	sc->sc_lifecycle_users++;
	while (sc->sc_lifecycle_active && !sc->sc_detaching) {
		if (cold)
			break;
		tsleep_nsec(&sc->sc_lifecycle_active, PRIBIO, "nvmeact", INFSLP);
	}
	if (sc->sc_detaching || sc->sc_lifecycle_active) {
		if (--sc->sc_lifecycle_users == 0)
			wakeup(&sc->sc_lifecycle_users);
		return (0);
	}

	sc->sc_lifecycle_active = 1;
	return (1);
}

void
nvme_lifecycle_leave(struct nvme_softc *sc)
{
	KERNEL_ASSERT_LOCKED();
	KASSERT(sc->sc_lifecycle_active && sc->sc_lifecycle_users != 0);

	sc->sc_lifecycle_active = 0;
	wakeup(&sc->sc_lifecycle_active);
	if (--sc->sc_lifecycle_users == 0)
		wakeup(&sc->sc_lifecycle_users);
}

int
nvme_mpsafe_resume(struct nvme_softc *sc)
{
	u_int32_t csts;
	u_int reasons;
	int error = 1, owned = 0;

	if (panicstr != NULL || db_active || sc->sc_emergency ||
	    sc->sc_detaching || READ_ONCE(sc->sc_topology_stale))
		return (1);

	KERNEL_ASSERT_LOCKED();
	if (cold && !sc->sc_frozen)
		return (1);
	if (!nvme_lifecycle_enter(sc))
		return (1);

	sc->sc_quiescing = sc->sc_stopping = 1;
	if (!cold) {
		nvme_aer_stop(sc);
		mtx_enter(&sc->sc_intr_mtx);
		sc->sc_watchdog_enabled = 0;
		mtx_leave(&sc->sc_intr_mtx);
		timeout_del_barrier(&sc->sc_watchdog);
		taskq_del_barrier(systq, &sc->sc_recovery_task);
	}
	while (sc->sc_recovering) {
		if (cold)
			goto out;
		tsleep_nsec(&sc->sc_recovering, PRIBIO, "nvmerecov", INFSLP);
	}

	/* A removed queued task never ran its pending-bit epilogue. */
	mtx_enter(&sc->sc_intr_mtx);
	sc->sc_recovery_pending = 0;
	mtx_leave(&sc->sc_intr_mtx);
	if (sc->sc_detaching)
		goto out;

	sc->sc_recovering = owned = 1;
	if (!cold)
		nvme_dispatch_pause(sc);
	if (nvme_intr_stop(sc) != 0)
		goto out;
	mtx_enter(&sc->sc_intr_mtx);
	if (sc->sc_poll_active != 0) {
		mtx_leave(&sc->sc_intr_mtx);
		goto out; /* QUIESCE must have drained the runtime handlers */
	}
	mtx_leave(&sc->sc_intr_mtx);

	if (nvme_disable(sc) != 0)
		goto out; /* keep DMA storage for outstanding commands */
	sc->sc_dead = 1;
	sc->sc_emerg_ready = 0;
	nvme_retire(sc);
	mtx_enter(&sc->sc_intr_mtx);
	sc->sc_recovery_reasons = 0; /* entries from the disabled queue only */
	mtx_leave(&sc->sc_intr_mtx);

	nvme_q_reset(sc, sc->sc_admin_q);
	nvme_ioq_reset(sc);
	if (sc->sc_emerg_q != NULL)
		nvme_q_reset(sc, sc->sc_emerg_q);
	sc->sc_aer_configured = sc->sc_aer_suppressed = 0;
	if (nvme_enable(sc) != 0 || nvme_queue_negotiate(sc, 1) != 0 ||
	    nvme_ioq_create(sc, 1) != 0 ||
	    (sc->sc_emerg_q != NULL &&
	    nvme_recovery_q_create(sc, sc->sc_emerg_q) != 0)) {
		/*
		 * Queue creation can time out with the reserved CCB still
		 * active.
		 */
		if (nvme_disable(sc) == 0)
			nvme_retire(sc);
		goto out;
	}

	csts = nvme_read4(sc, NVME_CSTS);
	mtx_enter(&sc->sc_intr_mtx);
	reasons = sc->sc_recovery_reasons;
	mtx_leave(&sc->sc_intr_mtx);
	if (sc->sc_detaching || reasons != 0 || csts == 0xffffffff ||
	    ISSET(csts, NVME_CSTS_CFS)) {
		nvme_mpsafe_fail(sc);
		goto out;
	}

	sc->sc_dead = 0;
	sc->sc_emerg_ready = 1;
	if (!sc->sc_frozen) {
		sc->sc_quiescing = sc->sc_stopping = 0;
		if (!nvme_intr_start(sc)) {
			nvme_mpsafe_fail(sc);
			goto out;
		}
		nvme_dispatch_resume(sc);
		mtx_enter(&sc->sc_intr_mtx);
		sc->sc_aer_enabled = 1;
		mtx_leave(&sc->sc_intr_mtx);
		nvme_watchdog_start(sc);
	}
	error = 0;

 out:
	if (error && owned) {
		sc->sc_dead = 1;
		sc->sc_emerg_ready = 0;
	}
	if (owned) {
		sc->sc_recovering = 0;
		wakeup(&sc->sc_recovering);
	}
	if (!cold && sc->sc_dead)
		nvme_dispatch_resume(sc);
	if (!error && !sc->sc_frozen)
		nvme_aer_schedule(sc);
	nvme_lifecycle_leave(sc);
	return (error);
}

int
nvme_mpsafe_shutdown(struct nvme_softc *sc)
{
	u_int32_t cc, csts;
	u_int i;
	int error = 1, owned = 0;

	/*
	 * Reboot can disable interrupts without first draining suspend work.
	 */
	if (panicstr != NULL || db_active || (cold == 1 && !sc->sc_frozen))
		return (nvme_emergency_shutdown(sc));

	KERNEL_ASSERT_LOCKED();
	if (cold && !sc->sc_frozen)
		return (1);
	if (!nvme_lifecycle_enter(sc))
		return (1);

	sc->sc_quiescing = sc->sc_stopping = 1;
	if (!cold) {
		nvme_aer_stop(sc);
		mtx_enter(&sc->sc_intr_mtx);
		sc->sc_watchdog_enabled = 0;
		mtx_leave(&sc->sc_intr_mtx);
		timeout_del_barrier(&sc->sc_watchdog);
		taskq_del_barrier(systq, &sc->sc_recovery_task);
	}
	while (sc->sc_recovering) {
		if (cold)
			/*
			 * the process-context freeze must already have drained
			 */
			goto out;
		tsleep_nsec(&sc->sc_recovering, PRIBIO, "nvmerecov", INFSLP);
	}
	if (!cold)
		/* hold a recovery reference across sleep */
		nvme_aer_cancel(sc);
	if (sc->sc_dead)
		goto out;

	/*
	 * Setting sc_recovering excludes another recovery while shutdown sleeps
	 * or issues queue commands.
	 */
	if (sc->sc_detaching)
		goto out;
	sc->sc_recovering = owned = 1;
	if (!cold)
		nvme_dispatch_pause(sc);
	if (nvme_intr_stop(sc) != 0)
		goto out;
	if (nvme_mpsafe_drain(sc) != 0)
		goto out;
	if (nvme_ioq_delete(sc) != 0) {
		printf("%s: unable to delete queues, disabling\n", DEVNAME(sc));
		goto disable;
	}

	cc = nvme_read4(sc, NVME_CC);
	if (cc == 0xffffffff)
		goto disable;
	CLR(cc, NVME_CC_SHN_MASK);
	SET(cc, NVME_CC_SHN(NVME_CC_SHN_NORMAL));
	nvme_write4(sc, NVME_CC, cc);

	for (i = 0; i < 4000;) {
		nvme_barrier(sc, 0, sc->sc_ios,
		    BUS_SPACE_BARRIER_READ | BUS_SPACE_BARRIER_WRITE);
		csts = nvme_read4(sc, NVME_CSTS);
		if (csts == 0xffffffff)
			break;
		if ((csts & NVME_CSTS_SHST_MASK) == NVME_CSTS_SHST_DONE) {
			sc->sc_dead = 1;
			sc->sc_emerg_ready = 0;
			error = 0;
			goto out;
		}
		nvme_recovery_pause(sc, &i);
	}
	printf("%s: unable to shutdown, disabling\n", DEVNAME(sc));

 disable:
	sc->sc_dead = 1;
	if (nvme_disable(sc) != 0)
		/* retain unresolved DMA (do not report successful SHN) */
		goto out;
	sc->sc_emerg_ready = 0;
	nvme_retire(sc);

 out:
	if (error && owned) {
		sc->sc_dead = 1;
		sc->sc_emerg_ready = 0;
	}
	if (owned) {
		sc->sc_recovering = 0;
		wakeup(&sc->sc_recovering);
	}
	if (!cold && sc->sc_dead)
		nvme_dispatch_resume(sc);
	nvme_lifecycle_leave(sc);
	return (error);
}

/*
 * Freezing follows the VFS and buffer queue drains while all CPUs still run.
 * The VFS flush after QUIESCE needs the watchdog. At SUSPEND its task could be
 * stranded on a stopped CPU.
 */
void
nvme_bufq_drain(void *arg)
{
	struct nvme_softc *sc = arg;

	KERNEL_ASSERT_LOCKED();

	if (!nvme_lifecycle_enter(sc))
		return;
	sc->sc_frozen = 1;
	sc->sc_stopping = 1;
	nvme_aer_stop(sc);
	mtx_enter(&sc->sc_intr_mtx);
	sc->sc_watchdog_enabled = 0;
	mtx_leave(&sc->sc_intr_mtx);
	timeout_del_barrier(&sc->sc_watchdog);
	taskq_del_barrier(systq, &sc->sc_recovery_task);
	while (sc->sc_recovering != 0)
		tsleep_nsec(&sc->sc_recovering, PRIBIO, "nvmerecov", INFSLP);
	mtx_enter(&sc->sc_intr_mtx);
	sc->sc_recovery_pending = sc->sc_recovery_reasons = 0;
	mtx_leave(&sc->sc_intr_mtx);
	if (sc->sc_detaching)
		goto out;
	nvme_aer_cancel(sc);
	if (sc->sc_detaching)
		goto out;
	sc->sc_recovering = 1;
	nvme_dispatch_pause(sc);
	if (nvme_intr_stop(sc) != 0)
		panic("%s: unable to join suspend owners", DEVNAME(sc));
	if (READ_ONCE(sc->sc_topology_stale))
		nvme_mpsafe_fail(sc);
	(void)nvme_mpsafe_drain(sc);
	sc->sc_recovering = 0;
	wakeup(&sc->sc_recovering);
 out:
	nvme_lifecycle_leave(sc);
}

void
nvme_bufq_thaw(void *arg)
{
	struct nvme_softc *sc = arg;

	KERNEL_ASSERT_LOCKED();

	sc->sc_frozen = 0;
	if (!nvme_lifecycle_enter(sc))
		return;
	while (sc->sc_recovering)
		tsleep_nsec(&sc->sc_recovering, PRIBIO, "nvmerecov", INFSLP);
	if (sc->sc_dead || sc->sc_detaching || sc->sc_emergency) {
		if (sc->sc_dead)
			nvme_dispatch_resume(sc);
		goto out;
	}
	sc->sc_quiescing = sc->sc_stopping = 0;
	sc->sc_recovering = 1;
	if (!nvme_intr_start(sc)) {
		nvme_mpsafe_fail(sc);
		sc->sc_recovering = 0;
		wakeup(&sc->sc_recovering);
		goto out;
	}
	sc->sc_recovering = 0;
	wakeup(&sc->sc_recovering);
	nvme_dispatch_resume(sc);
	nvme_watchdog_start(sc);
	mtx_enter(&sc->sc_intr_mtx);
	sc->sc_aer_enabled = 1;
	mtx_leave(&sc->sc_intr_mtx);
	nvme_aer_schedule(sc);
 out:
	nvme_lifecycle_leave(sc);
}

/* A timed-out poller may sleep while waiting for its interrupt handler. */
void
nvme_mpsafe_quiesce(struct nvme_softc *sc)
{
	KERNEL_ASSERT_LOCKED();

	if (!nvme_lifecycle_enter(sc))
		return;

	sc->sc_quiescing = 1;
	nvme_aer_stop(sc);
	mtx_enter(&sc->sc_intr_mtx);
	while (sc->sc_poll_active != 0)
		msleep_nsec(&sc->sc_poll_active, &sc->sc_intr_mtx,
		    PRIBIO, "nvmepoll", INFSLP);
	mtx_leave(&sc->sc_intr_mtx);

	/*
	 * Asynchronous filesystem I/O still needs its watchdog during the
	 * flush.
	 */
	nvme_lifecycle_leave(sc);
}

/*
 * Outstanding commands can be polled after interrupt handlers and submitters
 * have been blocked.
 */
int
nvme_mpsafe_drain(struct nvme_softc *sc)
{
	u_int i, n;

	/* A completion delivered by reset can leave a stale CQ entry. */
	if (sc->sc_dead)
		return (1);
	for (i = 0; i < NVME_TIMO_QOP;) {
		nvme_ioq_complete(sc);
		nvme_q_complete(sc, sc->sc_admin_q);
		for (n = 0; n < sc->sc_nccbs; n++) {
			if (sc->sc_ccbs[n].ccb_active)
				break;
		}
		if (n == sc->sc_nccbs)
			return (0);
		nvme_recovery_pause(sc, &i);
	}
	nvme_mpsafe_fail(sc);
	return (1);
}

/*
 * Attach failed or children have detached and PCI interrupt handlers have
 * drained. RDY cleared before DMA teardown. No callback may still reference
 * the storage.
 */
void
nvme_mpsafe_free(struct nvme_softc *sc)
{
	if (sc->sc_drainhook.bdh_registered)
		bufq_drainhook_unregister(&sc->sc_drainhook);

	if (sc->sc_aer_ccb != NULL) {
		nvme_ccb_put(sc, sc->sc_aer_ccb);
		sc->sc_aer_ccb = NULL;
	}
	if (sc->sc_aer_mem != NULL) {
		nvme_dmamem_free(sc, sc->sc_aer_mem);
		sc->sc_aer_mem = NULL;
	}

	if (sc->sc_admin_ccb != NULL) {
		nvme_ccb_put(sc, sc->sc_admin_ccb);
		sc->sc_admin_ccb = NULL;
	}

	if (sc->sc_emerg_q != NULL)
		nvme_q_free(sc, sc->sc_emerg_q);
	if (sc->sc_data_mem != NULL) {
		nvme_dmamem_free(sc, sc->sc_data_mem);
		sc->sc_data_mem = NULL;
	}
	if (sc->sc_emerg_mem != NULL)
		nvme_dmamem_free(sc, sc->sc_emerg_mem);
	if (sc->sc_emerg_prpl != NULL)
		nvme_dmamem_free(sc, sc->sc_emerg_prpl);
	sc->sc_emerg_q = NULL;
	sc->sc_emerg_mem = sc->sc_emerg_prpl = NULL;

	if (sc->sc_hib_q != NULL)
		nvme_q_free(sc, sc->sc_hib_q);
	nvme_ioq_free(sc);
	if (sc->sc_ccbs != NULL)
		nvme_ccbs_free(sc, sc->sc_nccbs);
	if (sc->sc_admin_q != NULL)
		nvme_q_free(sc, sc->sc_admin_q);
	if (sc->sc_namespaces != NULL)
		free(sc->sc_namespaces, M_DEVBUF,
		    (sc->sc_nn + 1) * sizeof(*sc->sc_namespaces));

	sc->sc_hib_q = sc->sc_q = sc->sc_admin_q = NULL;
	sc->sc_namespaces = NULL;
}

/* OAES occupies bytes reserved in the original wire header. */
u_int32_t
nvme_aer_options(struct nvme_softc *sc)
{
	u_int32_t oaes;

	CTASSERT(offsetof(struct nvm_identify_controller, _reserved1) == 80);
	CTASSERT(sizeof(sc->sc_identify._reserved1) == 16);
	memcpy(&oaes, &sc->sc_identify._reserved1[12], sizeof(oaes));
	return ((0x1f & ~sc->sc_aer_suppressed) | (letoh32(oaes) & 0x100));
}

/* The reserved CCB never enters the SCSI data command pool. */
void
nvme_aer_schedule(struct nvme_softc *sc)
{
	KERNEL_ASSERT_LOCKED();

	mtx_enter(&sc->sc_intr_mtx);
	if (sc->sc_aer_enabled && !sc->sc_aer_pending && !sc->sc_aer_outstanding &&
	    sc->sc_aer_ccb != NULL && !nvme_ccb_active(sc->sc_aer_ccb) &&
	    !sc->sc_dead && !sc->sc_recovering && !sc->sc_quiescing &&
	    !sc->sc_stopping && !sc->sc_detaching && !sc->sc_emergency &&
	    !sc->sc_aer_failed) {
		sc->sc_aer_pending = 1;
		task_add(systq, &sc->sc_aer_task);
	}
	mtx_leave(&sc->sc_intr_mtx);
}

/* The interrupt handler or recovery thread keeps the callback data valid. */
void
nvme_aer_done(struct nvme_softc *sc, struct nvme_ccb *ccb)
{
	u_int32_t result = ccb->ccb_cqe_result;
	u_int flags = ccb->ccb_cqe_flags & ~NVME_CQE_PHASE;

	mtx_enter(&sc->sc_intr_mtx);
	KASSERT(sc->sc_aer_outstanding);
	sc->sc_aer_outstanding = 0;

	/* A reset completion does not indicate lack of AER support. */
	if (flags != 0 && !sc->sc_intr_enabled)
		goto out;
	sc->sc_aer_flags = flags;
	sc->sc_aer_result = result;
	sc->sc_aer_event_valid = 1;
	if (flags == 0 && (result & 7) == 2 &&
	    ((result >> 8) & 0xff) == 0) {
		/*
		 * Further commands must wait for the namespace geometry check.
		 */
		WRITE_ONCE(sc->sc_topology_stale, 1);
		nvme_dispatch_block(sc);
		WRITE_ONCE(sc->sc_intr_enabled, 0);
		nvme_intr_mask(sc, 1);
		/* QUIESCE stops AER work before the VFS flush, not recovery. */
		if (sc->sc_watchdog_enabled) {
			sc->sc_recovery_reasons |= NVME_RECOVER_FAULT;
			if (!sc->sc_recovery_pending) {
				sc->sc_recovery_pending = 1;
				task_add(systq, &sc->sc_recovery_task);
			}
		}
	}
	if (sc->sc_aer_enabled && !sc->sc_aer_pending && !sc->sc_emergency) {
		sc->sc_aer_pending = 1;
		task_add(systq, &sc->sc_aer_task);
	}
 out:
	mtx_leave(&sc->sc_intr_mtx);
}

/*
 * Blocking new tasks permits the current task to drain. An outstanding AER can
 * remain active independently.
 */
void
nvme_aer_stop(struct nvme_softc *sc)
{
	KERNEL_ASSERT_LOCKED();

	mtx_enter(&sc->sc_intr_mtx);
	sc->sc_aer_enabled = 0;
	mtx_leave(&sc->sc_intr_mtx);

	taskq_del_barrier(systq, &sc->sc_aer_task);

	mtx_enter(&sc->sc_intr_mtx);
	sc->sc_aer_pending = 0;
	mtx_leave(&sc->sc_intr_mtx);
}

/*
 * AERs have no deadline. Abort them and wait for their completions during
 * freeze.
 */
void
nvme_aer_cancel(struct nvme_softc *sc)
{
	struct nvme_ccb *ccb = sc->sc_aer_ccb;

	KERNEL_ASSERT_LOCKED();
	KASSERT(!sc->sc_aer_enabled && !sc->sc_aer_pending);
	if (ccb != NULL && nvme_ccb_active(ccb))
		nvme_recover(sc, ccb, ccb->ccb_generation);
}

/*
 * sd and UPC still use the previous namespace geometry. Once the queues are
 * closed, the change log can be read with exclusive access to its DMA buffer.
 * The controller stays offline until the next probe.
 */
void
nvme_aer_namespace_stop(struct nvme_softc *sc)
{
	struct nvme_sqe sqe;
	int error = 1;

	KERNEL_ASSERT_LOCKED();

	sc->sc_quiescing = sc->sc_stopping = 1;
	while (sc->sc_recovering)
		tsleep_nsec(&sc->sc_recovering, PRIBIO, "nvmeaer", INFSLP);
	sc->sc_recovering = 1;
	nvme_dispatch_pause(sc);
	if (!sc->sc_dead) {
		if (nvme_intr_stop(sc) != 0)
			panic("%s: cannot join namespace change", DEVNAME(sc));
		memset(&sqe, 0, sizeof(sqe));
		sqe.opcode = NVM_ADMIN_GET_LOG_PG;
		htolem32(&sqe.nsid, 0xffffffff);
		htolem32(&sqe.cdw10, ((4096 / 4 - 1) << 16) | 4);
		htolem64(&sqe.entry.prp[0], NVME_DMA_DVA(sc->sc_aer_mem));
		nvme_dmamem_sync(sc, sc->sc_aer_mem, BUS_DMASYNC_PREREAD);
		error = nvme_recovery_cmd(sc, &sqe);
		/* includes RDY=0 before returning log DMA */
		nvme_mpsafe_fail(sc);
		nvme_dmamem_sync(sc, sc->sc_aer_mem, BUS_DMASYNC_POSTREAD);
	}
	nvme_dispatch_resume(sc);
	sc->sc_recovering = 0;
	wakeup(&sc->sc_recovering);
	printf("%s: namespace inventory changed%s; controller stopped, reprobe required\n",
	    DEVNAME(sc), error ? " (change log unavailable)" : "");
}

/*
 * One bounded outstanding AER, no runtime allocation and no automatic topology
 * mutation. Already-reported SMART bits are masked until controller reset.
 * Namespace notices and other warning bits retain their outstanding AER.
 * Periodic sensors continue to report the current health state.
 */
void
nvme_aer_task(void *arg)
{
	struct nvme_softc *sc = arg;
	struct nvme_ccb *ccb = sc->sc_aer_ccb;
	struct nvme_sqe sqe;
	struct nvm_smart_health *health;
	u_int event, flags;
	u_int32_t result;
	int error;

	KERNEL_ASSERT_LOCKED();

	if (READ_ONCE(sc->sc_topology_stale)) {
		nvme_aer_namespace_stop(sc);
		goto out;
	}
	if (!sc->sc_aer_enabled || sc->sc_dead || sc->sc_recovering ||
	    sc->sc_quiescing || sc->sc_stopping || sc->sc_detaching ||
	    sc->sc_emergency || sc->sc_aer_failed)
		goto out;
	mtx_enter(&sc->sc_intr_mtx);
	KASSERT(ccb != NULL && !nvme_ccb_active(ccb) && !sc->sc_aer_outstanding);
	event = sc->sc_aer_event_valid;
	flags = sc->sc_aer_flags;
	result = sc->sc_aer_result;
	sc->sc_aer_event_valid = 0;
	mtx_leave(&sc->sc_intr_mtx);
	if (event) {
		if (flags != 0 || (result & 7) != 1 ||
		    ((result >> 16) & 0xff) != NVM_LOG_PAGE_SMART_HEALTH) {
			printf("%s: async event result 0x%x status 0x%x; monitoring stopped\n",
			    DEVNAME(sc), result, flags);
			sc->sc_aer_failed = 1;
			goto out;
		}
		memset(&sqe, 0, sizeof(sqe));
		sqe.opcode = NVM_ADMIN_GET_LOG_PG;
		htolem32(&sqe.nsid, 0xffffffff);
		htolem32(&sqe.cdw10, ((sizeof(*health) / 4 - 1) << 16) |
		    /* RAE=0 acknowledges this event */
		    NVM_LOG_PAGE_SMART_HEALTH);
		htolem64(&sqe.entry.prp[0], NVME_DMA_DVA(sc->sc_aer_mem));
		ccb->ccb_done = nvme_empty_done;
		ccb->ccb_cookie = &sqe;
		nvme_dmamem_sync(sc, sc->sc_aer_mem, BUS_DMASYNC_PREREAD);
		error = nvme_admin_wait(sc, ccb, nvme_sqe_fill, NVME_TIMO_LOG_PAGE);
		nvme_dmamem_sync(sc, sc->sc_aer_mem, BUS_DMASYNC_POSTREAD);
		if (error != 0) {
			printf("%s: SMART async event 0x%x; health log failed (0x%x)\n",
			    DEVNAME(sc), result, error);
			goto out;
		}
		health = NVME_DMA_KVA(sc->sc_aer_mem);
		printf("%s: SMART critical warning 0x%x (async event 0x%x)\n",
		    DEVNAME(sc), health->critical_warning, result);
		sc->sc_aer_suppressed |= health->critical_warning;
		/* acknowledge, mask persistent bits, rearm */
		sc->sc_aer_configured = 0;
	}
	if (!sc->sc_aer_configured) {
		memset(&sqe, 0, sizeof(sqe));
		sqe.opcode = NVM_ADMIN_SET_FEATURES;
		/* Asynchronous Event Configuration */
		htolem32(&sqe.cdw10, 0x0b);
		htolem32(&sqe.cdw11, nvme_aer_options(sc));
		ccb->ccb_done = nvme_empty_done;
		ccb->ccb_cookie = &sqe;
		error = nvme_admin_wait(sc, ccb, nvme_sqe_fill, NVME_TIMO_QOP);
		if (error != 0) {
			printf("%s: async monitoring unavailable (configuration 0x%x)\n",
			    DEVNAME(sc), error);
			sc->sc_aer_failed = 1;
			goto out;
		}
		sc->sc_aer_configured = 1;
	}
	if (!sc->sc_aer_enabled || sc->sc_dead || sc->sc_quiescing ||
	    sc->sc_stopping || sc->sc_detaching || sc->sc_recovering ||
	    !nvme_submit_enter(sc, 0))
		goto out;
	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = NVM_ADMIN_ASYNC_EV_REQ;
	ccb->ccb_done = nvme_aer_done;

	/* copied synchronously, callback ignores cookie */
	ccb->ccb_cookie = &sqe;
	ccb->ccb_timeout = 0; /* exclude this command from I/O deadlines */
	mtx_enter(&sc->sc_intr_mtx);
	KASSERT(!sc->sc_aer_outstanding);
	sc->sc_aer_outstanding = 1;
	mtx_leave(&sc->sc_intr_mtx);
	nvme_q_submit(sc, sc->sc_admin_q, ccb, nvme_sqe_fill);
	nvme_submit_leave(sc, 0);
 out:
	mtx_enter(&sc->sc_intr_mtx);
	sc->sc_aer_pending = 0;

	/*
	 * Processing the CQ entry does not guarantee that the reserved CCB's
	 * callback has returned.
	 */
	if (sc->sc_aer_enabled && !sc->sc_aer_outstanding && !nvme_ccb_active(ccb) &&
	    !sc->sc_dead && !sc->sc_recovering && !sc->sc_quiescing &&
	    !sc->sc_stopping && !sc->sc_detaching && !sc->sc_emergency &&
	    !sc->sc_aer_failed) {
		sc->sc_aer_pending = 1;
		task_add(systq, &sc->sc_aer_task);
	}
	mtx_leave(&sc->sc_intr_mtx);
}

/*
 * The watchdog schedules a process-context task. Its pending bit remains set
 * from scheduling until the task completes.
 */
void
nvme_recovery_request(struct nvme_softc *sc, u_int reason)
{
	mtx_enter(&sc->sc_intr_mtx);
	if ((sc->sc_watchdog_enabled || sc->sc_pool_blocked ||
	    sc->sc_intr_enabled) &&
	    !sc->sc_emergency) {
		sc->sc_recovery_reasons |= reason;
		nvme_dispatch_block(sc);
		WRITE_ONCE(sc->sc_intr_enabled, 0);
		nvme_intr_mask(sc, 1);

		if (sc->sc_watchdog_enabled && !sc->sc_recovery_pending) {
			sc->sc_recovery_pending = 1;
			task_add(systq, &sc->sc_recovery_task);
		}
	}
	mtx_leave(&sc->sc_intr_mtx);
}

/* Timer startup includes a second check for a fault during restart. */
void
nvme_watchdog_start(struct nvme_softc *sc)
{
	KERNEL_ASSERT_LOCKED();

	mtx_enter(&sc->sc_intr_mtx);
	sc->sc_watchdog_enabled = 1;
	if (sc->sc_recovery_reasons != 0 && !sc->sc_recovery_pending &&
	    !sc->sc_emergency) {
		sc->sc_recovery_pending = 1;
		task_add(systq, &sc->sc_recovery_task);
	}
	mtx_leave(&sc->sc_intr_mtx);

	timeout_add_sec(&sc->sc_watchdog, 1);
}

void
nvme_watchdog(void *arg)
{
	struct nvme_softc *sc = arg;
	u_int32_t csts;
	u_int generation;
	int expired;

	mtx_enter(&sc->sc_intr_mtx);
	if (!sc->sc_watchdog_enabled || sc->sc_emergency) {
		mtx_leave(&sc->sc_intr_mtx);
		return;
	}
	mtx_leave(&sc->sc_intr_mtx);
	expired = nvme_expired(sc, &generation) != NULL;
	csts = nvme_read4(sc, NVME_CSTS);
	if (expired || csts == 0xffffffff || ISSET(csts, NVME_CSTS_CFS))
		nvme_recovery_request(sc, (expired ? NVME_RECOVER_TIMEOUT : 0) |
		    ((csts == 0xffffffff || ISSET(csts, NVME_CSTS_CFS)) ?
		    NVME_RECOVER_FAULT : 0));

	/* Detach joins this producer before removing the queued task. */
	timeout_add_sec(&sc->sc_watchdog, 1);
}

void
nvme_recovery_task(void *arg)
{
	struct nvme_softc *sc = arg;
	struct nvme_ccb *ccb;
	u_int generation;
	u_int32_t csts;

	KERNEL_ASSERT_LOCKED();

	for (;;) {
		/*
		 * Inline reconstruction may sleep with sc_dead temporarily set.
		 */
		while (sc->sc_recovering)
			tsleep_nsec(&sc->sc_recovering, PRIBIO, "nvmerecov", INFSLP);

		ccb = NULL;
		generation = 0;
		mtx_enter(&sc->sc_intr_mtx);
		if (!sc->sc_watchdog_enabled || sc->sc_emergency || sc->sc_dead) {
			sc->sc_recovery_reasons = 0;
			goto idle;
		}

		ccb = nvme_expired(sc, &generation);
		csts = nvme_read4(sc, NVME_CSTS);
		if (ccb == NULL && !(sc->sc_recovery_reasons & NVME_RECOVER_FAULT) &&
		    csts != 0xffffffff && !ISSET(csts, NVME_CSTS_CFS)) {
			/*
			 * Inline recovery or a late CQE already handled this
			 * timeout.
			 */
			sc->sc_recovery_reasons = 0;
			mtx_leave(&sc->sc_intr_mtx);
			if (!sc->sc_stopping && !sc->sc_detaching) {
				/*
				 * An inline timeout may run while waiting for
				 * the pool or lanes.
				 */
				sc->sc_recovering = 1;
				nvme_dispatch_pause(sc);
				if (nvme_intr_stop(sc) != 0)
					panic("%s: cannot join stale recovery", DEVNAME(sc));
				if (!sc->sc_stopping && !sc->sc_detaching) {
					/*
					 * Start rechecks new faults under the
					 * control mutex.
					 */
					nvme_intr_start(sc);
					nvme_dispatch_resume(sc);
				}
				sc->sc_recovering = 0;
				wakeup(&sc->sc_recovering);
			}
			mtx_enter(&sc->sc_intr_mtx);
			if (sc->sc_recovery_reasons != 0 && !sc->sc_dead) {
				mtx_leave(&sc->sc_intr_mtx);
				continue;
			}
			goto idle;
		}
		mtx_leave(&sc->sc_intr_mtx);

		nvme_recover(sc, ccb, generation);
		mtx_enter(&sc->sc_intr_mtx);
		if (sc->sc_recovery_reasons != 0 && !sc->sc_dead) {
			mtx_leave(&sc->sc_intr_mtx);
			continue;
		}

 idle:
		sc->sc_recovery_pending = 0;
		mtx_leave(&sc->sc_intr_mtx);
		return; /* last access to the softc by this task */
	}
}

/*
 * Completions can be synthesized after the controller is disabled and
 * outstanding handlers have drained.
 */
void
nvme_retire(struct nvme_softc *sc)
{
	nvme_retire_commands(sc, 0);
}

/*
 * The CCBs are assigned to their queues once before interrupts are enabled. The
 * admin and AER CCBs stay on the admin queue.
 */
void
nvme_ccb_shard(struct nvme_softc *sc)
{
	struct nvme_ccb *ccb;
	struct nvme_queue *q;
	u_int i = 0;

	KASSERT(!sc->sc_ccb_sharded && !sc->sc_intr_enabled);

	SIMPLEQ_INIT(&sc->sc_admin_q->q_ccbs);
	SIMPLEQ_INSERT_TAIL(&sc->sc_admin_q->q_ccbs, sc->sc_admin_ccb,
	    ccb_queue_entry);
	if (sc->sc_aer_ccb != NULL)
		SIMPLEQ_INSERT_TAIL(&sc->sc_admin_q->q_ccbs, sc->sc_aer_ccb,
		    ccb_queue_entry);

	while ((ccb = SIMPLEQ_FIRST(&sc->sc_ccb_list)) != NULL) {
		SIMPLEQ_REMOVE_HEAD(&sc->sc_ccb_list, ccb_entry);
		q = sc->sc_ioq[i++ % sc->sc_nioq];
		ccb->ccb_home = q;
		SIMPLEQ_INSERT_TAIL(&q->q_ccbs, ccb, ccb_queue_entry);
		SIMPLEQ_INSERT_TAIL(&q->q_ccb_free, ccb, ccb_entry);
	}
	KASSERT(i == sc->sc_openings && sc->sc_nccbs ==
	    i + 1 + (sc->sc_aer_ccb != NULL));

	sc->sc_ccb_sharded = 1;
	sc->sc_iopool.io_openings = sc->sc_openings / sc->sc_nioq;
	for (i = 0; i < sc->sc_nioq; i++) {
		q = sc->sc_ioq[i];
		q->q_sc = sc;
		if (i == 0)
			continue;
		scsi_iopool_init_mpsafe(&q->q_iopool, q,
		    nvme_lane_get, nvme_lane_put);
		q->q_iopool.flags = sc->sc_iopool.flags;
		q->q_iopool.io_xs = nvme_lane_xs;
		q->q_iopool.io_openings = sc->sc_iopool.io_openings;
	}

	sc->sc_iopool.io_nlanes = sc->sc_nioq;
	sc->sc_iopool.io_lane = nvme_lane_pool;
	sc->sc_iopool.io_lane_select = nvme_lane_select;
}

int
nvme_ccb_active(struct nvme_ccb *ccb)
{
	struct nvme_queue *q = ccb->ccb_home;
	int active;

	mtx_enter(&q->q_state_mtx);
	active = ccb->ccb_active;
	mtx_leave(&q->q_state_mtx);
	return (active);
}

/* A completion during the interrupt drain can change the command generation. */
struct nvme_ccb *
nvme_expired(struct nvme_softc *sc, u_int *generation)
{
	struct nvme_queue *q;
	struct nvme_ccb *ccb;
	u_int i;

	for (i = 0; i <= sc->sc_nioq; i++) {
		q = i == 0 ? sc->sc_admin_q : sc->sc_ioq[i - 1];
		if (q == NULL)
			continue;
		mtx_enter(&q->q_state_mtx);
		SIMPLEQ_FOREACH(ccb, &q->q_ccbs, ccb_queue_entry) {
			if (ccb->ccb_active && ccb != sc->sc_admin_ccb &&
			    ccb->ccb_done != nvme_aer_done &&
			    (int)((u_int)ticks - ccb->ccb_deadline) >= 0) {
				*generation = ccb->ccb_generation;
				mtx_leave(&q->q_state_mtx);
				return (ccb);
			}
		}
		mtx_leave(&q->q_state_mtx);
	}
	return (NULL);
}

/*
 * After RDY clears and submitters drain, only asynchronous reads may retain
 * their CCB and DMA map for retry. A busy buffer cannot order writes or
 * flushes across controller reset.
 */
void
nvme_retire_commands(struct nvme_softc *sc, int retry_reads)
{
	struct nvme_ccb_list failed;
	struct nvme_ccb *ccb, *next;
	struct scsi_xfer *xs;
	u_int i;

	KERNEL_ASSERT_LOCKED();
	KASSERT(!READ_ONCE(sc->sc_intr_enabled));

	SIMPLEQ_INIT(&failed);
	for (i = 0; i < sc->sc_nioq; i++) {
		KASSERT(sc->sc_gate[i].ng_intr_active == 0 &&
		    sc->sc_gate[i].ng_submit_active == 0);
	}
	for (i = 0; i < sc->sc_nccbs; i++) {
		ccb = &sc->sc_ccbs[i];
		mtx_enter(&ccb->ccb_home->q_state_mtx);
		if (!ccb->ccb_active && !ccb->ccb_replay) {
			mtx_leave(&ccb->ccb_home->q_state_mtx);
			continue;
		}
		ccb->ccb_active = 0;
		if (retry_reads && ccb->ccb_done == nvme_scsi_io_done &&
		    ccb->ccb_retries < NVME_RECOVERY_ATTEMPTS) {
			xs = ccb->ccb_cookie;
			if ((xs->flags & (SCSI_DATA_IN | SCSI_DATA_OUT | SCSI_POLL)) ==
			    SCSI_DATA_IN) {
				ccb->ccb_replay = 1;
				mtx_leave(&ccb->ccb_home->q_state_mtx);
				continue;
			}
		}
		ccb->ccb_replay = 0;
		ccb->ccb_cqe_flags = NVME_CQE_SC_INTERNAL_DEV_ERR;
		SIMPLEQ_INSERT_TAIL(&failed, ccb, ccb_entry);
		mtx_leave(&ccb->ccb_home->q_state_mtx);
	}
	SIMPLEQ_FOREACH_SAFE(ccb, &failed, ccb_entry, next)
		ccb->ccb_done(sc, ccb);
}

void
nvme_replay_reads(struct nvme_softc *sc)
{
	struct nvme_ccb *ccb;
	bus_dmamap_t dmap;
	u_int i;

	KERNEL_ASSERT_LOCKED();
	KASSERT(!sc->sc_intr_enabled && sc->sc_recovering);

	for (i = 0; i < sc->sc_nccbs; i++) {
		ccb = &sc->sc_ccbs[i];
		if (!ccb->ccb_replay)
			continue;
		KASSERT(!ccb->ccb_active && ccb->ccb_retries < NVME_RECOVERY_ATTEMPTS);
		dmap = ccb->ccb_dmamap;
		/*
		 * DMA has stopped. The retained map can now be synchronized for
		 * the retry.
		 */
		bus_dmamap_sync(sc->sc_dmat, dmap, 0, dmap->dm_mapsize,
		    BUS_DMASYNC_POSTREAD);
		bus_dmamap_sync(sc->sc_dmat, dmap, 0, dmap->dm_mapsize,
		    BUS_DMASYNC_PREREAD);
		ccb->ccb_replay = 0;
		ccb->ccb_retries++;
		nvme_q_submit(sc, ccb->ccb_home, ccb, nvme_scsi_io_fill);
	}
}

/*
 * Recovery can drop the kernel lock while waiting for hardware. Its reference
 * excludes detach, suspend and another reset. The deadline includes elapsed
 * scheduler time in milliseconds. Cold and emergency callers cannot sleep.
 */
void
nvme_recovery_pause(struct nvme_softc *sc, u_int *elapsed)
{
	uint64_t before, ms = 1;

	if (!cold && panicstr == NULL && !db_active && sc->sc_recovering) {
		KERNEL_ASSERT_LOCKED();
		before = getnsecuptime();
		tsleep_nsec(&sc->sc_recovering, PRIBIO, "nvmewait", 1000000);
		ms = MAX(1, (getnsecuptime() - before) / 1000000);
	} else
		delay(1000);
	*elapsed += MIN(ms, UINT_MAX - *elapsed);
}

/*
 * The reserved control CCB is available after interrupt handlers and submitters
 * drain. A polling failure cannot enter recovery recursively. A timeout
 * requires disabling the controller before either ring or the CCB can be
 * reused. The callback cannot dereference its stack cookie after submission.
 */
int
nvme_recovery_cmd(struct nvme_softc *sc, struct nvme_sqe *sqe)
{
	struct nvme_ccb *ccb = sc->sc_admin_ccb;
	u_int32_t csts;
	u_int i;

	KASSERT(ccb != NULL && !ccb->ccb_active);

	ccb->ccb_done = nvme_empty_done;
	ccb->ccb_cookie = sqe;
	ccb->ccb_timeout = NVME_TIMO_QOP;
	nvme_q_submit(sc, sc->sc_admin_q, ccb, nvme_sqe_fill);
	for (i = 0; i < NVME_TIMO_QOP;) {
		nvme_q_complete(sc, sc->sc_admin_q);
		if (!ccb->ccb_active)
			return (ccb->ccb_cqe_flags & ~NVME_CQE_PHASE);
		csts = nvme_read4(sc, NVME_CSTS);
		if (csts == 0xffffffff || ISSET(csts, NVME_CSTS_CFS))
			break;
		nvme_recovery_pause(sc, &i);
	}
	return (NVME_CQE_SC_INTERNAL_DEV_ERR);
}

int
nvme_recovery_q_create(struct nvme_softc *sc, struct nvme_queue *q)
{
	struct nvme_sqe_q sqe;

	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = NVM_ADMIN_ADD_IOCQ;
	htolem64(&sqe.prp1, NVME_DMA_DVA(q->q_cq_dmamem));
	htolem16(&sqe.qsize, q->q_entries - 1);
	htolem16(&sqe.qid, q->q_id);
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		htolem16(&sqe.cqid, q->q_vector);
#endif
	sqe.qflags = NVM_SQE_Q_PC;
	if (q != sc->sc_emerg_q)
		sqe.qflags |= NVM_SQE_CQ_IEN;
	if (nvme_recovery_cmd(sc, (struct nvme_sqe *)&sqe) != 0)
		return (1);
	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = NVM_ADMIN_ADD_IOSQ;
	htolem64(&sqe.prp1, NVME_DMA_DVA(q->q_sq_dmamem));
	htolem16(&sqe.qsize, q->q_entries - 1);
	htolem16(&sqe.qid, q->q_id);
	htolem16(&sqe.cqid, q->q_id);
	sqe.qflags = NVM_SQE_Q_PC;
	return (nvme_recovery_cmd(sc, (struct nvme_sqe *)&sqe) != 0);
}

/*
 * Blocking new requests stabilizes the CID and generation. The Abort completion
 * acknowledges only the Abort. The data command stays active until its own
 * completion. Once RDY clears, only asynchronous reads have bounded retries.
 * Writes, flushes, polled and administrative commands fail. Dispatch resumes
 * after all queues are restored and new faults have been checked.
 */
void
nvme_recover(struct nvme_softc *sc, struct nvme_ccb *target, u_int generation)
{
	struct nvme_sqe sqe;
	u_int32_t csts;
	u_int i, attempt = 0, reasons;
	int recovered = 0;

	KERNEL_ASSERT_LOCKED();

	while (sc->sc_recovering)
		tsleep_nsec(&sc->sc_recovering, PRIBIO, "nvmerecov", INFSLP);
	if (sc->sc_dead || sc->sc_emergency)
		return;
	sc->sc_recovering = 1;
	if (READ_ONCE(sc->sc_topology_stale)) {
		sc->sc_quiescing = sc->sc_stopping = 1;
		nvme_mpsafe_fail(sc);
		printf("%s: namespace changed; controller stopped, reprobe required\n",
		    DEVNAME(sc));
		goto finished;
	}

	/* Attach or resume has not finished initializing recovery. */
	if (sc->sc_admin_ccb == NULL || sc->sc_q == NULL ||
	    !sc->sc_emerg_ready) {
		nvme_mpsafe_fail(sc);
		goto finished;
	}
	nvme_dispatch_pause(sc);
	mtx_enter(&sc->sc_intr_mtx);
	reasons = sc->sc_recovery_reasons;
	sc->sc_recovery_reasons = 0;
	mtx_leave(&sc->sc_intr_mtx);
	if (nvme_intr_stop(sc) != 0)
		panic("%s: unable to join command owners", DEVNAME(sc));
	csts = nvme_read4(sc, NVME_CSTS);
	if (csts != 0xffffffff && !ISSET(csts, NVME_CSTS_CFS) &&
	    !(reasons & NVME_RECOVER_FAULT) && target != NULL && target != sc->sc_admin_ccb) {
		/*
		 * Collecting a delayed completion can avoid an unnecessary
		 * Abort.
		 */
		nvme_ioq_complete(sc);
		nvme_q_complete(sc, sc->sc_admin_q);
		if (!target->ccb_active || target->ccb_generation != generation) {
			recovered = 1;
			goto done;
		}
		memset(&sqe, 0, sizeof(sqe));
		sqe.opcode = NVM_ADMIN_ABORT;
		htolem32(&sqe.cdw10, ((u_int32_t)target->ccb_id << 16) |
		    target->ccb_qid);
		if (nvme_recovery_cmd(sc, &sqe) == 0) {
			for (i = 0; i < NVME_TIMO_QOP;) {
				nvme_ioq_complete(sc);
				nvme_q_complete(sc, sc->sc_admin_q);
				if (!target->ccb_active ||
				    target->ccb_generation != generation) {
					recovered = 1;
					goto done;
				}
				csts = nvme_read4(sc, NVME_CSTS);
				if (csts == 0xffffffff || ISSET(csts, NVME_CSTS_CFS))
					break;
				nvme_recovery_pause(sc, &i);
			}
		}
	}
 restart:
	recovered = 0;
	if (nvme_intr_stop(sc) != 0)
		panic("%s: cannot rejoin recovery owners", DEVNAME(sc));
	for (; attempt < NVME_RECOVERY_ATTEMPTS; ) {
		attempt++;
		/*
		 * Caller memory remains reserved until RDY clears. An all-ones
		 * MMIO read or disabling PCI bus mastering does not confirm
		 * that posted DMA has finished.
		 */
		if (nvme_disable(sc) != 0)
			panic("%s: cannot fence DMA for recovery", DEVNAME(sc));
		sc->sc_dead = 1;
		sc->sc_emerg_ready = 0;
		sc->sc_aer_configured = 0;
		sc->sc_aer_suppressed = 0;
		nvme_retire_commands(sc, 1);
		/* Only entries from the stopped queue are valid. */
		mtx_enter(&sc->sc_intr_mtx);
		sc->sc_recovery_reasons = 0;
		mtx_leave(&sc->sc_intr_mtx);
		if (READ_ONCE(sc->sc_topology_stale))
			sc->sc_quiescing = sc->sc_stopping = 1;
		if (sc->sc_stopping || sc->sc_detaching)
			break;
		nvme_q_reset(sc, sc->sc_admin_q);
		nvme_ioq_reset(sc);
		if (sc->sc_emerg_q != NULL)
			nvme_q_reset(sc, sc->sc_emerg_q);
		if (nvme_enable(sc) != 0)
			continue;
		if (nvme_queue_negotiate(sc, 1) != 0 ||
		    nvme_ioq_create(sc, 1) != 0 ||
		    (sc->sc_emerg_q != NULL &&
		    nvme_recovery_q_create(sc, sc->sc_emerg_q) != 0))
			continue;
		csts = nvme_read4(sc, NVME_CSTS);
		mtx_enter(&sc->sc_intr_mtx);
		reasons = sc->sc_recovery_reasons;
		mtx_leave(&sc->sc_intr_mtx);
		if (reasons != 0 || csts == 0xffffffff || ISSET(csts, NVME_CSTS_CFS))
			continue;
		sc->sc_dead = 0;
		sc->sc_emerg_ready = 1;
		nvme_replay_reads(sc);
		recovered = 1;
		break;
	}
	if (!recovered) {
		/*
		 * The last failed queue command may still be using the reserved
		 * CCB.
		 */
		if (nvme_disable(sc) != 0)
			panic("%s: cannot fence failed reset", DEVNAME(sc));
		sc->sc_dead = 1;
		nvme_retire(sc);
		printf("%s: controller unavailable after recovery\n", DEVNAME(sc));
	}
 done:
	if (READ_ONCE(sc->sc_topology_stale)) {
		sc->sc_quiescing = sc->sc_stopping = 1;
		nvme_mpsafe_fail(sc);
		recovered = 0;
	}
	mtx_enter(&sc->sc_intr_mtx);
	reasons = sc->sc_recovery_reasons;
	if (sc->sc_dead)
		sc->sc_recovery_reasons = 0;
	mtx_leave(&sc->sc_intr_mtx);
	if (recovered && reasons != 0)
		goto restart;

	/*
	 * A concurrent quiesce or deactivation can change these flags.
	 * Restoring the saved values would lose those changes.
	 */
	if (recovered && !sc->sc_stopping && !sc->sc_detaching) {
		if (!nvme_intr_start(sc))
			/* late fault: preserve this episode's attempt budget */
			goto restart;
		nvme_dispatch_resume(sc);
	} else if (sc->sc_dead)
		/* queued work now fails legitimately */
		nvme_dispatch_resume(sc);
 finished:
	sc->sc_recovering = 0;
	wakeup(&sc->sc_recovering);
	nvme_aer_schedule(sc);
}

int
nvme_control_enter(struct nvme_softc *sc)
{
	KERNEL_ASSERT_LOCKED();
	if (sc->sc_detaching || sc->sc_dead || sc->sc_emergency ||
	    READ_ONCE(sc->sc_topology_stale))
		return (0);

	sc->sc_control_active++;
	return (1);
}

void
nvme_control_leave(struct nvme_softc *sc)
{
	KERNEL_ASSERT_LOCKED();
	KASSERT(sc->sc_control_active != 0);

	if (--sc->sc_control_active == 0 && sc->sc_detaching)
		wakeup(&sc->sc_control_active);
}

/*
 * Runtime admin commands sleep for interrupt completion. Attach stays polled.
 */
int
nvme_admin_wait(struct nvme_softc *sc, struct nvme_ccb *ccb,
    void (*fill)(struct nvme_softc *, struct nvme_ccb *, void *), u_int32_t ms)
{
	struct nvme_poll_state state;
	void (*done)(struct nvme_softc *, struct nvme_ccb *);
	void *cookie;
	u_int16_t flags;
	int error;

	if (!sc->sc_mpsafe || cold)
		return (nvme_poll(sc, sc->sc_admin_q, ccb, fill, ms));

	KERNEL_ASSERT_LOCKED();
	if (sc->sc_dead || sc->sc_quiescing || sc->sc_detaching ||
	    sc->sc_recovering || sc->sc_emergency ||
	    READ_ONCE(sc->sc_topology_stale)) {
		ccb->ccb_cqe_flags = NVME_CQE_SC_INTERNAL_DEV_ERR;
		ccb->ccb_done(sc, ccb);
		return (NVME_CQE_SC_INTERNAL_DEV_ERR);
	}

	memset(&state, 0, sizeof(state));
	state.sleeping = 1;
	fill(sc, ccb, &state.s);
	done = ccb->ccb_done;
	cookie = ccb->ccb_cookie;
	ccb->ccb_done = nvme_poll_done;
	ccb->ccb_cookie = &state;
	ccb->ccb_timeout = ms;
	mtx_enter(&sc->sc_intr_mtx);
	sc->sc_poll_active++;
	mtx_leave(&sc->sc_intr_mtx);

	nvme_q_submit(sc, sc->sc_admin_q, ccb, nvme_poll_fill);
	mtx_enter(&sc->sc_intr_mtx);
	while (!READ_ONCE(state.complete)) {
		error = msleep_nsec(&state, &sc->sc_intr_mtx, PRIBIO,
		    "nvmeadmin", (uint64_t)MAX(ms, 1) * 1000000);
		if (error != 0 && !READ_ONCE(state.complete)) {
			mtx_leave(&sc->sc_intr_mtx);
			nvme_recover(sc, ccb, ccb->ccb_generation);
			mtx_enter(&sc->sc_intr_mtx);
		}
	}
	mtx_leave(&sc->sc_intr_mtx);

	membar_consumer();
	flags = ccb->ccb_cqe_flags & ~NVME_CQE_PHASE;
	ccb->ccb_cookie = cookie;
	ccb->ccb_done = done;
	done(sc, ccb);
	mtx_enter(&sc->sc_intr_mtx);
	KASSERT(sc->sc_poll_active != 0);
	if (--sc->sc_poll_active == 0)
		wakeup(&sc->sc_poll_active);
	mtx_leave(&sc->sc_intr_mtx);
	return (flags);
}

/*
 * Queue IDs are reserved for runtime, emergency and, when configured, hibernate
 * I/O.
 */
int
nvme_queue_negotiate(struct nvme_softc *sc, int recovery)
{
	struct nvme_sqe sqe;
	struct nvme_ccb *ccb = sc->sc_admin_ccb;
	u_int needed, granted, spare;
	int error;

	KASSERT(sc->sc_nioq > 0 && sc->sc_nioq <= NVME_MAX_IO_QUEUES);

	if (sc->sc_fixed_qentries != 0)
		return 0;
#ifdef HIBERNATE
	spare = 2; /* emergency and hibernate */
#else
	spare = 1; /* emergency */
#endif
	needed = sc->sc_nioq + spare;

	/* The BAR must cover the doorbells of the auxiliary queues as well. */
	while (needed > spare && NVME_CQHDBL((u_int64_t)needed,
	    sc->sc_dstrd) + sizeof(u_int32_t) > sc->sc_ios)
		needed--;
	if (needed <= spare || (sc->sc_q != NULL &&
	    needed < sc->sc_nioq + spare))
		return (1);
	if (sc->sc_q == NULL)
		sc->sc_nioq = needed - spare;
	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = NVM_ADMIN_SET_FEATURES;
	htolem32(&sqe.cdw10, 7); /* Number of Queues */
	htolem32(&sqe.cdw11, ((needed - 1) << 16) | (needed - 1));
	if (recovery)
		error = nvme_recovery_cmd(sc, &sqe);
	else {
		ccb->ccb_done = nvme_empty_done;
		ccb->ccb_cookie = &sqe;
		error = nvme_poll(sc, sc->sc_admin_q, ccb, nvme_sqe_fill,
		    NVME_TIMO_QOP);
	}
	if (error != 0)
		return (1);
	granted = MIN((ccb->ccb_cqe_result & 0xffff) + 1,
	    (ccb->ccb_cqe_result >> 16) + 1);
	if (granted < spare + 1 || (sc->sc_q != NULL && granted < needed))
		return (1);
	if (sc->sc_q == NULL)
		sc->sc_nioq = MIN(sc->sc_nioq, granted - spare);
	sc->sc_intr_mask = sc->sc_nioq == 32 ? 0xffffffff :
	    (1U << sc->sc_nioq) - 1;
	return (0);
}

/*
 * A child may wait on page I/O that still needs a hardware completion. Device
 * I/O stops before child deactivation. PCI drains and disestablishes the
 * interrupt handlers before freeing their data.
 */
int
nvme_mpsafe_deactivate(struct nvme_softc *sc)
{
	int error;

	KERNEL_ASSERT_LOCKED();

	while (sc->sc_deactivate_active)
		tsleep_nsec(&sc->sc_deactivate_active, PRIBIO, "nvmedeact", INFSLP);
	if (sc->sc_deactivate_done)
		return (0);
	sc->sc_deactivate_active = 1;
	if (sc->sc_detaching)
		/* retry child detach after the previous attempt returns */
		goto children;

	sc->sc_detaching = 1;
	wakeup(&sc->sc_lifecycle_active);
	sc->sc_quiescing = sc->sc_stopping = 1;
	nvme_aer_stop(sc);
	mtx_enter(&sc->sc_intr_mtx);
	sc->sc_watchdog_enabled = 0;
	mtx_leave(&sc->sc_intr_mtx);
	timeout_del_barrier(&sc->sc_watchdog);
	taskq_del_barrier(systq, &sc->sc_recovery_task);

	while (sc->sc_lifecycle_users != 0)
		tsleep_nsec(&sc->sc_lifecycle_users, PRIBIO, "nvmeact", INFSLP);
	while (sc->sc_recovering != 0)
		tsleep_nsec(&sc->sc_recovering, PRIBIO, "nvmerecov", INFSLP);

	if (sc->sc_admin_q != NULL) {
		sc->sc_recovering = 1;
		/*
		 * Device removal requires confirmation that bus DMA has
		 * stopped. An all-ones read is insufficient.
		 */
		nvme_dispatch_pause(sc);
		if (nvme_intr_stop(sc) != 0 || nvme_disable(sc) != 0)
			panic("%s: cannot fence DMA for detach", DEVNAME(sc));
		sc->sc_dead = 1;
		sc->sc_emerg_ready = 0;
		nvme_retire(sc);
		sc->sc_recovering = 0;
		wakeup(&sc->sc_recovering);
		/* wake pinned control credit waiters */
		nvme_dispatch_resume(sc);
	}

#if NBIO > 0
	bio_unregister(&sc->sc_dev);
#endif
#ifndef SMALL_KERNEL
	if (sc->sc_sensor_task != NULL) {
		sensor_task_unregister(sc->sc_sensor_task);
		sc->sc_sensor_task = NULL;
		sensordev_deinstall(&sc->sc_sensordev);
	}
#endif

	while (sc->sc_control_active != 0 || sc->sc_recovering != 0)
		tsleep_nsec(sc->sc_recovering ? &sc->sc_recovering :
		    &sc->sc_control_active, PRIBIO, "nvmectl", INFSLP);
	mtx_enter(&sc->sc_intr_mtx);
	while (sc->sc_poll_active != 0)
		msleep_nsec(&sc->sc_poll_active, &sc->sc_intr_mtx,
		    PRIBIO, "nvmepoll", INFSLP);
	mtx_leave(&sc->sc_intr_mtx);

 children:
	error = config_activate_children(&sc->sc_dev, DVACT_DEACTIVATE);
	sc->sc_deactivate_done = (error == 0);
	sc->sc_deactivate_active = 0;
	wakeup(&sc->sc_deactivate_active);
	return (error);
}

int
nvme_mpsafe_detach(struct nvme_softc *sc, int flags)
{
	int error;
	u_int i;

	error = nvme_mpsafe_deactivate(sc);
	if (error != 0)
		return (error);
	error = config_detach_children(&sc->sc_dev, flags);
	if (error != 0)
		return (error);
	sc->sc_scsibus = NULL;
	scsi_iopool_destroy(&sc->sc_iopool);
	for (i = 1; i < sc->sc_iopool.io_nlanes; i++)
		scsi_iopool_destroy(&sc->sc_ioq[i]->q_iopool);
	if (sc->sc_drainhook.bdh_registered)
		bufq_drainhook_unregister(&sc->sc_drainhook);

	/*
	 * IRQ cookie and DMA are deliberately still alive for the PCI barrier.
	 */
	return (0);
}

/* Dump resources are allocated before SCSI children attach. */
int
nvme_emergency_alloc(struct nvme_softc *sc)
{
	if (sc->sc_ops->op_dump_start != NULL) {
		KASSERT(sc->sc_openings == 1);
		sc->sc_data_mem = nvme_dmamem_alloc(sc, sc->sc_mdts);
		if (sc->sc_data_mem == NULL)
			return 1;
	} else {
		sc->sc_emerg_q = nvme_q_alloc(sc, sc->sc_nioq + 1,
		    MIN(4, sc->sc_ioq_entries), sc->sc_dstrd);
		if (sc->sc_emerg_q == NULL)
			return 1;
	}

	sc->sc_emerg_mem = nvme_dmamem_alloc(sc, sc->sc_mdts);
	sc->sc_emerg_prpl = nvme_dmamem_alloc(sc, sc->sc_mps);
	if (sc->sc_emerg_mem == NULL || sc->sc_emerg_prpl == NULL ||
	    (sc->sc_emerg_q != NULL && nvme_q_create(sc, sc->sc_emerg_q) != 0))
		return (1);

	sc->sc_emerg_ready = 1;
	return (0);
}

/*
 * With the other CPUs stopped, the dump path uses only its own ring and
 * buffers. A timeout leaves the ring and bounce buffer allocated for possible
 * late DMA. The requested Flush or Shutdown command goes directly to the
 * controller.
 */
int
nvme_emergency_cmd(struct nvme_softc *sc, const struct nvme_sqe *cmd)
{
	struct nvme_queue *q = sc->sc_emerg_q;
	struct nvme_sqe *sqe;
	struct nvme_cqe *cqe;
	u_int32_t csts, tail;
	u_int16_t flags;
	u_int i;

	if (sc->sc_ops->op_dump_poll != NULL) {
		if (!sc->sc_emerg_ready || sc->sc_emerg_failed)
			return EIO;
		if (!sc->sc_emergency) {
			int error = sc->sc_ops->op_dump_start(sc);

			if (error != 0)
				return error;
		}
		return sc->sc_ops->op_dump_poll(sc, sc->sc_q, cmd);
	}
	if (!sc->sc_emerg_ready || sc->sc_emerg_failed || q == NULL)
		return (EIO);
	csts = nvme_read4(sc, NVME_CSTS);
	if (csts == 0xffffffff || ISSET(csts, NVME_CSTS_CFS) ||
	    !ISSET(csts, NVME_CSTS_RDY))
		return (EIO);
	WRITE_ONCE(sc->sc_emergency, 1);
	nvme_intr_mask(sc, 1);
	tail = q->q_sq_tail;
	sqe = (struct nvme_sqe *)((char *)NVME_DMA_KVA(q->q_sq_dmamem) +
	    tail * sc->sc_sqe_size);
	nvme_dmamem_sync(sc, q->q_sq_dmamem, BUS_DMASYNC_POSTWRITE);
	memset(sqe, 0, sc->sc_sqe_size);
	memcpy(sqe, cmd, sizeof(*cmd));
	htolem16(&sqe->cid, 0);
	nvme_dmamem_sync(sc, q->q_sq_dmamem, BUS_DMASYNC_PREWRITE);
	if (++q->q_sq_tail == q->q_entries)
		q->q_sq_tail = 0;
	nvme_write4(sc, q->q_sqtdbl, q->q_sq_tail);
	nvme_barrier(sc, q->q_sqtdbl, 4, BUS_SPACE_BARRIER_WRITE);
	cqe = (struct nvme_cqe *)NVME_DMA_KVA(q->q_cq_dmamem) + q->q_cq_head;
	for (i = 0; i < NVME_TIMO_QOP * 100; i++) {
		nvme_dmamem_sync(sc, q->q_cq_dmamem, BUS_DMASYNC_POSTREAD);
		flags = lemtoh16(&cqe->flags);
		if ((flags & NVME_CQE_PHASE) == q->q_cq_phase) {
			membar_consumer();
			if (lemtoh16(&cqe->cid) != 0 ||
			    lemtoh16(&cqe->sqid) != q->q_id)
				break;
			if (++q->q_cq_head == q->q_entries) {
				q->q_cq_head = 0;
				q->q_cq_phase ^= NVME_CQE_PHASE;
			}
			nvme_dmamem_sync(sc, q->q_cq_dmamem, BUS_DMASYNC_PREREAD);
			nvme_write4(sc, q->q_cqhdbl, q->q_cq_head);
			return (NVME_CQE_SCT(flags) == NVME_CQE_SCT_GENERIC &&
			    NVME_CQE_SC(flags) == NVME_CQE_SC_SUCCESS ? 0 : EIO);
		}
		nvme_dmamem_sync(sc, q->q_cq_dmamem, BUS_DMASYNC_PREREAD);
		csts = nvme_read4(sc, NVME_CSTS);
		if (csts == 0xffffffff || ISSET(csts, NVME_CSTS_CFS))
			break;
		delay(10);
	}
	sc->sc_emerg_failed = 1;
	return (EIO);
}

int
nvme_scsi_dump(struct scsi_link *link, uint64_t block, caddr_t va, size_t len,
    u_int32_t secsize)
{
	struct nvme_softc *sc = link->bus->sb_adapter_softc;
	struct nvme_sqe_io sqe;
	u_int64_t *prpl, addr;
	size_t chunk;
	u_int i;
	int error = EIO;

	/*
	 * This is not a runtime raw-I/O API and must never resume normal
	 * service.
	 */
	if ((!cold && panicstr == NULL && !db_active) ||
	    !sc->sc_emerg_ready || atomic_cas_uint(&sc->sc_emerg_busy, 0, 1) != 0)
		return (EBUSY);
	if (sc->sc_emerg_failed)
		/* prior timeout retains every byte of emergency DMA */
		goto out;

	/*
	 * sddump validated partition bounds. No mutable namespace pointer here.
	 */
	if (link->target == 0 || link->target > sc->sc_nn ||
	    secsize < DEV_BSIZE || (secsize & (secsize - 1)) != 0 ||
	    len % secsize != 0 || len / secsize > UINT64_MAX - block)
		goto out;
	prpl = NVME_DMA_KVA(sc->sc_emerg_prpl);
	addr = NVME_DMA_DVA(sc->sc_emerg_mem);
	for (i = 1; i < howmany(sc->sc_mdts, sc->sc_mps); i++)
		htolem64(&prpl[i - 1], addr + (uint64_t)i * sc->sc_mps);
	nvme_dmamem_sync(sc, sc->sc_emerg_prpl, BUS_DMASYNC_PREWRITE);
	while (len != 0) {
		chunk = MIN(len, sc->sc_mdts);
		chunk -= chunk % secsize;
		if (chunk == 0)
			goto out;
		/* Caller VA need not be aligned or physically contiguous. */
		memcpy(NVME_DMA_KVA(sc->sc_emerg_mem), va, chunk);
		nvme_dmamem_sync(sc, sc->sc_emerg_mem, BUS_DMASYNC_PREWRITE);
		memset(&sqe, 0, sizeof(sqe));
		sqe.opcode = NVM_CMD_WRITE;
		htolem32(&sqe.nsid, link->target);
		htolem64(&sqe.entry.prp[0], addr);
		if (chunk > sc->sc_mps) {
			htolem64(&sqe.entry.prp[1], chunk <= 2 * sc->sc_mps ?
			    addr + sc->sc_mps : NVME_DMA_DVA(sc->sc_emerg_prpl));
		}
		htolem64(&sqe.slba, block);
		htolem16(&sqe.nlb, chunk / secsize - 1);
		htolem16(&sqe.ioflags, NVME_EMERG_FUA);
		error = nvme_emergency_cmd(sc, (struct nvme_sqe *)&sqe);
		if (error != 0)
			goto out;
		nvme_dmamem_sync(sc, sc->sc_emerg_mem, BUS_DMASYNC_POSTWRITE);
		block += chunk / secsize;
		va += chunk;
		len -= chunk;
	}
	error = 0;
 out:
	WRITE_ONCE(sc->sc_emerg_busy, 0);
	return (error);
}

int
nvme_emergency_shutdown(struct nvme_softc *sc)
{
	struct nvme_sqe sqe;
	u_int32_t cc, csts;
	u_int i;
	int error;

	if (atomic_cas_uint(&sc->sc_emerg_busy, 0, 1) != 0)
		return (EBUSY);
	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = NVM_CMD_FLUSH;
	htolem32(&sqe.nsid, 0xffffffff);

	/* ANS dump writes use FUA. SHN also commits the volatile cache. */
	if (sc->sc_ops->op_dump_start == NULL)
		error = nvme_emergency_cmd(sc, &sqe);
	else {
		WRITE_ONCE(sc->sc_emergency, 1);
		sc->sc_emerg_ready = 0;
		nvme_intr_mask(sc, 1);
		error = 0;
	}

	/*
	 * Normal shutdown also asks the controller to commit its volatile
	 * state.
	 */
	cc = nvme_read4(sc, NVME_CC);
	if (cc != 0xffffffff) {
		CLR(cc, NVME_CC_SHN_MASK);
		SET(cc, NVME_CC_SHN(NVME_CC_SHN_NORMAL));
		nvme_write4(sc, NVME_CC, cc);
		for (i = 0; i < 4000; i++) {
			nvme_barrier(sc, 0, sc->sc_ios,
			    BUS_SPACE_BARRIER_READ | BUS_SPACE_BARRIER_WRITE);
			csts = nvme_read4(sc, NVME_CSTS);
			if (csts == 0xffffffff)
				break;
			if ((csts & NVME_CSTS_SHST_MASK) == NVME_CSTS_SHST_DONE)
				goto out;
			delay(1000);
		}
	}
	if (error == 0)
		error = EIO;
 out:
	WRITE_ONCE(sc->sc_emerg_busy, 0);
	return (error);
}

#endif /* NVME_MP_ENABLED */

struct nvme_dmamem *
nvme_dmamem_alloc(struct nvme_softc *sc, size_t size)
{
	struct nvme_dmamem *ndm;
	int nsegs, flags = BUS_DMA_WAITOK;

	ndm = malloc(sizeof(*ndm), M_DEVBUF, M_WAITOK | M_ZERO);
	if (ndm == NULL)
		return (NULL);

	ndm->ndm_size = size;

	if (bus_dmamap_create(sc->sc_dmat, size, 1, size, 0,
	    BUS_DMA_WAITOK | BUS_DMA_ALLOCNOW | BUS_DMA_64BIT,
	    &ndm->ndm_map) != 0)
		goto ndmfree;
#ifdef NVME_MP_ENABLED
	/*
	 * The map itself must support this load even when the tag and flags
	 * permit it.
	 */
	if (sc->sc_mpsafe && !nvme_dmamap_ok(sc, ndm->ndm_map))
		goto destroy;
#endif

	if (bus_dmamem_alloc(sc->sc_dmat, size, sc->sc_mps, 0, &ndm->ndm_seg,
	    1, &nsegs, BUS_DMA_WAITOK | BUS_DMA_ZERO | BUS_DMA_64BIT) != 0)
		goto destroy;

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe && sc->sc_ops->op_dmamap_ok != NULL)
		flags |= BUS_DMA_COHERENT;
#endif
	if (bus_dmamem_map(sc->sc_dmat, &ndm->ndm_seg, nsegs, size,
	    &ndm->ndm_kva, flags) != 0)
		goto free;

	if (bus_dmamap_load(sc->sc_dmat, ndm->ndm_map, ndm->ndm_kva, size,
	    NULL, BUS_DMA_WAITOK) != 0)
		goto unmap;

	return (ndm);

unmap:
	bus_dmamem_unmap(sc->sc_dmat, ndm->ndm_kva, size);
free:
	bus_dmamem_free(sc->sc_dmat, &ndm->ndm_seg, 1);
destroy:
	bus_dmamap_destroy(sc->sc_dmat, ndm->ndm_map);
ndmfree:
	free(ndm, M_DEVBUF, sizeof *ndm);

	return (NULL);
}

void
nvme_dmamem_sync(struct nvme_softc *sc, struct nvme_dmamem *mem, int ops)
{
	bus_dmamap_sync(sc->sc_dmat, NVME_DMA_MAP(mem),
	    0, NVME_DMA_LEN(mem), ops);
}

void
nvme_dmamem_free(struct nvme_softc *sc, struct nvme_dmamem *ndm)
{
	bus_dmamap_unload(sc->sc_dmat, ndm->ndm_map);
	bus_dmamem_unmap(sc->sc_dmat, ndm->ndm_kva, ndm->ndm_size);
	bus_dmamem_free(sc->sc_dmat, &ndm->ndm_seg, 1);
	bus_dmamap_destroy(sc->sc_dmat, ndm->ndm_map);
	free(ndm, M_DEVBUF, sizeof *ndm);
}

#ifdef HIBERNATE

int
nvme_hibernate_admin_cmd(struct nvme_softc *sc, struct nvme_sqe *sqe,
    struct nvme_cqe *cqe, int cid)
{
	struct nvme_sqe *asqe = NVME_DMA_KVA(sc->sc_admin_q->q_sq_dmamem);
	struct nvme_cqe *acqe = NVME_DMA_KVA(sc->sc_admin_q->q_cq_dmamem);
	struct nvme_queue *q = sc->sc_admin_q;
	int tail;
	u_int16_t flags;

	/* submit command */
	tail = sc->sc_ops->op_sq_enter_locked(sc, q, /* XXX ccb */ NULL);

	asqe += tail;
	bus_dmamap_sync(sc->sc_dmat, NVME_DMA_MAP(q->q_sq_dmamem),
	    sizeof(*sqe) * tail, sizeof(*sqe), BUS_DMASYNC_POSTWRITE);
	*asqe = *sqe;
	asqe->cid = cid;
	bus_dmamap_sync(sc->sc_dmat, NVME_DMA_MAP(q->q_sq_dmamem),
	    sizeof(*sqe) * tail, sizeof(*sqe), BUS_DMASYNC_PREWRITE);

	sc->sc_ops->op_sq_leave_locked(sc, q, /* XXX ccb */ NULL);

	/* wait for completion */
	acqe += q->q_cq_head;
	for (;;) {
		nvme_dmamem_sync(sc, q->q_cq_dmamem, BUS_DMASYNC_POSTREAD);
		flags = lemtoh16(&acqe->flags);
		if ((flags & NVME_CQE_PHASE) == q->q_cq_phase)
			break;

		delay(10);
	}

	if (++q->q_cq_head >= q->q_entries) {
		q->q_cq_head = 0;
		q->q_cq_phase ^= NVME_CQE_PHASE;
	}
	nvme_write4(sc, q->q_cqhdbl, q->q_cq_head);
	if (NVME_CQE_SCT(flags) != NVME_CQE_SCT_GENERIC ||
	    (NVME_CQE_SC(flags) != NVME_CQE_SC_SUCCESS) || (acqe->cid != cid))
		return (EIO);

	return (0);
}

int
nvme_hibernate_io(dev_t dev, daddr_t blkno, vaddr_t addr, size_t size,
    int op, void *page)
{
	struct nvme_hibernate_page {
		u_int64_t		prpl[MAXPHYS / PAGE_SIZE];

		struct nvme_softc	*sc;
		int			nsid;
		int			sq_tail;
		int			cq_head;
		int			cqe_phase;

		daddr_t			poffset;
		size_t			psize;
		u_int32_t		secsize;
	} *my = page;
	struct nvme_sqe_io *isqe;
	struct nvme_cqe *icqe;
	paddr_t data_phys, page_phys;
	u_int64_t data_bus_phys, page_bus_phys;
	u_int16_t flags;
	int i;
	int error;

	if (op == HIB_INIT) {
		struct device *disk;
		struct device *scsibus;
		struct nvm_identify_namespace *ns;
		struct nvm_namespace_format *f;
		extern struct cfdriver sd_cd;
		struct scsi_link *link;
		struct scsibus_softc *bus_sc;
		struct nvme_sqe_q qsqe;
		struct nvme_cqe qcqe;

		/* find nvme softc */
		disk = disk_lookup(&sd_cd, DISKUNIT(dev));
		scsibus = disk->dv_parent;
		my->sc = (struct nvme_softc *)disk->dv_parent->dv_parent;
		if (my->sc->sc_hib_q == NULL)
			return ENXIO;

		/* find scsi_link, which tells us the target */
		my->nsid = 0;
		bus_sc = (struct scsibus_softc *)scsibus;
		SLIST_FOREACH(link, &bus_sc->sc_link_list, bus_list) {
			if (link->device_softc == disk) {
				my->nsid = link->target;
				break;
			}
		}
		if (my->nsid == 0)
			return (EIO);
		ns = my->sc->sc_namespaces[my->nsid].ident;
		f = &ns->lbaf[NVME_ID_NS_FLBAS(ns->flbas)];

		my->poffset = blkno;
		my->psize = size;
		my->secsize = 1 << f->lbads;

		memset(NVME_DMA_KVA(my->sc->sc_hib_q->q_cq_dmamem), 0,
		    my->sc->sc_hib_q->q_entries * sizeof(struct nvme_cqe));
		memset(NVME_DMA_KVA(my->sc->sc_hib_q->q_sq_dmamem), 0,
		    my->sc->sc_hib_q->q_entries * sizeof(struct nvme_sqe));

		my->sq_tail = 0;
		my->cq_head = 0;
		my->cqe_phase = NVME_CQE_PHASE;

		memset(&qsqe, 0, sizeof(qsqe));
		qsqe.opcode = NVM_ADMIN_ADD_IOCQ;
		htolem64(&qsqe.prp1,
		    NVME_DMA_DVA(my->sc->sc_hib_q->q_cq_dmamem));
		htolem16(&qsqe.qsize, my->sc->sc_hib_q->q_entries - 1);
		htolem16(&qsqe.qid, my->sc->sc_hib_q->q_id);
		qsqe.qflags = NVM_SQE_CQ_IEN | NVM_SQE_Q_PC;
		if (nvme_hibernate_admin_cmd(my->sc, (struct nvme_sqe *)&qsqe,
		    &qcqe, 1) != 0)
			return (EIO);

		memset(&qsqe, 0, sizeof(qsqe));
		qsqe.opcode = NVM_ADMIN_ADD_IOSQ;
		htolem64(&qsqe.prp1,
		    NVME_DMA_DVA(my->sc->sc_hib_q->q_sq_dmamem));
		htolem16(&qsqe.qsize, my->sc->sc_hib_q->q_entries - 1);
		htolem16(&qsqe.qid, my->sc->sc_hib_q->q_id);
		htolem16(&qsqe.cqid, my->sc->sc_hib_q->q_id);
		qsqe.qflags = NVM_SQE_Q_PC;
		if (nvme_hibernate_admin_cmd(my->sc, (struct nvme_sqe *)&qsqe,
		    &qcqe, 2) != 0)
			return (EIO);

		return (0);
	}

	if (op != HIB_W)
		return (0);

	if (blkno + (size / DEV_BSIZE) > my->psize)
		return E2BIG;

	isqe = NVME_DMA_KVA(my->sc->sc_hib_q->q_sq_dmamem);
	isqe += my->sq_tail;
	if (++my->sq_tail == my->sc->sc_hib_q->q_entries)
		my->sq_tail = 0;

	memset(isqe, 0, sizeof(*isqe));
	isqe->opcode = NVM_CMD_WRITE;
	htolem32(&isqe->nsid, my->nsid);

	pmap_extract(pmap_kernel(), addr, &data_phys);
	data_bus_phys = data_phys;
	htolem64(&isqe->entry.prp[0], data_bus_phys);
	if ((size > my->sc->sc_mps) && (size <= my->sc->sc_mps * 2)) {
		htolem64(&isqe->entry.prp[1], data_bus_phys + my->sc->sc_mps);
	} else if (size > my->sc->sc_mps * 2) {
		pmap_extract(pmap_kernel(), (vaddr_t)page, &page_phys);
		page_bus_phys = page_phys;
		htolem64(&isqe->entry.prp[1], page_bus_phys +
		    offsetof(struct nvme_hibernate_page, prpl));
		for (i = 1; i < howmany(size, my->sc->sc_mps); i++) {
			htolem64(&my->prpl[i - 1], data_bus_phys +
			    (i * my->sc->sc_mps));
		}
	}

	isqe->slba = (blkno + my->poffset) / (my->secsize / DEV_BSIZE);
	isqe->nlb = (size / my->secsize) - 1;
	isqe->cid = blkno % 0xffff;

	nvme_write4(my->sc, my->sc->sc_hib_q->q_sqtdbl,
	    my->sq_tail);
	nvme_barrier(my->sc, my->sc->sc_hib_q->q_sqtdbl, 4,
	    BUS_SPACE_BARRIER_WRITE);

	error = 0;

	icqe = NVME_DMA_KVA(my->sc->sc_hib_q->q_cq_dmamem);
	icqe += my->cq_head;

	nvme_dmamem_sync(my->sc, my->sc->sc_hib_q->q_cq_dmamem,
	    BUS_DMASYNC_POSTREAD);
	for (;;) {
		flags = lemtoh16(&icqe->flags);
		if ((flags & NVME_CQE_PHASE) == my->cqe_phase) {
			if (NVME_CQE_SCT(flags) != NVME_CQE_SCT_GENERIC ||
			    (NVME_CQE_SC(flags) != NVME_CQE_SC_SUCCESS) ||
			    (icqe->cid != blkno % 0xffff))
				error = EIO;

			break;
		}

		delay(1);
		nvme_dmamem_sync(my->sc, my->sc->sc_hib_q->q_cq_dmamem,
		    BUS_DMASYNC_PREREAD|BUS_DMASYNC_POSTREAD);
	}
	nvme_dmamem_sync(my->sc, my->sc->sc_hib_q->q_cq_dmamem,
	    BUS_DMASYNC_PREREAD);

	if (++my->cq_head == my->sc->sc_hib_q->q_entries) {
		my->cq_head = 0;
		my->cqe_phase ^= NVME_CQE_PHASE;
	}

	nvme_write4(my->sc, my->sc->sc_hib_q->q_cqhdbl,
	    my->cq_head);
	nvme_barrier(my->sc, my->sc->sc_hib_q->q_cqhdbl, 4,
	    BUS_SPACE_BARRIER_WRITE);

	return (error);
}

#endif

#if NBIO > 0
int
nvme_bioctl(struct device *self, u_long cmd, caddr_t data)
{
	struct nvme_softc	*sc = (struct nvme_softc *)self;
	struct nvme_pt_cmd	*pt;
	int			 error = 0;

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe && !nvme_control_enter(sc))
		return ENXIO;
#endif
	rw_enter_write(&sc->sc_lock);

	switch (cmd) {
	case BIOCINQ:
		error = nvme_bioctl_inq(sc, (struct bioc_inq *)data);
		break;
	case BIOCVOL:
		error = nvme_bioctl_vol(sc, (struct bioc_vol *)data);
		break;
	case BIOCDISK:
		error = nvme_bioctl_disk(sc, (struct bioc_disk *)data);
		break;
	case NVME_PASSTHROUGH_CMD:
		pt = (struct nvme_pt_cmd *)data;
		error = nvme_passthrough_cmd(sc, pt, sc->sc_dev.dv_unit, -1);
		break;
	default:
		printf("nvme_bioctl() Unknown command (%lu)\n", cmd);
		error = ENOTTY;
	}

	rw_exit_write(&sc->sc_lock);
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		nvme_control_leave(sc);
#endif

	return error;
}

void
nvme_bio_status(struct bio_status *bs, const char *fmt, ...)
{
	va_list			ap;

	va_start(ap, fmt);
	bio_status(bs, 0, BIO_MSG_INFO, fmt, &ap);
	va_end(ap);
}

const char *
nvme_bioctl_sdname(const struct nvme_softc *sc, int target)
{
	const struct scsi_link		*link;
	const struct sd_softc		*sd;

	link = scsi_get_link(sc->sc_scsibus, target, 0);
	if (link == NULL)
		return NULL;
	sd = (struct sd_softc *)(link->device_softc);
	if (ISSET(link->state, SDEV_S_DYING) || sd == NULL ||
	    ISSET(sd->flags, SDF_DYING))
		return NULL;

	if (nvme_read4(sc, NVME_VS) == 0xffffffff)
		return NULL;

	return DEVNAME(sd);
}

int
nvme_bioctl_inq(struct nvme_softc *sc, struct bioc_inq *bi)
{
	char				 sn[41], mn[81], fr[17];
	struct nvm_identify_controller	*idctrl = &sc->sc_identify;
	struct bio_status		*bs;
	unsigned int			 nn;
	uint32_t			 cc, csts, vs;

	/* Don't tell bioctl about namespaces > last configured namespace. */
	for (nn = sc->sc_nn; nn > 0; nn--) {
		if (sc->sc_namespaces[nn].ident)
			break;
	}
	bi->bi_novol = bi->bi_nodisk = nn;
	strlcpy(bi->bi_dev, DEVNAME(sc), sizeof(bi->bi_dev));

	bs = &bi->bi_bio.bio_status;
	bio_status_init(bs, &sc->sc_dev);
	bs->bs_status = BIO_STATUS_SUCCESS;

	scsi_strvis(sn, idctrl->sn, sizeof(idctrl->sn));
	scsi_strvis(mn, idctrl->mn, sizeof(idctrl->mn));
	scsi_strvis(fr, idctrl->fr, sizeof(idctrl->fr));

	nvme_bio_status(bs, "%s, %s, %s", mn, fr, sn);
	nvme_bio_status(bs, "Max i/o %zu bytes%s%s%s, Sanitize 0x%b",
	    sc->sc_mdts,
	    ISSET(idctrl->lpa, NVM_ID_CTRL_LPA_PE) ?
	    ", Persistent Event Log" : "",
	    ISSET(idctrl->fna, NVM_ID_CTRL_FNA_CRYPTOFORMAT) ?
	    ", CryptoFormat" : "",
	    ISSET(idctrl->vwc, NVM_ID_CTRL_VWC_PRESENT) ?
	    ", Volatile Write Cache" : "",
	    lemtoh32(&idctrl->sanicap), NVM_ID_CTRL_SANICAP_FMT
	);

	if (idctrl->ctratt != 0)
		nvme_bio_status(bs, "Features 0x%b", lemtoh32(&idctrl->ctratt),
		    NVM_ID_CTRL_CTRATT_FMT);

	if (idctrl->oacs || idctrl->oncs) {
		nvme_bio_status(bs, "Admin commands 0x%b, NVM commands 0x%b",
		    lemtoh16(&idctrl->oacs), NVM_ID_CTRL_OACS_FMT,
		    lemtoh16(&idctrl->oncs), NVM_ID_CTRL_ONCS_FMT);
	}

	cc = nvme_read4(sc, NVME_CC);
	csts = nvme_read4(sc, NVME_CSTS);
	vs = nvme_read4(sc, NVME_VS);

	if (vs == 0xffffffff) {
		nvme_bio_status(bs, "Invalid PCIe register mapping");
		return 0;
	}

	nvme_bio_status(bs, "NVMe %u.%u%s%s%sabled, %sReady%s%s%s%s",
	    NVME_VS_MJR(vs), NVME_VS_MNR(vs),
	    (NVME_CC_CSS_R(cc) == NVME_CC_CSS_NVM) ? ", NVM I/O command set" : "",
	    (NVME_CC_CSS_R(cc) == 0x7) ? ", Admin command set only" : "",
	    ISSET(cc, NVME_CC_EN) ? ", En" : "Dis",
	    ISSET(csts, NVME_CSTS_RDY) ? "" : "Not ",
	    ISSET(csts, NVME_CSTS_CFS) ? ", Fatal Error, " : "",
	    (NVME_CC_SHN_R(cc) == NVME_CC_SHN_NORMAL) ? ", Normal shutdown" : "",
	    (NVME_CC_SHN_R(cc) == NVME_CC_SHN_ABRUPT) ? ", Abrupt shutdown" : "",
	    ISSET(csts, NVME_CSTS_SHST_DONE) ? " complete" : "");

	return 0;
}

int
nvme_bioctl_vol(struct nvme_softc *sc, struct bioc_vol *bv)
{
	const struct nvm_identify_namespace	*idns;
	const char				*sd;
	int					 target;
	unsigned int 				 lbaf;

	target = bv->bv_volid + 1;
	if (target > sc->sc_nn) {
		bv->bv_status = BIOC_SVINVALID;
		return 0;
	}

	bv->bv_level = 'c';
	bv->bv_nodisk = 1;

	idns = sc->sc_namespaces[target].ident;
	if (idns == NULL) {
		bv->bv_status = BIOC_SVINVALID;
		return 0;
	}

	lbaf = NVME_ID_NS_FLBAS(idns->flbas);
	if (idns->nlbaf > 16)
		lbaf |= (idns->flbas >> 1) & 0x3f;
	bv->bv_size = nvme_scsi_size(idns) << idns->lbaf[lbaf].lbads;

	sd = nvme_bioctl_sdname(sc, target);
	if (sd) {
		strlcpy(bv->bv_dev, sd, sizeof(bv->bv_dev));
		bv->bv_status = BIOC_SVONLINE;
	} else
		bv->bv_status = BIOC_SVOFFLINE;

	return 0;
}

int
nvme_bioctl_disk(struct nvme_softc *sc, struct bioc_disk *bd)
{
	const char 			*rpdesc[4] = {
		" (Best)",
		" (Better)",
		" (Good)",
		" (Degraded)"
	};
	const char			*protection[4] = {
		"not enabled",
		"Type 1",
		"Type 2",
		"Type 3",
	};
	char				 buf[32], msg[BIO_MSG_LEN];
	struct nvm_identify_namespace	*idns;
	struct bio_status		*bs;
	uint64_t			 id1, id2;
	unsigned int			 i, lbaf, target;
	uint16_t			 ms;
	uint8_t				 dps;

	target = bd->bd_volid + 1;
	if (target > sc->sc_nn)
		return EINVAL;
	bd->bd_channel = sc->sc_scsibus->sc_dev.dv_unit;
	bd->bd_target = target;
	bd->bd_lun = 0;
	snprintf(bd->bd_procdev, sizeof(bd->bd_procdev), "Namespace %u", target);

	bs = &bd->bd_bio.bio_status;
	bs->bs_status = BIO_STATUS_SUCCESS;
	snprintf(bs->bs_controller, sizeof(bs->bs_controller), "%11u",
	    bd->bd_diskid);

	idns = sc->sc_namespaces[target].ident;
	if (idns == NULL) {
		bd->bd_status = BIOC_SDUNUSED;
		return 0;
	}

	lbaf = NVME_ID_NS_FLBAS(idns->flbas);
	if (idns->nlbaf > nitems(idns->lbaf))
		lbaf |= (idns->flbas >> 1) & 0x3f;
	bd->bd_size = lemtoh64(&idns->nsze) << idns->lbaf[lbaf].lbads;

	if (memcmp(idns->nguid, "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 16)) {
		memcpy(&id1, idns->nguid, sizeof(uint64_t));
		memcpy(&id2, idns->nguid + sizeof(uint64_t), sizeof(uint64_t));
		snprintf(bd->bd_serial, sizeof(bd->bd_serial), "%08llx%08llx",
		    id1, id2);
	} else if (memcmp(idns->eui64, "\0\0\0\0\0\0\0\0", 8)) {
		memcpy(&id1, idns->eui64, sizeof(uint64_t));
		snprintf(bd->bd_serial, sizeof(bd->bd_serial), "%08llx", id1);
	}

	msg[0] = '\0';
	for (i = 0; i <= idns->nlbaf; i++) {
		if (idns->lbaf[i].lbads == 0)
			continue;
		snprintf(buf, sizeof(buf), "%s%s%u",
		    strlen(msg) ? ", " : "", (i == lbaf) ? "*" : "",
		    1 << idns->lbaf[i].lbads);
		strlcat(msg, buf, sizeof(msg));
		ms = lemtoh16(&idns->lbaf[i].ms);
		if (ms) {
			snprintf(buf, sizeof(buf), "+%u", ms);
			strlcat(msg, buf, sizeof(msg));
		}
		strlcat(msg, rpdesc[idns->lbaf[i].rp], sizeof(msg));
	}
	nvme_bio_status(bs, "Formats %s", msg);

	if (idns->nsfeat)
		nvme_bio_status(bs, "Features 0x%b", idns->nsfeat,
		    NVME_ID_NS_NSFEAT_FMT);

	if (idns->dps) {
		dps = idns->dps;
		snprintf(msg, sizeof(msg), "Data Protection (0x%02x) "
		    "Protection Data in ", dps);
		if (ISSET(dps, NVME_ID_NS_DPS_PIP))
			strlcat(msg, "first", sizeof(msg));
		else
			strlcat(msg, "last", sizeof(msg));
		strlcat(msg, "bytes of metadata, Protection ", sizeof(msg));
		if (NVME_ID_NS_DPS_TYPE(dps) >= nitems(protection))
			strlcat(msg, "Type unknown", sizeof(msg));
		else
			strlcat(msg, protection[NVME_ID_NS_DPS_TYPE(dps)],
			    sizeof(msg));
		nvme_bio_status(bs, "%s", msg);
	}

	if (nvme_bioctl_sdname(sc, target) == NULL)
		bd->bd_status = BIOC_SDOFFLINE;
	else
		bd->bd_status = BIOC_SDONLINE;

	return 0;
}
#endif	/* NBIO > 0 */

#ifndef SMALL_KERNEL
void
nvme_refresh_sensors(void *arg)
{
	struct nvme_softc 		*sc = arg;
	struct nvme_sqe			 sqe;
	struct nvme_dmamem		*mem = NULL;
	struct nvme_ccb			*ccb = NULL;
	struct nvm_smart_health 	*health;
	uint32_t			 dwlen;
	uint8_t 			 cw;
	int				 flags;
	int64_t				 temp;

#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe && !nvme_control_enter(sc))
		return;
#endif
	ccb = scsi_io_get(&sc->sc_iopool, SCSI_NOSLEEP);
	if (ccb == NULL)
		goto failed;

	mem = nvme_dmamem_alloc(sc, sizeof(*health));
	if (mem == NULL)
		goto failed;
	nvme_dmamem_sync(sc, mem, BUS_DMASYNC_PREREAD);

	dwlen = (sizeof(*health) >> 2) - 1;
	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = NVM_ADMIN_GET_LOG_PG;
	htolem32(&sqe.nsid, 0xffffffff);
	htolem32(&sqe.cdw10, (dwlen << 16 | NVM_LOG_PAGE_SMART_HEALTH)
#ifdef NVME_MP_ENABLED
	    | ((sc->sc_aer_ccb != NULL && (NVME_VS_MJR(sc->sc_version) > 1 ||
	    (NVME_VS_MJR(sc->sc_version) == 1 && NVME_VS_MNR(sc->sc_version) >= 3))) ?
	    (1U << 15) : 0) /* leave event acknowledgement to the AER task */
#endif
	    );
	htolem64(&sqe.entry.prp[0], NVME_DMA_DVA(mem));

	ccb->ccb_done = nvme_empty_done;
	ccb->ccb_cookie = &sqe;
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		flags = nvme_admin_wait(sc, ccb, nvme_sqe_fill, NVME_TIMO_LOG_PAGE);
	else
#endif
		flags = nvme_poll(sc, sc->sc_admin_q, ccb, nvme_sqe_fill, NVME_TIMO_LOG_PAGE);

	nvme_dmamem_sync(sc, mem, BUS_DMASYNC_POSTREAD);

	if (flags != 0)
		goto failed;

	health = NVME_DMA_KVA(mem); 
	cw = health->critical_warning;
	sc->sc_temp_sensor.status = (cw & NVM_HEALTH_CW_TEMP) ?
	    SENSOR_S_CRIT : SENSOR_S_OK;
	temp = letoh16(health->temperature);
	sc->sc_temp_sensor.value = (temp * 1000000) + 150000;

	sc->sc_spare_sensor.status = (cw & NVM_HEALTH_CW_SPARE) ?
	    SENSOR_S_CRIT : SENSOR_S_OK;
	sc->sc_spare_sensor.value = health->avail_spare * 1000;

	sc->sc_usage_sensor.status = SENSOR_S_OK;
	sc->sc_usage_sensor.value = health->percent_used * 1000;
	goto done;

 failed:
	sc->sc_temp_sensor.status = SENSOR_S_UNKNOWN;
	sc->sc_usage_sensor.status = SENSOR_S_UNKNOWN;
	sc->sc_spare_sensor.status = SENSOR_S_UNKNOWN;
 done:
	if (mem != NULL)
		nvme_dmamem_free(sc, mem);
	if (ccb != NULL)
		scsi_io_put(&sc->sc_iopool, ccb);
#ifdef NVME_MP_ENABLED
	if (sc->sc_mpsafe)
		nvme_control_leave(sc);
#endif
}
#endif /* SMALL_KERNEL */
