/*	$OpenBSD: aplns.c,v 1.21 2026/09/06 19:27:01 kettenis Exp $ */
/*
 * Copyright (c) 2014, 2021 David Gwynne <dlg@openbsd.org>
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

#include <sys/param.h>
#include <sys/atomic.h>
#include <sys/reboot.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/device.h>
#include <sys/timeout.h>
#include <sys/queue.h>
#include <sys/mutex.h>
#include <sys/pool.h>

#include <machine/bus.h>
#include <machine/fdt.h>

#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_misc.h>
#include <dev/ofw/ofw_power.h>
#include <dev/ofw/ofw_clock.h>
#include <dev/ofw/fdt.h>

#include <scsi/scsi_all.h>
#include <scsi/scsiconf.h>

#include <dev/ic/nvmereg.h>
#include <dev/ic/nvmevar.h>

#include <arm64/dev/rtkit.h>

#define ANS_CPU_CTRL		0x0044
#define ANS_CPU_CTRL_RUN	(1 << 4)

#define ANS_MAX_PEND_CMDS_CTRL	0x01210
#define  ANS_MAX_QUEUE_DEPTH	64
#define ANS_BOOT_STATUS		0x01300
#define  ANS_BOOT_STATUS_OK	0xde71ce55
#define ANS_MODESEL_REG		0x01304
#define ANS_LINEAR_SQ_CTRL	0x24908
#define  ANS_LINEAR_SQ_CTRL_EN	(1 << 0)
#define ANS_LINEAR_ASQ_DB	0x2490c
#define ANS_LINEAR_IOSQ_DB	0x24910

#define ANS_NVMMU_NUM		0x28100
#define ANS_NVMMU_BASE_ASQ	0x28108
#define ANS_NVMMU_BASE_IOSQ	0x28110
#define ANS_NVMMU_TCB_INVAL	0x28118
#define ANS_NVMMU_TCB_STAT	0x28120

#define ANS_NVMMU_TCB_SIZE	0x4000
#define ANS_NVMMU_TCB_PITCH	0x80

struct ans_nvmmu_tcb {
	uint8_t		tcb_opcode;
	uint8_t		tcb_flags;
#define ANS_NVMMU_TCB_WRITE		(1 << 0)
#define ANS_NVMMU_TCB_READ		(1 << 1)
	uint8_t		tcb_cid;
	uint8_t		tcb_pad0[1];

	uint32_t	tcb_prpl_len;
	uint8_t		tcb_pad1[16];

	uint64_t	tcb_prp[2];
};

int	aplns_match(struct device *, void *, void *);
void	aplns_attach(struct device *, struct device *, void *);

const struct cfattach aplns_ca = {
	sizeof(struct device), aplns_match, aplns_attach
};

struct cfdriver aplns_cd = {
	NULL, "aplns", DV_DULL
};

int	nvme_ans_sart_map(void *, bus_addr_t, bus_size_t);
int	nvme_ans_sart_unmap(void *, bus_addr_t, bus_size_t);

int
aplns_match(struct device *parent, void *match, void *aux)
{
	struct fdt_attach_args *faa = aux;

	return OF_is_compatible(faa->fa_node, "apple,nvme-ans2") ||
	    OF_is_compatible(faa->fa_node, "apple,t8103-nvme-ans2");
}

void
aplns_attach(struct device *parent, struct device *self, void *aux)
{
	struct fdt_attach_args *faa = aux;

	printf("\n");

	config_found(self, faa, NULL);
}

struct nvme_ans_softc {
	struct nvme_softc	 asc_nvme;
	bus_space_tag_t		 asc_iot;
	bus_space_handle_t	 asc_ioh;
	int			 asc_node;

	uint32_t		 asc_sart;
	struct rtkit		 asc_rtkit;
	struct rtkit_state	*asc_rtkit_state;
#ifdef MPSTORAGE
	/* d: asc_db_mtx, or exclusive access after controller disable */
	struct mutex		 asc_db_mtx;
	uint64_t		 asc_tags;	/* [d] active NVMMU tags */
#endif
};

int	nvme_ans_match(struct device *, void *, void *);
void	nvme_ans_attach(struct device *, struct device *, void *);
int	nvme_ans_activate(struct device *, int act);

const struct cfattach nvme_ans_ca = {
	sizeof(struct nvme_ans_softc), nvme_ans_match, nvme_ans_attach, NULL,
	nvme_ans_activate
};

