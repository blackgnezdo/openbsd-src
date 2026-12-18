/*
 * dev/s1_1_105_ready_read: nvme_ready() of sys/dev/ic/nvme.c (patch 1.105)
 * never reports a controller as ready from a status register read of
 * all ones.
 *
 * nvme.c is included.  The softc is one static object; the register file
 * is a bus_space tag whose read_4 returns an arbitrary 32 bit value (a
 * surprise-removed PCIe device reads 0xffffffff, a live controller any
 * CSTS value) and records the last value read.  delay() and the barrier
 * have no body.  sc_rdy_to (CAP.TO, a controller-supplied 8 bit count) is
 * 0..2 here, rdy is the value the callers pass (0 from nvme_disable, or
 * NVME_CSTS_RDY from nvme_enable/nvme_resume).
 *
 * Property: if nvme_ready returns 0 ("ready"), the register value that
 * ended the wait was not 0xffffffff and had RDY equal to the requested
 * state; any other outcome returns 1.
 *
 * Not covered: the callers of nvme_ready (nvme_enable, nvme_disable,
 * nvme_shutdown) and what they do with the result; real time (delay is
 * not modelled, the loop bound is sc_rdy_to + 1 reads); CSTS bits other
 * than RDY.
 */
#include "cbmc_harness.h"
#include "nvme.c"

static u_int32_t g_last;
static int g_nreads;

static u_int32_t
model_read4(bus_space_handle_t h, bus_size_t o)
{
	u_int32_t v = nondet_uint();

	g_last = v;
	g_nreads++;
	return (v);
}

static void
model_delay(int us)
{
}
void (*delay_func)(int) = model_delay;

static const struct x86_bus_space_ops g_ops = {
	.read_4 = model_read4,
};

int
main(void)
{
	static struct nvme_softc sc;
	u_int32_t rdy = nondet_bool() ? NVME_CSTS_RDY : 0;
	int rv;

	sc.sc_iot = &g_ops;
	sc.sc_rdy_to = nondet_uint() % 3;

	rv = nvme_ready(&sc, rdy);

	__CPROVER_assert(g_nreads >= 1 && g_nreads <= sc.sc_rdy_to + 2,
	    "nvme_ready reads CSTS at least once and at most sc_rdy_to + 2 times");
	__CPROVER_assert(rv == 0 || rv == 1, "nvme_ready returns 0 or 1");
	if (rv == 0) {
		__CPROVER_assert(g_last != 0xffffffff,
		    "nvme_ready: ready is never reported from an all-ones CSTS read");
		__CPROVER_assert((g_last & NVME_CSTS_RDY) == rdy,
		    "nvme_ready: ready only when RDY has the requested state");
	}
	return (0);
}
