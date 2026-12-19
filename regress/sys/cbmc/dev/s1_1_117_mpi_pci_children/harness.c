/*
 * dev/s1_1_117_mpi_pci_children: mpi_pci_detach() of sys/dev/pci/mpi_pci.c (patch 1.117).
 * mpi_pci.c is included (the softc is defined in it).
 *
 * Property: mpi_pci_detach detaches its scsibus children before mpi_detach, the interrupt handler release and the unmap, and when a child refuses it returns that error with the adapter untouched.
 *
 * Model: config_detach_children is a model that fails (EBUSY) or
 * succeeds (arbitrary); pci_intr_disestablish and bus_space_unmap are
 * counting models that assert the children are already detached.
 * Not covered: the real config_detach_children; the early returns for pinned dma (EBUSY) and an unmapped adapter (no children).
 */
#include "cbmc_harness.h"
#include "mpi_pci.c"

static int g_cdc, g_cdc_rv, g_children_gone, g_dis, g_unmap;

int
model_cdc(struct device *self, int flags)
{
	g_cdc++;
	g_cdc_rv = nondet_int() ? EBUSY : 0;
	if (g_cdc_rv == 0)
		g_children_gone = 1;
	return (g_cdc_rv);
}


void
model_dis(pci_chipset_tag_t pc, void *ih)
{
	__CPROVER_assert(g_children_gone,
	    "scsi children detached before the interrupt handler is released");
	g_dis++;
}

void
model_unmap(bus_space_tag_t t, bus_space_handle_t h, bus_size_t s)
{
	__CPROVER_assert(g_children_gone,
	    "scsi children detached before the registers are unmapped");
	g_unmap++;
}

void
model_mpi_detach(struct mpi_softc *sc)
{
	__CPROVER_assert(g_children_gone,
	    "scsi children detached before mpi_detach");
}

int
main(void)
{
	struct mpi_pci_softc *psc = CBMC_NEW(struct mpi_pci_softc);
	struct mpi_softc *sc = &psc->psc_mpi;

	psc->psc_ih = CBMC_NEW(char);
	sc->sc_ios = 16;
	sc->sc_dma_pinned = 0;
	int rv;

	rv = mpi_pci_detach((struct device *)psc, nondet_int() ? DETACH_FORCE : 0);
	if (rv != 0) {
		__CPROVER_assert(g_cdc == 1 && rv == g_cdc_rv,
		    "mpi_pci: child detach error returned");
		__CPROVER_assert(g_dis == 0 && g_unmap == 0 && psc->psc_ih != NULL &&
		    sc->sc_ios != 0, "mpi_pci: adapter intact after a refused detach");
	} else {
		__CPROVER_assert(g_dis == 1 && g_unmap == 1 && psc->psc_ih == NULL &&
		    sc->sc_ios == 0, "mpi_pci: adapter released after the children");
	}
	return (0);
}