int		nvme_ans_init(struct nvme_ans_softc *sc);
#ifdef MPSTORAGE
static int	nvme_ans_quiesce(struct nvme_softc *);
int		nvme_ans_fence(struct nvme_softc *);
void		nvme_ans_reset(struct nvme_softc *);
int		nvme_ans_dmamap_ok(bus_dmamap_t);
int		nvme_ans_dump_start(struct nvme_softc *);
int		nvme_ans_dump_poll(struct nvme_softc *, struct nvme_queue *,
		    const struct nvme_sqe *);
int		nvme_ans_cq_invalidate(struct nvme_softc *, struct nvme_queue *,
		    struct nvme_ccb *);
#endif
void		nvme_ans_shutdown(struct nvme_ans_softc *sc);
void		nvme_ans_enable(struct nvme_softc *);

int		nvme_ans_q_alloc(struct nvme_softc *,
		    struct nvme_queue *);
void		nvme_ans_q_free(struct nvme_softc *,
		    struct nvme_queue *);

uint32_t	nvme_ans_sq_enter(struct nvme_softc *,
		    struct nvme_queue *, struct nvme_ccb *);
void		nvme_ans_sq_leave(struct nvme_softc *,
		    struct nvme_queue *, struct nvme_ccb *);

void		nvme_ans_cq_done(struct nvme_softc *,
		    struct nvme_queue *, struct nvme_ccb *);

static const struct nvme_ops nvme_ans_ops = {
	.op_enable		= nvme_ans_enable,

	.op_q_alloc		= nvme_ans_q_alloc,
	.op_q_free		= nvme_ans_q_free,

	.op_sq_enter		= nvme_ans_sq_enter,
	.op_sq_leave		= nvme_ans_sq_leave,
	.op_sq_enter_locked	= nvme_ans_sq_enter,
	.op_sq_leave_locked	= nvme_ans_sq_leave,

	.op_cq_done		= nvme_ans_cq_done,
#ifdef MPSTORAGE
	.op_fence		= nvme_ans_fence,
	.op_dmamap_ok		= nvme_ans_dmamap_ok,
	.op_cq_invalidate	= nvme_ans_cq_invalidate,
	.op_dump_start		= nvme_ans_dump_start,
	.op_dump_poll		= nvme_ans_dump_poll,
#endif
};

int
nvme_ans_match(struct device *parent, void *match, void *aux)
{
	return aplns_match(parent, match, aux);
}

void
nvme_ans_attach(struct device *parent, struct device *self, void *aux)
{
	struct nvme_ans_softc *asc = (struct nvme_ans_softc *)self;
	struct nvme_softc *sc = &asc->asc_nvme;
	struct fdt_attach_args *faa = aux;

	if (faa->fa_nreg < 2) {
		printf(": no registers\n");
		return;
	}

	sc->sc_ios = faa->fa_reg[0].size;
	sc->sc_iot = faa->fa_iot;
	if (bus_space_map(sc->sc_iot, faa->fa_reg[0].addr,
	    faa->fa_reg[0].size, 0, &sc->sc_ioh) != 0) {
		printf(": can't map registers\n");
		return;
	}

	asc->asc_iot = faa->fa_iot;
	if (bus_space_map(asc->asc_iot, faa->fa_reg[1].addr,
	    faa->fa_reg[1].size, 0, &asc->asc_ioh)) {
		bus_space_unmap(sc->sc_iot, sc->sc_ioh, sc->sc_ios);
		printf(": can't map registers\n");
		return;
	}

	asc->asc_node = faa->fa_node;
	asc->asc_sart = OF_getpropint(faa->fa_node, "apple,sart", 0);
	asc->asc_rtkit.rk_cookie = asc;
	asc->asc_rtkit.rk_dmat = faa->fa_dmat;
	asc->asc_rtkit.rk_map = nvme_ans_sart_map;
	asc->asc_rtkit.rk_unmap = nvme_ans_sart_unmap;

	asc->asc_rtkit_state =
	     rtkit_init(faa->fa_node, NULL, 0, &asc->asc_rtkit);
	if (asc->asc_rtkit_state == NULL) {
		printf(": can't map mailbox channel\n");
		goto unmap;
	}

	if (nvme_ans_init(asc)) {
		printf(": firmware not ready\n");
		goto unmap;
	}

	printf(": ");

	sc->sc_dmat = faa->fa_dmat;
	sc->sc_ops = &nvme_ans_ops;
	sc->sc_openings = 1;

#ifdef MPSTORAGE
	if (!ISSET(self->dv_cfdata->cf_flags, NVME_NOMPSAFE) &&
	    arm64_dma_direct(sc->sc_dmat)) {
		mtx_init(&asc->asc_db_mtx, IPL_BIO);
		sc->sc_db_mtx = &asc->asc_db_mtx;
		sc->sc_fixed_qentries = ANS_MAX_QUEUE_DEPTH;
		nvme_mpsafe_init(sc);
		sc->sc_ih = fdt_intr_establish(faa->fa_node, IPL_BIO | IPL_MPSAFE,
		    nvme_intr, sc, DEVNAME(sc));
		if (sc->sc_ih != NULL) {
			if (nvme_attach(sc) == 0)
				return;
			intr_barrier(sc->sc_ih);
			fdt_intr_disestablish(sc->sc_ih);
			sc->sc_ih = NULL;
		}
		nvme_retry_legacy(sc);
		sc->sc_openings = 1;
	}
#endif
	sc->sc_ih = fdt_intr_establish(faa->fa_node, IPL_BIO,
	    nvme_intr, sc, DEVNAME(sc));
	if (sc->sc_ih == NULL) {
		printf("can't establish interrupt\n");
		goto unmap;
	}
	if (nvme_attach(sc) == 0)
		return;

	fdt_intr_disestablish(sc->sc_ih);
	sc->sc_ih = NULL;

unmap:
	bus_space_unmap(asc->asc_iot, asc->asc_ioh, faa->fa_reg[1].size);
	bus_space_unmap(sc->sc_iot, sc->sc_ioh, faa->fa_reg[0].size);
	sc->sc_ios = 0;
}

