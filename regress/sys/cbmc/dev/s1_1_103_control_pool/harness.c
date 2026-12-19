/*
 * dev/s1_1_103_control_pool: nvme_passthrough_cmd() and
 * nvme_refresh_sensors() in sys/dev/ic/nvme.c (patch 1.103) take their
 * command from the SCSI iopool and must return it through the pool, so
 * that a request that slept in the pool for a command is woken
 * (scsi_io_put runs the pool's queue); and they must take it through
 * the pool too, so that they do not take a command ahead of the
 * sleepers.
 *
 * nvme.c is included.  The softc is a static object with one command on
 * sc_ccb_list.  scsi_io_get/scsi_io_put are the models of the iopool: the
 * get takes the list head (NULL when empty, as for SCSI_NOSLEEP), the put
 * puts the command back and counts a run of the pool's queue.  The
 * driver's own nvme_ccb_get/nvme_ccb_put (the pool's backing store; other
 * code of the driver uses them directly for commands that are not the
 * pool's business) are models that fail when the code under test calls
 * them itself.  nvme_poll has an arbitrary result, nvme_dmamem_alloc may
 * fail, copyout, register reads and syncs have no effect.  main runs
 * either the passthrough (arbitrary opcode, data and status lengths up
 * to 16) or the sensor refresh.
 *
 * Properties: the code under test never calls nvme_ccb_get or
 * nvme_ccb_put itself (a command taken from the pool is returned to the
 * pool, one run of the pool's queue for each command returned), and the
 * one command is back on the list at the end.
 *
 * Not covered: the waiters themselves (scsi_iopool_run and the wakeup are
 * not modelled: the property is the call discipline that makes the
 * wakeup happen); the other nvme_ccb_get users (nvme_identify, the
 * queue-creation commands: they run before the pool is registered or in
 * polled attach context); nvme_poll's own use of the command.
 */
#include "cbmc_harness.h"
#include "nvme.c"

static struct nvme_softc g_sc;
static struct nvme_ccb g_ccb;
static struct nvme_queue g_admin_q;
static struct bus_dmamap g_map;
static char g_kva[4096];
static int g_in_pool, g_pool_runs, g_pool_gets;

struct nvme_dmamem *
model_dmamem_alloc(struct nvme_softc *sc, size_t size)
{
	struct nvme_dmamem *ndm;

	if (nondet_bool())
		return (NULL);
	ndm = CBMC_NEW(struct nvme_dmamem);
	ndm->ndm_size = size;
	ndm->ndm_map = &g_map;
	ndm->ndm_kva = g_kva;
	return (ndm);
}

void
model_dmamem_free(struct nvme_softc *sc, struct nvme_dmamem *ndm)
{
	free(ndm, M_DEVBUF, sizeof *ndm);
}

int
model_poll(struct nvme_softc *sc, struct nvme_queue *q, struct nvme_ccb *ccb,
    void (*fill)(struct nvme_softc *, struct nvme_ccb *, void *),
    u_int32_t ms)
{
	return (nondet_int());
}

static u_int32_t
model_read4(bus_space_handle_t h, bus_size_t o)
{
	return (nondet_uint());
}
static const struct x86_bus_space_ops g_ops = {
	.read_4 = model_read4,
};

void *
model_io_get(struct scsi_iopool *iopl, int flags)
{
	struct nvme_ccb *ccb = SIMPLEQ_FIRST(&g_sc.sc_ccb_list);

	if (ccb != NULL) {
		SIMPLEQ_REMOVE_HEAD(&g_sc.sc_ccb_list, ccb_entry);
		g_pool_gets++;
	}
	return (ccb);
}

void
model_io_put(struct scsi_iopool *iopl, void *io)
{
	SIMPLEQ_INSERT_HEAD(&g_sc.sc_ccb_list, (struct nvme_ccb *)io,
	    ccb_entry);
	g_pool_runs++;
}

void *
model_ccb_get(void *cookie)
{
	__CPROVER_assert(0, "a command is taken from the pool, not from the driver list");
	return (NULL);
}

void
model_ccb_put(void *cookie, void *ccb)
{
	__CPROVER_assert(0, "a command is returned through the pool, not to the driver list");
}

int
main(void)
{
	static struct nvme_pt_cmd pt;

	g_sc.sc_iot = &g_ops;
	g_sc.sc_admin_q = &g_admin_q;
	SIMPLEQ_INIT(&g_sc.sc_ccb_list);
	SIMPLEQ_INSERT_TAIL(&g_sc.sc_ccb_list, &g_ccb, ccb_entry);

	if (nondet_bool()) {
		pt.pt_opcode = nondet_uchar();
		pt.pt_databuflen = nondet_uint() % 17;
		pt.pt_statuslen = nondet_uint() % 17;
		nvme_passthrough_cmd(&g_sc, &pt, 0, 1);
	} else {
		nvme_refresh_sensors(&g_sc);
	}

	__CPROVER_assert(g_pool_gets == 1 && g_pool_runs == 1,
	    "the command is returned through the pool once");
	__CPROVER_assert(SIMPLEQ_FIRST(&g_sc.sc_ccb_list) == &g_ccb,
	    "the command is back on the list");
	return (0);
}
