/*
 * dev/s1_1_159_attach_cleanup: the failure paths of mpi_attach() in
 * sys/dev/ic/mpi.c (patch 1.159).  After the IOC is initialised it may
 * DMA into the request frames, the reply frames and the firmware upload
 * area; a failed attach must stop the IOC before it frees them, and must
 * then free everything it allocated.
 *
 * mpi.c is included and the real mpi_attach runs on a static softc (two
 * commands, two reply frames, firmware image 0 or 64 bytes, no RAID).
 * Every step of the attach is a model that fails at exactly one
 * arbitrary step (nondeterministic fail_at; a run where no step fails is
 * the success path, which keeps its resources and is not under test):
 * mpi_init, mpi_iocfacts, mpi_iocinit, the operational-state wait,
 * mpi_portfacts (sets an arbitrary port type), coalescing,
 * mpi_portenable, mpi_manufacturing and the port configuration.  The
 * real mpi_alloc_ccbs, mpi_alloc_replies, mpi_dmamem_alloc/free,
 * mpi_get_ccb/put_ccb and mpi_fwupload run on a bus_dma tag whose
 * methods are models (maps, memory and mappings are CBMC_NEW objects
 * that the destroy/unmap/free methods release; a dma memory allocation
 * may fail).  mpi_eventnotify takes a command off the free list and
 * keeps it as sc_evt_ccb (posted event request), as the real one does;
 * the firmware upload command is taken the same way and its poll may
 * fail (the command stays posted, off the free list).  mpi_iocinit
 * marks the IOC active (also when it fails: it may have been
 * mid-handshake).  mpi_reset_soft may fail; when it succeeds the IOC is
 * stopped.  --memory-leak-check is on.
 *
 * Properties: (1) no dma memory (requests, replies, firmware area) is
 * released while the IOC is active, i.e. after the reset, never before
 * it (checked in the tag's _dmamem_free); (2) when the reset fails
 * nothing is released and mpi_attach returns 1; (3) when it succeeds
 * everything the attach allocated is released: no leak (maps of commands
 * off the free list, reply records, firmware area, command array)
 * and no double free (the harness is closed by the leak check).  The
 * retained storage after a failed reset (sc_dma_pinned, kept on
 * purpose) is cleared from the leak record by the harness.
 *
 * Not covered: mpi_pci_detach's EBUSY/no-mapping tests (mpi_pci.c is
 * not compiled); the interrupt and register teardown of mpi_pci_attach;
 * a reset that fails mid-way and leaves the IOC in an unknown state;
 * failure of bus_dmamap_create for a command map; the RAID/bio part of
 * the attach; real mpi_poll.
 */
#include "cbmc_harness.h"
#include "mpi.c"

#define MAXCMDS 2
#define FWLEN 64

static struct mpi_softc g_sc;
static unsigned int g_fail_at, g_step;
static int g_ioc_active, g_reset_failed, g_fw_posted;
static struct mpi_rcb g_fw_rcb;
static struct mpi_msg_fwupload_reply g_fw_reply;

/* ---- bus_dma methods ---- */

static int
model_map_create(bus_dma_tag_t t, bus_size_t size, int nseg, bus_size_t maxseg,
    bus_size_t bound, int flags, bus_dmamap_t *mapp)
{
	*mapp = CBMC_NEW(struct bus_dmamap);
	(*mapp)->dm_segs[0].ds_addr = 0x1000;
	return (0);
}

static void
model_map_destroy(bus_dma_tag_t t, bus_dmamap_t map)
{
	free(map, M_DEVBUF, 0);
}

static int
model_map_load(bus_dma_tag_t t, bus_dmamap_t map, void *buf, bus_size_t len,
    struct proc *p, int flags)
{
	return (0);
}

static void
model_map_unload(bus_dma_tag_t t, bus_dmamap_t map)
{
}

static void
model_sync(bus_dma_tag_t t, bus_dmamap_t map, bus_addr_t o, bus_size_t l,
    int op)
{
}

static int
model_mem_alloc(bus_dma_tag_t t, bus_size_t size, bus_size_t align,
    bus_size_t bound, bus_dma_segment_t *segs, int nsegs, int *rsegs, int flags)
{
	if (nondet_bool())
		return (1);
	*rsegs = 1;
	return (0);
}

