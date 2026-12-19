/*
 * dev/s1_1_106_maxseg: vioblk_attach() and vioblk_alloc_reqs() in
 * sys/dev/pv/vioblk.c (patch 1.106).  A device that offers
 * VIRTIO_BLK_F_SIZE_MAX promises not to accept a descriptor longer than
 * size_max bytes; bus_dmamap_load coalesces physically contiguous pages
 * into one segment up to the map's maxsegsz, so the payload maps must be
 * created with a maxsegsz that is at most size_max.
 *
 * vioblk.c is included and the real vioblk_attach runs on a static
 * softc with a virtio transport whose operations are models: the feature
 * negotiation leaves an arbitrary subset of {SIZE_MAX, SEG_MAX,
 * NOTIFY_ON_EMPTY, RO, FLUSH} active, the SIZE_MAX config register is an
 * arbitrary 32-bit value (the driver rejects values below a page), the
 * SEG_MAX register an arbitrary value (below SEG_MAX is rejected), the
 * virtqueue allocation gives an indirect virtqueue of 2 entries with
 * one entry record, enqueue prep/reserve succeed.  The real
 * vioblk_alloc_reqs runs on a bus_dma tag whose methods are models
 * (memory allocation and mapping succeed; map creation, load and destroy
 * record or check their arguments).  virtio_attach_finish succeeds and
 * config_found has no body.
 *
 * Property: every payload dma map (the one created with size MAXPHYS)
 * has maxsegsz at most the device's SIZE_MAX when the feature is active,
 * and at most MAXPHYS in any case.
 *
 * Not covered: bus_dmamap_load's coalescing itself (machine dependent);
 * the number of descriptors per request (SEG_MAX bound); the
 * non-indirect virtqueue layout; failure paths of map creation.
 */
#include "cbmc_harness.h"
#include "vioblk.c"

static struct vioblk_softc g_sc;
static struct virtio_softc g_vsc;
static struct virtio_attach_args g_va;
static struct vq_entry g_qe[2];
static char g_indirect;
static uint32_t g_size_max;
static int g_creates;

static uint32_t
model_read_cfg_4(struct virtio_softc *sc, int off)
{
	if (off == VIRTIO_BLK_CONFIG_SIZE_MAX)
		return (g_size_max);
	return (nondet_uint());
}

static uint64_t
model_read_cfg_8(struct virtio_softc *sc, int off)
{
	return (nondet_ulonglong());
}

static int
model_neg_features(struct virtio_softc *sc,
    const struct virtio_feature_name *names)
{
	/* any subset of the features the driver asked for */
	sc->sc_active_features = nondet_ulonglong() & sc->sc_driver_features;
	return (0);
}

static const struct virtio_ops g_ops = {
	.read_dev_cfg_4 = model_read_cfg_4,
	.read_dev_cfg_8 = model_read_cfg_8,
	.neg_features = model_neg_features,
};

int
model_alloc_vq(struct virtio_softc *sc, struct virtqueue *vq, int index,
    int maxnsegs, const char *name)
{
	vq->vq_num = 2;
	vq->vq_indirect = &g_indirect;
	vq->vq_entries = g_qe;
	return (0);
}

int
model_enqueue_prep(struct virtqueue *vq, int *slotp)
{
	*slotp = 0;
	return (0);
}

int
model_enqueue_reserve(struct virtqueue *vq, int slot, int nsegs)
{
	return (0);
}

int
model_attach_finish(struct virtio_softc *sc, struct virtio_attach_args *va)
{
	return (0);
}

static int
model_mem_alloc(bus_dma_tag_t t, bus_size_t size, bus_size_t align,
    bus_size_t bound, bus_dma_segment_t *segs, int nsegs, int *rsegs, int flags)
{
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

static int
model_map_create(bus_dma_tag_t t, bus_size_t size, int nsegs,
    bus_size_t maxsegsz, bus_size_t boundary, int flags, bus_dmamap_t *mapp)
{
	if (size == MAXPHYS) {
		/* the payload map */
		g_creates++;
		__CPROVER_assert(maxsegsz <= MAXPHYS,
		    "payload map segments are at most MAXPHYS");
		if (g_vsc.sc_active_features & VIRTIO_BLK_F_SIZE_MAX)
			__CPROVER_assert(maxsegsz <= g_size_max,
			    "payload map segments are at most the device's SIZE_MAX");
	}
	*mapp = CBMC_NEW(struct bus_dmamap);
	return (0);
}

static int
model_map_load(bus_dma_tag_t t, bus_dmamap_t map, void *buf, bus_size_t len,
    struct proc *p, int flags)
{
	return (0);
}

static struct bus_dma_tag g_tag = {
	._dmamem_alloc = model_mem_alloc,
	._dmamem_map = model_mem_map,
	._dmamap_create = model_map_create,
	._dmamap_load = model_map_load,
};

int
main(void)
{
	g_size_max = nondet_uint();
	g_vsc.sc_ops = &g_ops;
	g_vsc.sc_dmat = &g_tag;

	vioblk_attach(&g_vsc.sc_dev, &g_sc.sc_dev, &g_va);
	return (0);
}
