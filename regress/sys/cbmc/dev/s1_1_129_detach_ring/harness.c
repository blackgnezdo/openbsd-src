/*
 * dev/s1_1_129_detach_ring: xbf_detach(), xbf_stop() and the request
 * path of sys/dev/pv/xbf.c (patch 1.129).  The descriptor ring and the
 * commands must survive until the SCSI children are gone and every
 * request that already passed the state check has finished; detach after
 * a failed attach must not touch the interrupt or the command array.
 *
 * xbf.c is included and the real functions run on a static softc.  Three
 * scenarios (nondeterministic):
 *   0  a read (aligned buffer, one segment) is started with the state
 *      CONNECTED and sleeps in bus_dmamap_load; in that window the real
 *      xbf_detach runs on another CPU (the load model calls it), then the
 *      load returns and the request continues, then the real xbf_detach
 *      runs again, as autoconf retries after the refused first attempt.
 *      config_detach is a model: while a request is in flight it fails
 *      (EBUSY: the real one waits for the request, which cannot finish
 *      before the sleeping thread continues, so the detach can only reach
 *      the ring destruction after the request is over); otherwise it
 *      detaches the children (and they are gone from then on).
 *   1  detach after a failed attach: state not connected, the interrupt
 *      is not established, no ccbs, and the ring may or may not exist.
 *   3  as 0 without the detach in the window (the request is queued on the
 *      ring), then detach.
 *   2  detach of a connected, idle controller; while the children detach
 *      (config_detach model) one of them flushes the cache
 *      (SYNCHRONIZE_CACHE through the real xbf_scsi_cmd).
 * The xen interrupt calls are models that fail when used on an interrupt
 * that is not established, the ring's dma memory is released through the
 * bus_dma methods (the mapping is a CBMC_NEW object that unmap frees, so a
 * later access is a use after free), the release asserts that the
 * children are gone.
 *
 * Properties: no access to a released ring or to the interrupt after it
 * was torn down; the ring is released only after the SCSI children are
 * detached, and only when detach succeeded; nothing is queued on the ring
 * (no doorbell signal) when the state is not CONNECTED; a refused detach
 * keeps the ring.
 *
 * Not covered: the real sleeping of bus_dmamap_load and the real wait of
 * config_detach (their ordering is what the models encode); polled
 * commands; bounce buffers (xbf_bounce_cmd; the recheck frees them the
 * same way); more than one request; xbf_intr.
 */
#include "cbmc_harness.h"
#include "xbf.c"

#define NDESC 2
#define RINGSZ (sizeof(struct xbf_ring) + NDESC * sizeof(union xbf_ring_desc))

static struct xbf_softc g_sc;
static struct device g_bus_dev;
static struct scsibus_softc g_bus;
static struct scsi_link g_link;
static struct scsi_xfer g_xs, g_xs_sync;
static char g_data[1024] __attribute__((aligned(512)));
static int g_xih_established, g_inflight, g_children, g_sleeping;
/* g_children: SCSI children attached */

static int
ring_exists(void)
{
	return (g_sc.sc_xr_dma.dma_map != NULL);
}

/* ---- bus_dma ---- */

static int
model_map_load(bus_dma_tag_t t, bus_dmamap_t map, void *buf, bus_size_t len,
    struct proc *p, int flags)
{
	if (g_sleeping) {
		/* detach runs on another CPU while this request sleeps */
		g_sleeping = 0;
		xbf_detach(&g_sc.sc_dev, 0);
	}
	map->dm_nsegs = 1;
	map->dm_segs[0].ds_addr = 0x1000;
	map->dm_segs[0].ds_len = 512;
	map->dm_mapsize = 512;
	return (0);
}

static void
model_map_unload(bus_dma_tag_t t, bus_dmamap_t map)
{
}

static void
model_map_destroy(bus_dma_tag_t t, bus_dmamap_t map)
{
	free(map, M_DEVBUF, 0);
}

static void
model_sync(bus_dma_tag_t t, bus_dmamap_t map, bus_addr_t o, bus_size_t l, int op)
{
}

static void
model_mem_unmap(bus_dma_tag_t t, caddr_t kva, size_t size)
{
	__CPROVER_assert(!g_children,
	    "the ring is released only after the SCSI children are detached");
	free(kva, M_DEVBUF, 0);
}

static void
model_mem_free(bus_dma_tag_t t, bus_dma_segment_t *segs, int nsegs)
{
}

static struct bus_dma_tag g_tag = {
	._dmamap_load = model_map_load,
	._dmamap_unload = model_map_unload,
	._dmamap_destroy = model_map_destroy,
	._dmamap_sync = model_sync,
	._dmamem_unmap = model_mem_unmap,
	._dmamem_free = model_mem_free,
};

/* ---- xen interrupt, autoconf ---- */