int
nvme_ans_activate(struct device *self, int act)
{
	struct nvme_ans_softc *asc = (struct nvme_ans_softc *)self;
	struct nvme_softc *sc = &asc->asc_nvme;
	int rv;

	if (sc->sc_ih == NULL)
		return 0;
	switch (act) {
	case DVACT_POWERDOWN:
#ifdef MPSTORAGE
		if (!sc->sc_mpsafe && (cpu_dump_parked() ||
		    panicstr != NULL || db_active)) {
			/* Notify the controller without taking a queue or pool lock. */
			nvme_write4(sc, NVME_INTMS, 1);
			rv = nvme_emergency_shutdown(sc);
			break;
		}
		if (sc->sc_mpsafe && cold && !sc->sc_frozen &&
		    !cpu_dump_parked() && panicstr == NULL && !db_active) {
			rv = nvme_ans_quiesce(sc);
			if (rv != 0) {
				/* SHN does not reuse a command or translation tag. */
				rv = nvme_emergency_shutdown(sc);
				printf("%s: active commands during shutdown\n",
				    DEVNAME(sc));
				if (rv == 0)
					rv = EBUSY;
				break;
			}
		}
#endif
		rv = nvme_activate(&asc->asc_nvme, act);
		/* A stopped CPU may hold the RTKit mailbox lock. */
		if (panicstr != NULL || db_active || rv != 0)
			break;
#ifdef MPSTORAGE
		if (sc->sc_mpsafe) {
			if (cpu_dump_parked())
				break;
			if (nvme_disable(sc) != 0) {
				rv = EBUSY;
				break;
			}
		}
#endif
		nvme_ans_shutdown(asc);
		break;
	case DVACT_RESUME:
		rv = nvme_ans_init(asc);
		if (rv) {
			printf("%s: firmware not ready\n", DEVNAME(sc));
			goto fail;
		}
		rv = nvme_activate(&asc->asc_nvme, act);
		break;
	default:
		rv = nvme_activate(&asc->asc_nvme, act);
		break;
	}

fail:
	return rv;
}

