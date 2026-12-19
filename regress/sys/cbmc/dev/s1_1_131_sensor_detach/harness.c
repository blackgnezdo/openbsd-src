/*
 * dev/s1_1_131_sensor_detach: mfii_detach() in sys/dev/pci/mfii.c
 * (patch 1.131) must stop the sensor task and the bio registration
 * before the softc and the sensor arrays are freed.
 *
 * mfii.c is included.  The real mfii_create_sensors runs on a static
 * softc (no BBU; one logical disk, target 1, in the configuration),
 * with sensor_task_register a model that hands out a task and counts it
 * as scheduled (a scheduled task runs mfii_refresh_sensors(sc) every
 * 10 s with the softc as its argument); sensor_task_unregister takes it
 * off.  When creation succeeded, the harness does what mfii_attach does
 * after it (bio_register: sc_ioctl set, registration counted), then
 * the real mfii_detach runs with the children detaching successfully
 * (config_detach_children model) and every resource release a model.
 * Neither the softc nor the sensor arrays are released by the models:
 * the free of the arrays is the real free in mfii_detach.
 *
 * Property: when mfii_detach returns 0, no sensor task is scheduled
 * and the bio registration is gone.
 *
 * Not covered: the task's own run (it unregisters itself, kern_sensors.c);
 * failure of sensor creation (patch 1.132's target); bio_lookup's use
 * of the device; the BBU sensors; arch specific interrupt release.
 */
#include "cbmc_harness.h"
#include "mfii.c"

static struct mfii_softc g_sc;
static char g_task_object;
static int g_task_scheduled;
static int g_bio_registered;

void
model_init_ld_sensor(struct mfii_softc *sc, int ld)
{
}

struct sensor_task *
model_task_register(void *arg, void (*func)(void *), unsigned int period)
{
	g_task_scheduled++;
	return ((struct sensor_task *)&g_task_object);
}

void
model_task_unregister(struct sensor_task *st)
{
	__CPROVER_assert(g_task_scheduled > 0, "only a scheduled task is unregistered");
	g_task_scheduled--;
}

void
model_bio_unregister(struct device *dev)
{
	g_bio_registered = 0;
}

int
model_detach_children(struct device *self, int flags)
{
	return (0);
}

void
model_dmamem_free(struct mfii_softc *sc, struct mfii_dmamem *m)
{
}

int
main(void)
{
	int rv;

	g_sc.sc_cfg = CBMC_NEW(struct mfi_conf);
	g_sc.sc_cfg->mfc_no_ld = 1;
	g_sc.sc_ld_cfg = CBMC_NEW_ARRAY(struct mfi_ld_cfg, 1);
	g_sc.sc_ld_cfg[0].mlc_prop.mlp_ld.mld_target = 1;
	g_sc.sc_ih = &g_task_object;

	if (mfii_create_sensors(&g_sc) != 0)
		return (0);
	/* mfii_attach: bio_register(&sc->sc_dev, mfii_ioctl) succeeded */
	g_sc.sc_ioctl = mfii_ioctl;
	g_bio_registered = 1;

	rv = mfii_detach(&g_sc.sc_dev, 0);

	__CPROVER_assert(rv == 0, "detach succeeds");
	__CPROVER_assert(g_task_scheduled == 0,
	    "no sensor task is left scheduled after detach");
	__CPROVER_assert(g_bio_registered == 0,
	    "the bio registration is removed by detach");
	return (0);
}
