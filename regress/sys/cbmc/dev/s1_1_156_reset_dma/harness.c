/*
 * dev/s1_1_156_reset_dma: nvme_q_reset() in sys/dev/ic/nvme.c (patch
 * 1.156) clears the submission and completion rings with the CPU.  The
 * rings are left in the PRE state by their earlier use (attach, the last
 * command), so the CPU may touch them only after the POST syncs
 * (POSTREAD for the completion ring, POSTWRITE for the submission ring),
 * and the cleared rings must be given back to the device with the PRE
 * syncs after the clear (bus_dma(9)).
 *
 * nvme.c is included and the real nvme_q_reset runs on a static softc and
 * queue.  The rings are two 64-byte dma areas whose first and last byte
 * are non-zero before the reset.  bus_dmamap_sync goes through the tag's
 * _dmamap_sync, a model that records for each ring, with the exact
 * operation of its direction, whether the POST sync happened while the
 * ring still held the old contents (not yet cleared) and whether the PRE
 * sync happened after the clear, each over the whole ring.
 *
 * Property: each ring gets POSTREAD/POSTWRITE over its whole length before
 * the CPU clears it and PREREAD/PREWRITE over its whole length after.
 *
 * Not covered: real cache behaviour (only the sync calls and their order
 * relative to the clear are checked); the callers (attach, resume); the
 * ring contents after the reset except for being cleared.
 */
#include "cbmc_harness.h"
#include "nvme.c"

#define RING 64

static struct nvme_softc g_sc;
static struct nvme_queue g_q;
static struct nvme_dmamem g_sq, g_cq;
static struct bus_dmamap g_sq_map, g_cq_map;
static int g_sq_post, g_cq_post, g_sq_pre, g_cq_pre;

static int
old(struct nvme_dmamem *m)
{
	return (m->ndm_kva[0] != 0 && m->ndm_kva[RING - 1] != 0);
}

static int
cleared(struct nvme_dmamem *m)
{
	return (m->ndm_kva[0] == 0 && m->ndm_kva[RING - 1] == 0);
}

static void
model_sync(bus_dma_tag_t t, bus_dmamap_t m, bus_addr_t o, bus_size_t l, int op)
{
	int whole = (o == 0 && l == RING);

	if (m == &g_cq_map) {
		if (op == BUS_DMASYNC_POSTREAD && whole && old(&g_cq))
			g_cq_post = 1;
		if (op == BUS_DMASYNC_PREREAD && whole && cleared(&g_cq))
			g_cq_pre = 1;
	} else if (m == &g_sq_map) {
		if (op == BUS_DMASYNC_POSTWRITE && whole && old(&g_sq))
			g_sq_post = 1;
		if (op == BUS_DMASYNC_PREWRITE && whole && cleared(&g_sq))
			g_sq_pre = 1;
	}
}

static struct bus_dma_tag g_tag = {
	._dmamap_sync = model_sync,
};

int
main(void)
{
	g_sc.sc_dmat = &g_tag;
	g_sq.ndm_map = &g_sq_map;
	g_cq.ndm_map = &g_cq_map;
	g_sq.ndm_size = g_cq.ndm_size = RING;
	g_sq_map.dm_segs[0].ds_len = RING;	/* NVME_DMA_LEN */
	g_cq_map.dm_segs[0].ds_len = RING;
	g_sq.ndm_kva = CBMC_NEW_ARRAY(char, RING);
	g_cq.ndm_kva = CBMC_NEW_ARRAY(char, RING);
	g_sq.ndm_kva[0] = g_sq.ndm_kva[RING - 1] = 0x5a;
	g_cq.ndm_kva[0] = g_cq.ndm_kva[RING - 1] = 0x5a;
	g_q.q_sq_dmamem = &g_sq;
	g_q.q_cq_dmamem = &g_cq;

	nvme_q_reset(&g_sc, &g_q);

	__CPROVER_assert(g_cq_post,
	    "completion ring synced POSTREAD before the CPU clears it");
	__CPROVER_assert(g_sq_post,
	    "submission ring synced POSTWRITE before the CPU clears it");
	__CPROVER_assert(g_cq_pre,
	    "completion ring synced PREREAD after the clear");
	__CPROVER_assert(g_sq_pre,
	    "submission ring synced PREWRITE after the clear");
	return (0);
}