int
nvme_ans_init(struct nvme_ans_softc *asc)
{
	struct nvme_softc *sc = &asc->asc_nvme;
	uint32_t ctrl, status;

	power_domain_enable_all(asc->asc_node);

	ctrl = bus_space_read_4(asc->asc_iot, asc->asc_ioh, ANS_CPU_CTRL);
	bus_space_write_4(asc->asc_iot, asc->asc_ioh, ANS_CPU_CTRL,
	    ctrl | ANS_CPU_CTRL_RUN);

	status = bus_space_read_4(sc->sc_iot, sc->sc_ioh, ANS_BOOT_STATUS);
	if (status != ANS_BOOT_STATUS_OK)
		rtkit_boot(asc->asc_rtkit_state);

	status = bus_space_read_4(sc->sc_iot, sc->sc_ioh, ANS_BOOT_STATUS);
	if (status != ANS_BOOT_STATUS_OK)
		return ENXIO;

	bus_space_write_4(sc->sc_iot, sc->sc_ioh, ANS_LINEAR_SQ_CTRL,
	    ANS_LINEAR_SQ_CTRL_EN);
	bus_space_write_4(sc->sc_iot, sc->sc_ioh, ANS_MAX_PEND_CMDS_CTRL,
	    (ANS_MAX_QUEUE_DEPTH << 16) | ANS_MAX_QUEUE_DEPTH);

	return 0;
}

void
nvme_ans_shutdown(struct nvme_ans_softc *asc)
{
	uint32_t ctrl;

	rtkit_shutdown(asc->asc_rtkit_state);

	ctrl = bus_space_read_4(asc->asc_iot, asc->asc_ioh, ANS_CPU_CTRL);
	bus_space_write_4(asc->asc_iot, asc->asc_ioh, ANS_CPU_CTRL,
	    ctrl & ~ANS_CPU_CTRL_RUN);

	reset_assert_all(asc->asc_node);
	reset_deassert_all(asc->asc_node);

	power_domain_disable_all(asc->asc_node);
}

int
nvme_ans_sart_map(void *cookie, bus_addr_t addr, bus_size_t size)
{
	struct nvme_ans_softc *asc = cookie;
	
	return aplsart_map(asc->asc_sart, addr, size);
}

int
nvme_ans_sart_unmap(void *cookie, bus_addr_t addr, bus_size_t size)
{
	struct nvme_ans_softc *asc = cookie;

	return aplsart_unmap(asc->asc_sart, addr, size);
}

int
nvme_ans_q_alloc(struct nvme_softc *sc,
    struct nvme_queue *q)
{
	bus_size_t db, base;

	switch (q->q_id) {
	case NVME_IO_Q:
		db = ANS_LINEAR_IOSQ_DB;
		base = ANS_NVMMU_BASE_IOSQ;
		break;
	case NVME_ADMIN_Q:
		db = ANS_LINEAR_ASQ_DB;
		base = ANS_NVMMU_BASE_ASQ;
		break;
	default:
		return EINVAL;
	}

	KASSERT(q->q_entries <= (ANS_NVMMU_TCB_SIZE / ANS_NVMMU_TCB_PITCH));

	q->q_nvmmu_dmamem = nvme_dmamem_alloc(sc, ANS_NVMMU_TCB_SIZE);
	if (q->q_nvmmu_dmamem == NULL)
		return (-1);

	memset(NVME_DMA_KVA(q->q_nvmmu_dmamem),
	    0, NVME_DMA_LEN(q->q_nvmmu_dmamem));

	q->q_sqtdbl = db;

	nvme_dmamem_sync(sc, q->q_nvmmu_dmamem, BUS_DMASYNC_PREWRITE);
	nvme_write8(sc, base, NVME_DMA_DVA(q->q_nvmmu_dmamem));

	return (0);
}

void
nvme_ans_enable(struct nvme_softc *sc)
{
#ifdef MPSTORAGE
	if (sc->sc_mpsafe)
		nvme_ans_reset(sc);
#endif
	nvme_write4(sc, ANS_NVMMU_NUM,
	    (ANS_NVMMU_TCB_SIZE / ANS_NVMMU_TCB_PITCH) - 1);
	nvme_write4(sc, ANS_MODESEL_REG, 0);
}

void
nvme_ans_q_free(struct nvme_softc *sc,
    struct nvme_queue *q)
{
	nvme_dmamem_sync(sc, q->q_nvmmu_dmamem, BUS_DMASYNC_POSTWRITE);
	nvme_dmamem_free(sc, q->q_nvmmu_dmamem);
}

uint32_t
nvme_ans_sq_enter(struct nvme_softc *sc,
    struct nvme_queue *q, struct nvme_ccb *ccb)
{
	KASSERT(ccb->ccb_id < q->q_entries);
	return ccb->ccb_id;
}

static inline struct ans_nvmmu_tcb *
nvme_ans_tcb(struct nvme_queue *q, unsigned int qid)
{
	caddr_t ptr = NVME_DMA_KVA(q->q_nvmmu_dmamem);
	ptr += qid * ANS_NVMMU_TCB_PITCH;
	return ((struct ans_nvmmu_tcb *)ptr);
}

