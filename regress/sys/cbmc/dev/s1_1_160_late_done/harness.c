/*
 * dev/s1_1_160_late_done: nvme_poll() of sys/dev/ic/nvme.c (patch
 * 1.160) returns the status of the completion it waited for, and hands
 * the command back with its own completion callback and cookie restored.
 *
 * nvme.c is included.  The caller (nvme_identify, nvme_q_create, the
 * polled SCSI paths) sets ccb_done = model_done and ccb_cookie to an
 * object of its own, here a struct nvme_sqe_q as in nvme_q_create.  The
 * submit side is a model that does nothing (nvme_q_submit); nvme_q_complete
 * is a model with the real function's tail: when the controller completes
 * the command it stores the CQE flags (arbitrary, phase bit included) in
 * ccb_cqe_flags and calls ccb->ccb_done.  The completion arrives at the
 * k-th call (k = 1..3) or never within the polling time (k = 0: timeout;
 * ms = 1 gives 100 loop iterations).  model_done is the caller's callback:
 * it records the flags it was entered with and, as a completion that
 * frees the command does (the SCSI path's done returns the ccb to the
 * pool, where another CPU reuses it), overwrites ccb_cqe_flags.
 * After nvme_poll returns, a late CQE of the same command (only after a
 * timeout) is delivered through ccb->ccb_done.
 *
 * This target checks the caveat of the review of 1.160: after a poll
 * timeout nvme_poll calls the caller's done callback itself, and when the
 * controller completes the command later, nvme_q_complete calls it
 * again.  Property: the caller's completion callback runs at most once
 * for one submitted command.  Same model as dev/s1_1_160_poll_result,
 * which checks the properties of the patch itself.
 *
 * Properties of s1_1_160_poll_result: model_done is entered with ccb_done and ccb_cookie as the
 * caller set them; nvme_poll returns the flags ccb_cqe_flags had when
 * model_done was entered, without the phase bit; a late CQE reaches the
 * caller's callback, not nvme_poll_done with the caller's cookie taken
 * for the on-stack poll state (an out of bounds write through it).
 *
 * Not covered: a second call of model_done after a timeout (see
 * dev/s1_1_160_late_done); the real submit/complete queue code; locks;
 * the other contents of ccb; ms = 0 (no timeout), which no caller passes
 * for a command that can fail to complete.
 */
#include "cbmc_harness.h"
#include "nvme.c"

static struct nvme_softc g_sc;
static struct nvme_ccb *g_ccb;
static void *g_cookie;
static unsigned g_k, g_calls;
static int g_done_calls;
static u_int16_t g_flags_in_done;

void model_done(struct nvme_softc *, struct nvme_ccb *);

/* ccb->ccb_done(sc, ccb) for the two callbacks it can hold here */
void
call_done(struct nvme_softc *sc, struct nvme_ccb *ccb)
{
	if (ccb->ccb_done == nvme_poll_done)
		nvme_poll_done(sc, ccb);
	else if (ccb->ccb_done == model_done)
		model_done(sc, ccb);
	else if (ccb->ccb_done == nvme_poll_orphan)
		nvme_poll_orphan(sc, ccb);
	else
		__CPROVER_assert(0, "ccb_done is nvme_poll_done, nvme_poll_orphan or model_done");
}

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
	if (g_k != 0 && ++g_calls == g_k) {
		g_ccb->ccb_cqe_flags = nondet_ushort();
		call_done(sc, g_ccb);
		return (1);
	}
	return (0);
}

void
model_done(struct nvme_softc *sc, struct nvme_ccb *ccb)
{
	__CPROVER_assert(ccb->ccb_done != nvme_poll_done,
	    "nvme_poll: completion callback restored before it is called");
	__CPROVER_assert(ccb->ccb_cookie == g_cookie,
	    "nvme_poll: cookie restored before the callback is called");
	g_done_calls++;
	g_flags_in_done = ccb->ccb_cqe_flags;
	ccb->ccb_cqe_flags = nondet_ushort();	/* ccb freed and reused */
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
	int rv;

	g_ccb = ccb;
	SIMPLEQ_INIT(&g_sc.sc_ccb_list);
	g_k = nondet_uint() % 4;
	g_cookie = CBMC_NEW(struct nvme_sqe_q);
	ccb->ccb_done = model_done;
	ccb->ccb_cookie = g_cookie;
	ccb->ccb_cqe_flags = nondet_ushort();	/* stale from an earlier use */

	rv = nvme_poll(&g_sc, NULL, ccb, model_fill, 1);

	__CPROVER_assert(g_done_calls == 1,
	    "nvme_poll calls the completion callback once");
	__CPROVER_assert(rv == (g_flags_in_done & ~NVME_CQE_PHASE),
	    "nvme_poll returns the status stored by the completion");
	if (g_k != 0)
		__CPROVER_assert(ccb->ccb_done == model_done,
		    "nvme_poll leaves the caller's callback in place");
	else
		__CPROVER_assert(NVME_CQE_SC(rv) != NVME_CQE_SC_SUCCESS,
		    "a timed out command is not reported as a success");
	/* the caller releases the command (scsi_io_put) */
	nvme_ccb_put(&g_sc, ccb);
	if (g_k != 0)
		__CPROVER_assert(SIMPLEQ_FIRST(&g_sc.sc_ccb_list) == ccb,
		    "a completed command goes back to the free list");
	else
		__CPROVER_assert(SIMPLEQ_EMPTY(&g_sc.sc_ccb_list),
		    "a timed out command stays out of the free list");
	if (g_k == 0) {
		/* late CQE of the timed-out command */
		ccb->ccb_cqe_flags = nondet_ushort();
		call_done(&g_sc, ccb);
		__CPROVER_assert(SIMPLEQ_FIRST(&g_sc.sc_ccb_list) == ccb,
		    "the late completion returns the command to the free list");
	}
	__CPROVER_assert(g_done_calls <= 1,
	    "completion callback runs at most once per submitted command");
	return (0);
}
