/*
 * dev/s1_1_132_sensor_alloc: mfii_create_sensors() in sys/dev/pci/mfii.c
 * (patch 1.132) must leave the softc usable when it fails.
 *
 * mfii.c is included.  The real mfii_create_sensors runs on a static softc
 * (no BBU; one logical disk, target 1, in the configuration).  Its two
 * failure sources are the real ones: mallocarray(M_NOWAIT) of the sensor
 * array (common allocator model, may return NULL) and
 * sensor_task_register, a model that may return NULL.  sensor_attach and
 * sensor_detach are models that count the sensors attached to the sensor
 * device and read the ksensor they are given (so a sensor in a freed
 * array is a use after free).  mfii_init_ld_sensor is a model that writes
 * sc_sensors[target], as the real one does.
 *
 * When creation failed (attach ignores the return value of
 * mfii_create_sensors, mfii.c "if (mfii_create_sensors(sc) != 0) printf"),
 * the harness drives what the controller does afterwards: a firmware
 * event that adds the logical disk (mfii_aen_ld_update), one that removes
 * it again, and mfii_detach.  Neither the softc nor the sensor arrays are
 * released by the models: the free of the arrays is the real free.
 *
 * Property: after a failed mfii_create_sensors no sensor is left attached,
 * and the later event handlers and detach touch no freed sensor array and
 * free nothing twice.
 *
 * Not covered: the sensor_attach/sensor_detach list code (kern_sensors.c);
 * the BBU sensors; scsi_get_link inside the real mfii_init_ld_sensor;
 * success of creation followed by events (patch 1.131's target).
 */
#include "cbmc_harness.h"
#include "mfii.c"

static struct mfii_softc g_sc;
static struct scsibus_softc g_bus;
static char g_task_object;
static int g_attached;
static int g_nld;

void
model_init_ld_sensor(struct mfii_softc *sc, int ld)
{
	int target = sc->sc_ld_cfg[ld].mlc_prop.mlp_ld.mld_target;

	sc->sc_sensors[target].type = SENSOR_DRIVE;
}

struct sensor_task *
model_task_register(void *arg, void (*func)(void *), unsigned int period)
{
	if (nondet_bool())
		return (NULL);
	return ((struct sensor_task *)&g_task_object);
}

void
model_task_unregister(struct sensor_task *st)
{
}

void
model_sensor_attach(struct ksensordev *dev, struct ksensor *s)
{
	s->status = SENSOR_S_UNKNOWN;
	g_attached++;
}

void
model_sensor_detach(struct ksensordev *dev, struct ksensor *s)
{
	__CPROVER_assert(g_attached > 0, "only an attached sensor is detached");
	s->status = SENSOR_S_UNKNOWN;
	g_attached--;
}

void
model_bio_unregister(struct device *dev)
{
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
model_get_cfg(struct mfii_softc *sc)
{
	sc->sc_cfg = CBMC_NEW(struct mfi_conf);
	sc->sc_cfg->mfc_no_ld = g_nld;
	sc->sc_ld_cfg = CBMC_NEW_ARRAY(struct mfi_ld_cfg, 1);
	sc->sc_ld_cfg[0].mlc_prop.mlp_ld.mld_target = 1;
	return (0);
}

int
main(void)
{
	g_sc.sc_cfg = CBMC_NEW(struct mfi_conf);
	g_sc.sc_cfg->mfc_no_ld = 1;
	g_sc.sc_ld_cfg = CBMC_NEW_ARRAY(struct mfi_ld_cfg, 1);
	g_sc.sc_ld_cfg[0].mlc_prop.mlp_ld.mld_target = 1;
	g_sc.sc_ih = &g_task_object;
	g_sc.sc_scsibus = &g_bus;

	if (mfii_create_sensors(&g_sc) == 0)
		return (0);

	__CPROVER_assert(g_attached == 0,
	    "a failed mfii_create_sensors leaves no sensor attached");

	/* firmware event: logical disk 1 appears, then goes away again */
	memset(g_sc.sc_target_lds, -1, sizeof(g_sc.sc_target_lds));
	g_nld = 1;
	mfii_aen_ld_update(&g_sc);
	g_nld = 0;
	mfii_aen_ld_update(&g_sc);

	mfii_detach(&g_sc.sc_dev, 0);
	return (0);
}
