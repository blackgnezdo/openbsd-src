/*
 * dev/s1_1_130_control_detach: nvme_attach() and nvme_activate() in
 * sys/dev/ic/nvme.c (patch 1.130).  Attach registers a periodic sensor
 * task (argument: the softc), installs the sensor device and registers
 * the bio ioctl; when the controller is deactivated (detach) all three
 * must be undone before the softc can be freed.
 *
 * nvme.c is included and the real nvme_attach runs on a static softc.
 * The hardware steps (disable, enable, identify, queue and command
 * allocation, queue creation) are models that succeed (identify reports
 * one namespace); register reads are arbitrary, so the early exits of
 * attach (invalid mapping, page size) are explored too.  The sensor
 * task, sensor device and bio registration are models that count what is
 * registered: sensor_task_register may fail (attach then unwinds and
 * returns 1, which ends the run: the failure path frees the queues, not
 * under test), unregistering a task that is not registered is an error,
 * and so is installing or removing the sensor device twice.  After a
 * successful attach the real nvme_activate(DVACT_DEACTIVATE) runs (twice
 * on some paths: a repeated deactivation must not unregister again);
 * config_activate_children is a model.
 *
 * Property: after nvme_activate(DVACT_DEACTIVATE) no sensor task is
 * registered (it would call nvme_refresh_sensors on freed memory), the
 * sensor device is no longer installed and the bio registration is gone.
 *
 * Not covered: the task's own execution; nvme_pci_detach (it does not
 * disestablish the interrupt, review note); a task that is running while
 * unregister is called (kern_sensors.c waits for it); the hibernate queue;
 * the failure paths of attach.
 */
#include "cbmc_harness.h"
#include "nvme.c"

static struct nvme_softc g_sc;
static struct nvme_queue g_q;
static char g_task_object;
static int g_tasks, g_installed, g_bio;

static u_int32_t
model_read4(bus_space_handle_t h, bus_size_t o)
{
	return (nondet_uint());
}

static void
model_write4(bus_space_handle_t h, bus_size_t o, u_int32_t v)
{
}

static const struct x86_bus_space_ops g_ops = {
	.read_4 = model_read4,
	.write_4 = model_write4,
};

int
model_ok(struct nvme_softc *sc)
{
	return (0);
}

int
model_ok_q(struct nvme_softc *sc, struct nvme_queue *q)
{
	return (0);
}

struct nvme_queue *
model_q_alloc(struct nvme_softc *sc, u_int16_t id, u_int entries, u_int dstrd)
{
	return (&g_q);
}

void
model_q_free(struct nvme_softc *sc, struct nvme_queue *q)
{
}

int
model_ccbs_alloc(struct nvme_softc *sc, u_int nccbs)
{
	return (0);
}

void
model_ccbs_free(struct nvme_softc *sc, unsigned int nccbs)
{
}

int
model_identify(struct nvme_softc *sc, u_int mps)
{
	sc->sc_nn = 1;
	return (0);
}

struct sensor_task *
model_task_register(void *arg, void (*func)(void *), unsigned int period)
{
	if (nondet_bool())
		return (NULL);
	g_tasks++;
	return ((struct sensor_task *)&g_task_object);
}

void
model_task_unregister(struct sensor_task *st)
{
	__CPROVER_assert(g_tasks > 0, "only a registered sensor task is unregistered");
	g_tasks--;
}

void
model_install(struct ksensordev *dev)
{
	__CPROVER_assert(!g_installed, "sensor device installed once");
	g_installed = 1;
}

void
model_deinstall(struct ksensordev *dev)
{
	__CPROVER_assert(g_installed, "only an installed sensor device is removed");
	g_installed = 0;
}

int
model_bio_register(struct device *dev, int (*ioctl)(struct device *, u_long,
    caddr_t))
{
	g_bio = 1;
	return (0);
}

void
model_bio_unregister(struct device *dev)
{
	g_bio = 0;
}

int
model_activate_children(struct device *self, int act)
{
	return (0);
}

int
main(void)
{
	g_sc.sc_iot = &g_ops;

	if (nvme_attach(&g_sc) != 0)
		return (0);

	nvme_activate(&g_sc, DVACT_DEACTIVATE);
	if (nondet_bool())
		nvme_activate(&g_sc, DVACT_DEACTIVATE);

	__CPROVER_assert(g_tasks == 0,
	    "no sensor task is left registered after deactivation");
	__CPROVER_assert(!g_installed,
	    "the sensor device is removed by deactivation");
	__CPROVER_assert(!g_bio,
	    "the bio registration is removed by deactivation");
	return (0);
}
