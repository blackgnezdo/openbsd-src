/*
 * dev/s1_1_160_ccb_zero: nvme_ccbs_alloc() of sys/dev/ic/nvme.c (fixup
 * for series1 1.160) hands out ccbs whose ccb_flags (NVME_CCB_ORPHAN,
 * NVME_CCB_PUTWAIT, protected by sc_ccb_mtx) start at 0, because the
 * array is allocated with M_ZERO.  Without it a ccb could start out
 * orphaned: nvme_ccb_put would then defer it for ever and the ccb would
 * never return to the free list.
 *
 * nvme.c is included.  mallocarray is a model that honours M_ZERO and
 * otherwise returns arbitrary contents (the kernel's malloc does not
 * clear the memory); nvme_dmamem_alloc is a model that succeeds with a
 * small kva; bus_dmamap_create goes through a tag whose create succeeds.  Two ccbs.
 * Properties: after nvme_ccbs_alloc, every ccb has ccb_flags == 0, a
 * zero ccb_cqe_flags, and a command taken with nvme_ccb_get and given
 * back with nvme_ccb_put is on the free list again.
 *
 * Not covered: failure of any allocation (the free_maps path), more than
 * two ccbs, the real allocator; the other fields of the ccb.
 */
#include "cbmc_harness.h"
#include "nvme.c"

void *
model_mallocarray(size_t nmemb, size_t size, int type, int flags)
{
	struct nvme_ccb *p = CBMC_NEW_ARRAY(struct nvme_ccb, nmemb);
	size_t i;

	if (!ISSET(flags, M_ZERO))
		for (i = 0; i < nmemb; i++) {
			p[i].ccb_flags = nondet_uint();
			p[i].ccb_cqe_flags = nondet_ushort();
		}
	return (p);
}

struct nvme_dmamem *
model_dmamem_alloc(struct nvme_softc *sc, size_t size)
{
	struct nvme_dmamem *ndm = CBMC_NEW(struct nvme_dmamem);

	ndm->ndm_size = size;
	ndm->ndm_map = CBMC_NEW(struct bus_dmamap);
	ndm->ndm_kva = CBMC_NEW_ARRAY(char, 64);
	return (ndm);
}

int
model_dmamap_create(bus_dma_tag_t t, bus_size_t s, int n, bus_size_t m,
    bus_size_t b, int f, bus_dmamap_t *p)
{
	*p = NULL;
	return (0);
}

static struct nvme_softc g_sc;

int
main(void)
{
	struct nvme_ccb *ccb;
	u_int i;

	SIMPLEQ_INIT(&g_sc.sc_ccb_list);
	g_sc.sc_dmat = CBMC_NEW(struct bus_dma_tag);
	g_sc.sc_dmat->_dmamap_create = model_dmamap_create;
	g_sc.sc_max_prpl = 1;
	__CPROVER_assert(nvme_ccbs_alloc(&g_sc, 2) == 0, "ccbs allocated");
	for (i = 0; i < 2; i++) {
		__CPROVER_assert(g_sc.sc_ccbs[i].ccb_flags == 0,
		    "a new ccb is not orphaned");
		__CPROVER_assert(g_sc.sc_ccbs[i].ccb_cqe_flags == 0,
		    "a new ccb has no stale completion status");
	}
	ccb = nvme_ccb_get(&g_sc);
	__CPROVER_assert(ccb != NULL, "a ccb can be taken");
	nvme_ccb_put(&g_sc, ccb);
	__CPROVER_assert(SIMPLEQ_FIRST(&g_sc.sc_ccb_list) == ccb,
	    "a ccb that was put back is on the free list");
	return (0);
}