void
model_intr_mask(xen_intr_handle_t xih)
{
	__CPROVER_assert(g_xih_established, "interrupt masked while established");
}

void
model_intr_barrier(xen_intr_handle_t xih)
{
	__CPROVER_assert(g_xih_established, "interrupt barrier while established");
}

int
model_intr_disestablish(xen_intr_handle_t xih)
{
	__CPROVER_assert(g_xih_established, "interrupt disestablished once");
	g_xih_established = 0;
	return (0);
}

void
model_intr_signal(xen_intr_handle_t xih)
{
	__CPROVER_assert(g_sc.sc_state == XBF_CONNECTED,
	    "nothing is queued on the ring when the state is not CONNECTED");
	__CPROVER_assert(g_xih_established, "doorbell on an established interrupt");
}

int
model_config_detach(struct device *dev, int flags)
{
	if (g_inflight)
		return (EBUSY);
	if (nondet_bool() && g_sc.sc_state == XBF_CLOSING && ring_exists()) {
		/* the children flush the cache while they detach */
		g_xs_sync.cmd.opcode = SYNCHRONIZE_CACHE;
		g_xs_sync.cmdlen = 10;
		xbf_scsi_cmd(&g_xs_sync);
	}
	g_children = 0;
	return (0);
}

static void
make_ring(void)
{
	g_sc.sc_xr_ndesc = NDESC;
	g_sc.sc_xrd_nblk = 8;
	g_sc.sc_xr_dma.dma_tag = &g_tag;
	g_sc.sc_xr_dma.dma_map = CBMC_NEW(struct bus_dmamap);
	g_sc.sc_xr_dma.dma_map->dm_mapsize = RINGSZ;
	g_sc.sc_xr_dma.dma_size = RINGSZ;
	g_sc.sc_xr_dma.dma_seg = CBMC_NEW_ARRAY(bus_dma_segment_t, 1);
	g_sc.sc_xr_dma.dma_nsegs = 1;
	g_sc.sc_xr_dma.dma_rsegs = 1;
	g_sc.sc_xr_dma.dma_vaddr = CBMC_NEW_ARRAY(char, RINGSZ);
	g_sc.sc_xr = (struct xbf_ring *)g_sc.sc_xr_dma.dma_vaddr;
}

static void
make_ccbs(void)
{
	g_sc.sc_nccb = 1;
	g_sc.sc_ccbs = CBMC_NEW_ARRAY(struct xbf_ccb, 1);
	g_sc.sc_ccbs[0].ccb_dmap = CBMC_NEW(struct bus_dmamap);
}

int
main(void)
{
	unsigned int which = nondet_uint() % 4;
	int rv;

	g_sc.sc_dmat = &g_tag;
	g_sc.sc_block_size = 512;
	g_sc.sc_caps = XBF_CAP_FLUSH;
	TAILQ_INIT(&g_sc.sc_ccb_sq);
	TAILQ_INIT(&g_sc.sc_ccb_fq);
	g_sc.sc_scsibus = &g_bus_dev;
	g_children = 1;
	g_bus.sb_adapter_softc = &g_sc;
	g_link.bus = &g_bus;
	g_xs.sc_link = &g_link;
	g_xs_sync.sc_link = &g_link;

	if (which == 1) {
		/* attach failed before the interrupt, the ring may exist */
		g_sc.sc_state = 3;
		g_sc.sc_scsibus = NULL;
		g_children = 0;
		if (nondet_bool())
			make_ring();
		rv = xbf_detach(&g_sc.sc_dev, 0);
		__CPROVER_assert(rv == 0, "detach after a failed attach succeeds");
		return (0);
	}

	make_ring();
	make_ccbs();
	g_sc.sc_state = XBF_CONNECTED;
	g_xih_established = 1;
	g_xs_sync.io = &g_sc.sc_ccbs[0];

	if (which == 0 || which == 3) {
		g_xs.io = &g_sc.sc_ccbs[0];
		g_xs.cmd.opcode = READ_10;
		g_xs.cmdlen = 10;
		g_xs.cmd.bytes[0] = 0;
		g_xs.data = g_data;
		g_xs.datalen = 512;
		g_xs.flags = SCSI_DATA_IN;
		g_xs.cmd.bytes[7] = 0;
		g_xs.cmd.bytes[8] = 1;	/* one block */
		g_inflight = 1;
		g_sleeping = (which == 0);
		xbf_scsi_cmd(&g_xs);
		g_inflight = 0;
		/* in scenario 0 the first detach was refused: it is retried */
		rv = xbf_detach(&g_sc.sc_dev, 0);
		__CPROVER_assert(rv == 0, "the retried detach succeeds");
	} else {
		rv = xbf_detach(&g_sc.sc_dev, 0);
		__CPROVER_assert(rv == 0, "detach of an idle controller succeeds");
	}
	return (0);
}