static void
nvme_ans_post(struct nvme_softc *sc, struct nvme_queue *q, unsigned int id)
{
	struct nvme_sqe_io *sqe;
	struct ans_nvmmu_tcb *tcb = nvme_ans_tcb(q, id);

	sqe = NVME_DMA_KVA(q->q_sq_dmamem);
	sqe += id;

	bus_dmamap_sync(sc->sc_dmat, NVME_DMA_MAP(q->q_nvmmu_dmamem),
	    ANS_NVMMU_TCB_PITCH * id, sizeof(*tcb), BUS_DMASYNC_POSTWRITE);

	memset(tcb, 0, sizeof(*tcb));
	if (sqe->opcode & NVM_CMD_WRITE)
		tcb->tcb_flags |= ANS_NVMMU_TCB_READ;
	if (sqe->opcode & NVM_CMD_READ)
		tcb->tcb_flags |= ANS_NVMMU_TCB_WRITE;
	tcb->tcb_cid = id;
	tcb->tcb_prpl_len = sqe->nlb;
	tcb->tcb_prp[0] = sqe->entry.prp[0];
	tcb->tcb_prp[1] = sqe->entry.prp[1];

	bus_dmamap_sync(sc->sc_dmat, NVME_DMA_MAP(q->q_nvmmu_dmamem),
	    ANS_NVMMU_TCB_PITCH * id, sizeof(*tcb), BUS_DMASYNC_PREWRITE);

#ifdef MPSTORAGE
	if (sc->sc_mpsafe) {
		struct nvme_ans_softc *asc = (struct nvme_ans_softc *)sc;

		KASSERT(id < ANS_MAX_QUEUE_DEPTH);
		KASSERT((asc->asc_tags & (1ULL << id)) == 0);
		asc->asc_tags |= 1ULL << id;
	}
#endif
	nvme_write4(sc, q->q_sqtdbl, id);
	nvme_barrier(sc, q->q_sqtdbl, 4, BUS_SPACE_BARRIER_WRITE);
}

void
nvme_ans_sq_leave(struct nvme_softc *sc, struct nvme_queue *q,
    struct nvme_ccb *ccb)
{
#ifdef MPSTORAGE
	if (sc->sc_db_mtx != NULL)
		mtx_enter(sc->sc_db_mtx);
#endif
	nvme_ans_post(sc, q, ccb->ccb_id);
#ifdef MPSTORAGE
	if (sc->sc_db_mtx != NULL)
		mtx_leave(sc->sc_db_mtx);
#endif
}

static uint32_t
nvme_ans_invalidate_tag(struct nvme_softc *sc, unsigned int id)
{
	uint32_t status;

	nvme_write4(sc, ANS_NVMMU_TCB_INVAL, id);
	nvme_barrier(sc, ANS_NVMMU_TCB_INVAL, 12,
	    BUS_SPACE_BARRIER_WRITE | BUS_SPACE_BARRIER_READ);
	status = nvme_read4(sc, ANS_NVMMU_TCB_STAT);
#ifdef MPSTORAGE
	if (sc->sc_mpsafe && status == 0) {
		struct nvme_ans_softc *asc = (struct nvme_ans_softc *)sc;

		asc->asc_tags &= ~(1ULL << id);
	}
#endif
	return status;
}

static uint32_t
nvme_ans_invalidate(struct nvme_softc *sc, struct nvme_queue *q, unsigned int id)
{
	struct ans_nvmmu_tcb *tcb = nvme_ans_tcb(q, id);

	bus_dmamap_sync(sc->sc_dmat, NVME_DMA_MAP(q->q_nvmmu_dmamem),
	    ANS_NVMMU_TCB_PITCH * id, sizeof(*tcb), BUS_DMASYNC_POSTWRITE);
	memset(tcb, 0, sizeof(*tcb));
	bus_dmamap_sync(sc->sc_dmat, NVME_DMA_MAP(q->q_nvmmu_dmamem),
	    ANS_NVMMU_TCB_PITCH * id, sizeof(*tcb), BUS_DMASYNC_PREWRITE);

	return nvme_ans_invalidate_tag(sc, id);
}

void
nvme_ans_cq_done(struct nvme_softc *sc, struct nvme_queue *q,
    struct nvme_ccb *ccb)
{
	uint32_t stat = nvme_ans_invalidate(sc, q, ccb->ccb_id);

