/*
 * dev/s1_1_107_pci_context: mfii_attach() in sys/dev/pci/mfii.c (patch 1.107)
 * hands the PCI chipset tag of its own attach args to the interrupt code.
 *
 * mfii.c is included and the real mfii_attach runs on a static softc, with
 * the hardware modelled: firmware command limit 4 (OSP3), OSP2 0, register
 * reads/writes and dma memory models (dma memory is a CBMC_NEW array of the
 * requested size, the sizes are constants here), mfii_init_ccb,
 * mfii_initialise_firmware and mfii_get_info succeed, mfii_get_cfg leaves a
 * zeroed controller configuration (no logical disks).  pci_mapreg_map and
 * the interrupt mapping may fail (those paths return from attach).
 * pci_intr_establish is a model: it is the first user of sc->sc_pc, and
 * asserts that the chipset tag it is given is the one the caller passed
 * in pa->pa_pc (a non-NULL object).  It fails (NULL), so attach unwinds
 * through free_sgl.
 *
 * Property: when mfii_attach reaches the interrupt establish, the chipset
 * tag it passes is pa_pc (arm64's pci_intr_establish dereferences it; a
 * zero sc_pc is a NULL dereference there).
 *
 * Not covered: the arch specific pci_intr_establish; the rest of attach
 * after the interrupt (config_found, aen, sensors); sc_tag (nothing reads
 * it in the code under test).
 */
#include "cbmc_harness.h"
#include "mfii.c"

static struct mfii_softc g_sc;
static struct pci_attach_args g_pa;
static char g_pc_object;

const struct mfii_iop *
model_find_iop(struct pci_attach_args *pa)
{
	return (&mfii_iop_35);
}

u_int32_t
model_read(struct mfii_softc *sc, bus_size_t r)
{
	if (r == MFII_OSP3)
		return (4);
	if (r == MFII_OSP2)
		return (0);
	return (nondet_uint());
}

u_int32_t
model_fw_state(struct mfii_softc *sc)
{
	return (nondet_uint());
}

struct mfii_dmamem *
model_dmamem_alloc(struct mfii_softc *sc, size_t size)
{
	struct mfii_dmamem *m = CBMC_NEW(struct mfii_dmamem);

	m->mdm_size = size;
	m->mdm_kva = CBMC_NEW_ARRAY(char, size);
	return (m);
}

void
model_dmamem_free(struct mfii_softc *sc, struct mfii_dmamem *m)
{
}

int
model_ok(struct mfii_softc *sc)
{
	return (0);
}

int
model_get_cfg(struct mfii_softc *sc)
{
	sc->sc_cfg = CBMC_NEW(struct mfi_conf);
	return (0);
}

void *
model_intr_establish(pci_chipset_tag_t pc, pci_intr_handle_t ih, int level,
    int (*func)(void *), void *arg, const char *what)
{
	__CPROVER_assert(pc == g_pa.pa_pc,
	    "pci_intr_establish gets the attach args' chipset tag");
	return (NULL);
}

int
main(void)
{
	g_pa.pa_pc = &g_pc_object;
	g_pa.pa_tag = nondet_uint();

	mfii_attach(NULL, &g_sc.sc_dev, &g_pa);
	return (0);
}
