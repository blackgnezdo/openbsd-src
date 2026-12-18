/*
 * dev/s1_1_102_alloc_unwind: the three allocation failure paths of
 * sys/dev/ic/nvme.c fixed by patch 1.102: nvme_ccbs_alloc() (PRP list
 * allocation), nvme_scsi_probe() and nvme_identify() (identify buffer).
 *
 * nvme.c is included.  main picks one of the three at random.  The
 * softc is a static object with a ccb list (two ccbs, or none for
 * nvme_ccbs_alloc) and a bus_dma tag whose dmamap_create/destroy are
 * models that succeed.  nvme_dmamem_alloc is a model that fails
 * (returns NULL) or returns a dmamem with a static map and a static
 * kva buffer; nvme_dmamem_free a model that only free(9)s the dmamem
 * (the real one calls bus_dma methods).  nvme_poll is a model returning
 * an arbitrary status.  scsi_io_get/put are models over nvme_ccb_get/put
 * (the iopool the softc registers).  The heap is checked with
 * --memory-leak-check.
 *
 * Properties: no NULL dereference of the failed allocation; when the
 * function fails, it has released what it took: the ccbs it got are
 * back on the list (all three), and nvme_ccbs_alloc has freed sc_ccbs
 * (no leak); when nvme_ccbs_alloc succeeds, nvme_ccbs_free (the
 * kernel's teardown, called by the harness) frees everything it
 * allocated with matching sizes.  The namespace identify copy that
 * nvme_scsi_probe commits on success is released by nvme_scsi_free; the
 * model buffer is zero so no namespace is ever committed (ENXIO).
 *
 * Not covered: bus_dma failures (dmamap_create failing, its unwind in
 * nvme_ccbs_alloc), the success paths of probe beyond ENXIO, the
 * callers' handling of the error returns (nvme_attach goto free_admin_q),
 * nccbs other than 2, sc_max_prpl other than 1.
 */
#include "cbmc_harness.h"
#include "nvme.c"

static struct nvme_softc g_sc;
static struct bus_dmamap g_map;
static char g_kva[4096];
static struct nvm_identify_namespace g_idns;
static struct nvm_identify_controller g_idc;

struct nvme_dmamem *
model_dmamem_alloc(struct nvme_softc *sc, size_t size)
{
	struct nvme_dmamem *ndm;

	if (nondet_bool())
		return (NULL);
	ndm = CBMC_NEW(struct nvme_dmamem);
	ndm->ndm_size = size;
	ndm->ndm_map = &g_map;
	ndm->ndm_kva = (size == sizeof(g_idc)) ? (caddr_t)&g_idc :
	    (size == sizeof(g_idns)) ? (caddr_t)&g_idns : g_kva;
	return (ndm);
}

void
model_dmamem_free(struct nvme_softc *sc, struct nvme_dmamem *ndm)
{
	/* nvme_dmamem_free without the bus_dma method calls */
	free(ndm, M_DEVBUF, sizeof *ndm);
}

int
model_poll(struct nvme_softc *sc, struct nvme_queue *q, struct nvme_ccb *ccb,
    void (*fill)(struct nvme_softc *, struct nvme_ccb *, void *),
    u_int32_t ms)
{
	return (nondet_int());
}

void *
model_io_get(struct scsi_iopool *iopl, int flags)
{
	return (nvme_ccb_get(&g_sc));
}

void
model_io_put(struct scsi_iopool *iopl, void *io)
{
	nvme_ccb_put(&g_sc, io);
}

static int
model_dmamap_create(bus_dma_tag_t t, bus_size_t size, int nsegs,
    bus_size_t maxsegsz, bus_size_t boundary, int flags, bus_dmamap_t *dmamp)
{
	*dmamp = &g_map;
	return (0);
}

static void
model_dmamap_destroy(bus_dma_tag_t t, bus_dmamap_t map)
{
}

static struct bus_dma_tag g_tag = {
	._dmamap_create = model_dmamap_create,
	._dmamap_destroy = model_dmamap_destroy,
};

int
main(void)
{
	static struct nvme_ccb ccbs[2];
	static struct nvme_namespace ns[2];
	static struct scsibus_softc bus;
	static struct scsi_link link;
	unsigned which = nondet_uint() % 3;
	int rv, i;

	g_sc.sc_dmat = &g_tag;
	g_sc.sc_mps = 4096;
	g_sc.sc_mdts = MAXPHYS;
	g_sc.sc_max_prpl = 1;
	g_sc.sc_namespaces = ns;
	SIMPLEQ_INIT(&g_sc.sc_ccb_list);

	if (which == 0) {
		rv = nvme_ccbs_alloc(&g_sc, 2);
		if (rv == 0) {
			/* what nvme_attach's error paths and detach do */
			nvme_ccbs_free(&g_sc, 2);
		} else {
			__CPROVER_assert(SIMPLEQ_FIRST(&g_sc.sc_ccb_list) == NULL,
			    "failed nvme_ccbs_alloc leaves no ccb on the list");
		}
		return (0);
	}

	for (i = 0; i < 2; i++)
		SIMPLEQ_INSERT_TAIL(&g_sc.sc_ccb_list, &ccbs[i], ccb_entry);

	if (which == 1) {
		bus.sb_adapter_softc = &g_sc;
		link.bus = &bus;
		link.target = nondet_uint() % 2;
		rv = nvme_scsi_probe(&link);
	} else {
		rv = nvme_identify(&g_sc, 12);
	}

	__CPROVER_assert(SIMPLEQ_FIRST(&g_sc.sc_ccb_list) != NULL &&
	    SIMPLEQ_NEXT(SIMPLEQ_FIRST(&g_sc.sc_ccb_list), ccb_entry) != NULL &&
	    SIMPLEQ_NEXT(SIMPLEQ_NEXT(SIMPLEQ_FIRST(&g_sc.sc_ccb_list),
	    ccb_entry), ccb_entry) == NULL,
	    "every ccb taken is returned to the free list");
	return (0);
}
