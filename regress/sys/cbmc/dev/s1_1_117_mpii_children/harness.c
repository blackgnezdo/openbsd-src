/*
 * dev/s1_1_117_mpii_children: mpii_detach() of sys/dev/pci/mpii.c (patch 1.117).
 * mpii.c is included (the softc is defined in it).
 *
 * Property: mpii_detach detaches its scsibus children before releasing the interrupt handler and unmapping registers, and when a child refuses it returns that error with the interrupt handler and mapping untouched.
 *
 * Model: config_detach_children is a model that fails (EBUSY) or
 * succeeds (arbitrary); pci_intr_disestablish and bus_space_unmap are
 * counting models that assert the children are already detached.
 * Not covered: the real config_detach_children and scsibus teardown (see 1.10 for the scsi_detach_link order); other attach failure states (sc_ih NULL, sc_ios 0).
 */
#include "cbmc_harness.h"
#include "mpii.c"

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

int
main(void)
{
	struct mpii_softc *sc = CBMC_NEW(struct mpii_softc);

	sc->sc_ih = CBMC_NEW(char);
	sc->sc_ios = 16;
	int rv;

	rv = mpii_detach((struct device *)sc, nondet_int() ? DETACH_FORCE : 0);
	if (rv != 0) {
		__CPROVER_assert(g_cdc == 1 && rv == g_cdc_rv,
		    "mpii: child detach error returned");
		__CPROVER_assert(g_dis == 0 && g_unmap == 0 && sc->sc_ih != NULL &&
		    sc->sc_ios != 0, "mpii: adapter intact after a refused detach");
	} else {
		__CPROVER_assert(g_dis == 1 && g_unmap == 1 && sc->sc_ih == NULL &&
		    sc->sc_ios == 0, "mpii: adapter released after the children");
	}
	return (0);
}
