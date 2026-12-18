/*
 * dev/s1_1_161_poll_timeout: nvme_poll() of sys/dev/ic/nvme.c (patch
 * 1.161) waits for the whole timeout it is given; the conversion of the
 * timeout from milliseconds to microseconds does not wrap.
 *
 * nvme.c is included.  The submit side is a no-op model (nvme_q_submit);
 * nvme_q_complete is a model with the real function's tail: at its k-th
 * call the controller completes the command, which stores arbitrary CQE
 * flags (here with a non-zero status code) in ccb_cqe_flags and calls
 * ccb_done (nvme_poll_done, then the caller's done).  k is 1..120, i.e.
 * the controller answers within 1200 us.  ms is 4294968 or 4294969: the
 * smallest values for which ms * 1000 does not fit u_int32_t (it wraps to
 * 704 and 1704, so a 32 bit multiplication allows 71 and 171 loop
 * iterations).  Larger ms wrap to larger values and would need a longer
 * unwind; every value above 4294967 gives the same wrong result for a
 * completion later than the wrapped time.  The caller is a SCSI_POLL
 * command with xs->timeout = ms (nvme_scsi_io, nvme.c:718).
 *
 * Property: the completion that arrives within the timeout is seen by
 * nvme_poll, which returns its status flags (not a premature timeout
 * with the status of an unfinished command).
 *
 * Not covered: ms = 0, small ms (the loop count for those is ms * 100
 * and does not differ between the versions), timeouts of 71 minutes in
 * the real driver (no caller passes one; the SCSI layer's xs->timeout is
 * a u_int in ms), the real queue code, locks.
 */
#include "cbmc_harness.h"
#include "nvme.c"

static struct nvme_softc g_sc;
static struct nvme_ccb *g_ccb;
static unsigned g_k, g_calls;
static int g_completed, g_done_calls;
static u_int16_t g_hw_flags;

void model_done(struct nvme_softc *, struct nvme_ccb *);

void
model_fill(struct nvme_softc *sc, struct nvme_ccb *ccb, void *slot)
{
}

void
model_q_submit(struct nvme_softc *sc, struct nvme_queue *q,
    struct nvme_ccb *ccb, void (*fill)(struct nvme_softc *,
    struct nvme_ccb *, void *))
{
}

int
model_q_complete(struct nvme_softc *sc, struct nvme_queue *q)
{
	if (++g_calls == g_k) {
		g_hw_flags = nondet_ushort() | 0x0100;	/* SC != 0 */
		g_ccb->ccb_cqe_flags = g_hw_flags;
		g_completed = 1;
		/* ccb_done is nvme_poll_done while the poll waits */
		nvme_poll_done(sc, g_ccb);
		return (1);
	}
	return (0);
}

void
model_done(struct nvme_softc *sc, struct nvme_ccb *ccb)
{
	g_done_calls++;
}

void
model_delay(int us)
{
}
void (*delay_func)(int) = model_delay;

int
main(void)
{
	struct nvme_ccb *ccb = CBMC_NEW(struct nvme_ccb);
	u_int32_t ms = 4294968 + nondet_uint() % 2;
	int rv;

	g_ccb = ccb;
	g_k = 1 + nondet_uint() % 120;
	ccb->ccb_done = model_done;
	ccb->ccb_cookie = CBMC_NEW(struct nvme_sqe_q);

	rv = nvme_poll(&g_sc, NULL, ccb, model_fill, ms);

	__CPROVER_assert(g_completed,
	    "nvme_poll: a completion within the timeout is not missed");
	__CPROVER_assert(g_done_calls == 1 &&
	    rv == (g_hw_flags & ~NVME_CQE_PHASE),
	    "nvme_poll returns the status of the completion");
	return (0);
}