static int
model_mem_map(bus_dma_tag_t t, bus_dma_segment_t *segs, int nsegs, size_t size,
    caddr_t *kvap, int flags)
{
	*kvap = CBMC_NEW_ARRAY(char, size);
	return (0);
}

static void
model_mem_unmap(bus_dma_tag_t t, caddr_t kva, size_t size)
{
	free(kva, M_DEVBUF, 0);
}

static void
model_mem_free(bus_dma_tag_t t, bus_dma_segment_t *segs, int nsegs)
{
	/*
	 * The dma memory goes back to the system: the IOC must be stopped.
	 * The firmware upload area is known to the IOC only once the upload
	 * command was posted (mpi_poll); a free before that (the command
	 * could not be allocated) is harmless.
	 */
	int fw = g_sc.sc_fw != NULL && segs == &g_sc.sc_fw->mdm_seg;

	__CPROVER_assert(!g_ioc_active || (fw && !g_fw_posted),
	    "dma memory is released only after the IOC was reset");
}

static struct bus_dma_tag g_tag = {
	._dmamap_create = model_map_create,
	._dmamap_destroy = model_map_destroy,
	._dmamap_load = model_map_load,
	._dmamap_unload = model_map_unload,
	._dmamap_sync = model_sync,
	._dmamem_alloc = model_mem_alloc,
	._dmamem_map = model_mem_map,
	._dmamem_unmap = model_mem_unmap,
	._dmamem_free = model_mem_free,
};

/* ---- attach steps ---- */

static int
fail(void)
{
	return (++g_step == g_fail_at);
}

int
model_step(struct mpi_softc *sc)
{
	return (fail());
}

int
model_iocinit(struct mpi_softc *sc)
{
	g_ioc_active = 1;
	return (fail());
}

int
model_wait_eq(struct mpi_softc *sc, bus_size_t r, u_int32_t mask,
    u_int32_t target)
{
	return (fail());
}

int
model_portfacts(struct mpi_softc *sc)
{
	switch (nondet_uint() % 3) {
	case 0:
		sc->sc_porttype = MPI_PORTFACTS_PORTTYPE_SCSI;
		break;
	case 1:
		sc->sc_porttype = MPI_PORTFACTS_PORTTYPE_SAS;
		break;
	default:
		sc->sc_porttype = MPI_PORTFACTS_PORTTYPE_FC;
		break;
	}
	return (fail());
}

int
model_eventnotify(struct mpi_softc *sc)
{
	struct mpi_ccb *ccb = mpi_get_ccb(sc);

	if (ccb == NULL)
		return (1);
	sc->sc_evt_ccb = ccb;
	return (0);
}

int
model_reset_soft(struct mpi_softc *sc)
{
	if (nondet_bool()) {
		g_reset_failed = 1;
		return (1);
	}
	g_ioc_active = 0;
	return (0);
}

int
model_poll(struct mpi_softc *sc, struct mpi_ccb *ccb, int timeout)
{
	g_fw_posted = 1;	/* the only mpi_poll the attach path makes */
	if (nondet_bool())
		return (1);
	g_fw_rcb.rcb_reply = &g_fw_reply;
	ccb->ccb_rcb = &g_fw_rcb;
	return (0);
}

void
model_push_replies(struct mpi_softc *sc)
{
}

void
model_push_reply(struct mpi_softc *sc, struct mpi_rcb *rcb)
{
}

void *
model_io_get(struct scsi_iopool *iopool, int flags)
{
	return (nondet_bool() ? NULL : mpi_get_ccb(&g_sc));
}

void
model_io_put(struct scsi_iopool *iopool, void *io)
{
	mpi_put_ccb(&g_sc, io);
}

int
main(void)
{
	int rv;

	g_fail_at = nondet_uint() % 12 + 1;
	g_sc.sc_dmat = &g_tag;
	g_sc.sc_maxcmds = MAXCMDS;
	g_sc.sc_repq = 2;
	g_sc.sc_max_sgl_len = 1;
	g_sc.sc_fw_len = nondet_bool() ? FWLEN : 0;

	rv = mpi_attach(&g_sc);

	if (rv == 0) {
		/* success keeps its resources; not under test */
		__CPROVER_memory_leak = 0;
		return (0);
	}
	if (g_reset_failed) {
		__CPROVER_assert(g_ioc_active,
		    "a failed reset leaves the IOC possibly active");
		/* storage kept on purpose (sc_dma_pinned); detach is refused */
		__CPROVER_memory_leak = 0;
	}
	return (0);
}