	if (stat != 0) {
		printf("%s: nvmmu tcb stat is non-zero: 0x%08x\n",
		    DEVNAME(sc), stat);
	}
}

#ifdef MPSTORAGE
/* RDY cleared. Drop every translation before releasing DMA storage. */
int
nvme_ans_fence(struct nvme_softc *sc)
{
	struct nvme_ans_softc *asc = (struct nvme_ans_softc *)sc;
	int i;

	for (i = 0; i < ANS_MAX_QUEUE_DEPTH; i++) {
		if ((asc->asc_tags & (1ULL << i)) != 0 &&
		    nvme_ans_invalidate_tag(sc, i) != 0)
			return EIO;
	}
	return 0;
}

void
nvme_ans_reset(struct nvme_softc *sc)
{
	struct nvme_queue *q;
	int i;

	nvme_write4(sc, ANS_LINEAR_SQ_CTRL, ANS_LINEAR_SQ_CTRL_EN);
	nvme_write4(sc, ANS_MAX_PEND_CMDS_CTRL,
	    (ANS_MAX_QUEUE_DEPTH << 16) | ANS_MAX_QUEUE_DEPTH);

	for (i = 0; i < 2; i++) {
		q = i == 0 ? sc->sc_admin_q : sc->sc_q;
		if (q == NULL)
			continue;
		nvme_dmamem_sync(sc, q->q_nvmmu_dmamem, BUS_DMASYNC_POSTWRITE);
		memset(NVME_DMA_KVA(q->q_nvmmu_dmamem), 0, ANS_NVMMU_TCB_SIZE);
		nvme_dmamem_sync(sc, q->q_nvmmu_dmamem, BUS_DMASYNC_PREWRITE);
		nvme_write8(sc, i == 0 ? ANS_NVMMU_BASE_ASQ : ANS_NVMMU_BASE_IOSQ,
		    NVME_DMA_DVA(q->q_nvmmu_dmamem));
	}
}

int
nvme_ans_dmamap_ok(bus_dmamap_t map)
{
	return map != NULL && map->_dm_pages == NULL &&
	    map->_dm_pgva == 0 && map->_dm_npages == 0;
}

int
nvme_ans_cq_invalidate(struct nvme_softc *sc, struct nvme_queue *q,
    struct nvme_ccb *ccb)
{
	MUTEX_ASSERT_LOCKED(sc->sc_db_mtx);

	return nvme_ans_invalidate(sc, q, ccb->ccb_id) != 0;
}

/*
 * Reboot cannot sleep. Block new I/O and let callbacks take the kernel lock
 * while waiting for active handlers and submitters.
 */
static int
nvme_ans_quiesce(struct nvme_softc *sc)
{
	struct nvme_gate *gate = &sc->sc_gate[0];
	extern int rebooting;
	int error = EBUSY, i;
#ifdef MULTIPROCESSOR
	int depth;
#endif

	if (!cold || !rebooting || panicstr != NULL || db_active)
		return EINVAL;

	KERNEL_ASSERT_LOCKED();

	sc->sc_stopping = 1;

	for (i = 0; i < 1000; i++) {
		if (!mtx_enter_try(&sc->sc_intr_mtx))
			goto retry;
		WRITE_ONCE(sc->sc_intr_enabled, 0);
		sc->sc_watchdog_enabled = 0;
		nvme_write4(sc, NVME_INTMS, 1);
		nvme_barrier(sc, NVME_INTMS, 4, BUS_SPACE_BARRIER_WRITE);

		if (!sc->sc_recovering && !sc->sc_lifecycle_active &&
		    !sc->sc_control_active && sc->sc_poll_active == 0 &&
		    mtx_enter_try(&gate->ng_mtx)) {
			if (gate->ng_intr_active == 0 &&
			    gate->ng_submit_active == 0) {
				WRITE_ONCE(sc->sc_emergency, 1);
				error = 0;
			}
			mtx_leave(&gate->ng_mtx);
		}
		mtx_leave(&sc->sc_intr_mtx);
		if (error == 0)
			break;

	 retry:
#ifdef MULTIPROCESSOR
		depth = __mp_release_all(&kernel_lock);
#endif
		delay(1000);
#ifdef MULTIPROCESSOR
		__mp_acquire_count(&kernel_lock, depth);
#endif
	}

	return error;
}

