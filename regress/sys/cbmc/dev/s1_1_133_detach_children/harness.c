/*
 * dev/s1_1_133_detach_children: mfii_attach() (error path after
 * config_found) and mfii_detach() in sys/dev/pci/mfii.c (patch 1.133) must
 * detach the SCSI children before the controller's resources go away.
 *
 * mfii.c is included and the real mfii_attach runs on a static softc with
 * the hardware modelled as in dev/s1_1_107_pci_context (firmware command
 * limit 4, register and dma memory models, no logical disks).  The
 * interrupt establishes.  config_found and mfii_syspd (which config_found's
 * the physical disk bus) are models that count attached children;
 * mfii_aen_register is a model that may fail (the attach error path under
 * test); mfii_create_sensors and bio_register succeed.
 * config_detach_children is a model that may refuse (nonzero, children
 * stay) or succeed (no child is left), for any flags (a forced detach can
 * fail in the kernel when a child's detach hook fails).
 *
 * The resource releases are models: pci_intr_disestablish and
 * mfii_dmamem_free assert that no child is attached any more (a child's
 * detach and shutdown flush issue commands that need the interrupt and
 * the frames), and that no dma area is released twice.  After attach the
 * harness calls the real mfii_detach with arbitrary flags, as autoconf does
 * on hot unplug or when the attach left the device.
 *
 * Property: no controller resource (interrupt, dma areas) is released while
 * a SCSI child is attached; a detach that returns an error has released
 * nothing; a detach after an attach that gave up is a no-op.
 *
 * Not covered: what the children do on detach; the arch specific interrupt
 * code; the sensor, bio and BBU teardown (1.131, 1.132); the AEN command
 * still outstanding in the firmware; pd_scsibus/sc_scsibus staying set
 * after a successful child detach (review note).
 */
#include "cbmc_harness.h"
#include "mfii.c"

static struct mfii_softc g_sc;
static struct pci_attach_args g_pa;
static struct scsibus_softc g_bus;
static char g_pc_object;
static char g_ih_object;
static int g_children;
static int g_released;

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
	__CPROVER_assert(g_children == 0,
	    "dma memory is released only after the SCSI children are detached");
	__CPROVER_assert(m->mdm_size != 0, "a dma area is released once");
	m->mdm_size = 0;
	g_released++;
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

int
model_syspd(struct mfii_softc *sc)
{
	g_children++;
	return (0);
}

int
model_aen_register(struct mfii_softc *sc)
{
	return (nondet_int());
}

int
model_bio_register(struct device *dev, int (*ioctl)(struct device *, u_long,
    caddr_t))
{
	return (0);
}

void
model_bio_unregister(struct device *dev)
{
}

struct device *
model_config_found(struct device *self, void *aux, cfprint_t print)
{
	g_children++;
	return ((struct device *)&g_bus);
}

int
model_detach_children(struct device *self, int flags)
{
	if (nondet_bool())
		return (nondet_int() | 1);
	g_children = 0;
	return (0);
}

void *
model_intr_establish(pci_chipset_tag_t pc, pci_intr_handle_t ih, int level,
    int (*func)(void *), void *arg, const char *what)
{
	return (&g_ih_object);
}

void
model_intr_disestablish(pci_chipset_tag_t pc, void *ih)
{
	__CPROVER_assert(g_children == 0,
	    "the interrupt is disestablished only after the SCSI children are detached");
	g_released++;
}

int
main(void)
{
	int rv, released;

	g_pa.pa_pc = &g_pc_object;
	g_pa.pa_tag = nondet_uint();

	mfii_attach(NULL, &g_sc.sc_dev, &g_pa);

	released = g_released;
	rv = mfii_detach(&g_sc.sc_dev, nondet_bool() ? DETACH_FORCE : 0);
	if (rv != 0)
		__CPROVER_assert(g_released == released,
		    "a refused detach releases nothing");
	return (0);
}