/*
 * Reuse CID zero only after RDY clears and queue 1 has been recreated.
 * No normal CCB, interrupt handler or mailbox operation runs on this path.
 */
int
nvme_ans_dump_start(struct nvme_softc *sc)
{
	struct nvme_queue *q = sc->sc_q;
	struct nvme_sqe_q sqe;
	int error;

	error = cpu_dump_park();
	if (error == EINVAL && ISSET(boothowto, RB_DUMP))
		error = nvme_ans_quiesce(sc);
	if (error != 0)
		return error;

	WRITE_ONCE(sc->sc_emergency, 1);
	nvme_write4(sc, NVME_INTMS, 1);
	nvme_barrier(sc, NVME_INTMS, 4, BUS_SPACE_BARRIER_WRITE);
	if (nvme_disable(sc) != 0)
		goto fail;

	nvme_q_reset(sc, sc->sc_admin_q);
	nvme_q_reset(sc, q);
	if (nvme_enable(sc) != 0)
		goto fail;

	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = NVM_ADMIN_ADD_IOCQ;
	htolem64(&sqe.prp1, NVME_DMA_DVA(q->q_cq_dmamem));
	htolem16(&sqe.qid, q->q_id);
	htolem16(&sqe.qsize, q->q_entries - 1);
	sqe.qflags = NVM_SQE_Q_PC;
	if (nvme_ans_dump_poll(sc, sc->sc_admin_q,
	    (struct nvme_sqe *)&sqe) != 0)
		goto fail;

	sqe.opcode = NVM_ADMIN_ADD_IOSQ;
	htolem64(&sqe.prp1, NVME_DMA_DVA(q->q_sq_dmamem));
	htolem16(&sqe.cqid, q->q_id);
	if (nvme_ans_dump_poll(sc, sc->sc_admin_q,
	    (struct nvme_sqe *)&sqe) == 0)
		return 0;

 fail:
	sc->sc_emerg_failed = 1;
	return EIO;
}

int
nvme_ans_dump_poll(struct nvme_softc *sc, struct nvme_queue *q,
    const struct nvme_sqe *cmd)
{
	struct nvme_cqe *ring = NVME_DMA_KVA(q->q_cq_dmamem), *cqe;
	struct nvme_sqe *sqe = NVME_DMA_KVA(q->q_sq_dmamem);
	u_int32_t csts;
	u_int16_t flags;
	int i;

	nvme_dmamem_sync(sc, q->q_sq_dmamem, BUS_DMASYNC_POSTWRITE);
	*sqe = *cmd;
	sqe->cid = 0;
	nvme_dmamem_sync(sc, q->q_sq_dmamem, BUS_DMASYNC_PREWRITE);
	nvme_ans_post(sc, q, 0);

	for (i = 0; i < 500000; i++) {
		nvme_dmamem_sync(sc, q->q_cq_dmamem, BUS_DMASYNC_POSTREAD);
		cqe = &ring[q->q_cq_head];
		flags = lemtoh16(&cqe->flags);
		if ((flags & NVME_CQE_PHASE) == q->q_cq_phase) {
			membar_consumer();
			if (lemtoh16(&cqe->cid) != 0 ||
			    lemtoh16(&cqe->sqid) != q->q_id ||
			    nvme_ans_invalidate(sc, q, 0) != 0)
				break;

			if (++q->q_cq_head == q->q_entries) {
				q->q_cq_head = 0;
				q->q_cq_phase ^= NVME_CQE_PHASE;
			}
			nvme_dmamem_sync(sc, q->q_cq_dmamem, BUS_DMASYNC_PREREAD);
			nvme_write4(sc, q->q_cqhdbl, q->q_cq_head);
			nvme_barrier(sc, q->q_cqhdbl, 4, BUS_SPACE_BARRIER_WRITE);

			if (NVME_CQE_SCT(flags) == NVME_CQE_SCT_GENERIC &&
			    NVME_CQE_SC(flags) == NVME_CQE_SC_SUCCESS)
				return 0;
			break;
		}

		nvme_dmamem_sync(sc, q->q_cq_dmamem, BUS_DMASYNC_PREREAD);
		csts = nvme_read4(sc, NVME_CSTS);
		if (csts == 0xffffffff || ISSET(csts, NVME_CSTS_CFS))
			break;
		delay(10);
	}

	sc->sc_emerg_failed = 1;
	return EIO;
}
#endif
