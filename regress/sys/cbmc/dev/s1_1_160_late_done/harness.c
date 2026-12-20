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
 * Properties (fixup, rechecked 2026-12-20): after a timeout the caller's
 * callback runs exactly once (from nvme_poll) with the aborted status,
 * the late CQE reaches only nvme_poll_orphan, the ccb is off the free
 * list until both the caller's put and the late completion have
 * happened (either order, nondeterministic), it is then on the free list
 * exactly once, and ccb_flags is 0 again.  On completion in time: the
 * callback sees the status the controller stored, ccb_done is the
 * caller's, the ccb is not orphaned, the put returns it at once.
 *
 * Not covered: a completion that races the timeout check itself (another
 * CPU's nvme_q_complete has stored ccb_cqe_flags and collected the ccb
 * in its done_list, and calls ccb_done after nvme_poll chose the timeout
 * path, or before it stored nvme_poll_orphan: the model completes
 * synchronously inside nvme_q_complete); DMA by the controller into
 * buffers the caller frees after the timeout; the real submit/complete
 * queue code; real locks (mtx_enter/mtx_leave are empty, one thread);
 * a controller that never completes a timed-out command (the ccb then
 * stays orphaned for good); the other contents of ccb; ms = 0.
 * The M_ZERO hunk is checked by dev/s1_1_160_ccb_zero.
 */
#include "cbmc_harness.h"
#include "nvme.c"

static struct nvme_softc g_sc;
static struct nvme_ccb *g_ccb;
static void *g_cookie;
static unsigned g_k, g_calls;
static int g_done_calls;
static u_int16_t g_flags_in_done, g_cqe_stored;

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
		g_cqe_stored = nondet_ushort();
		g_ccb->ccb_cqe_flags = g_cqe_stored;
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
	int late_first = nondet_int();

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
	if (g_k != 0) {
		__CPROVER_assert(ccb->ccb_done == model_done,
		    "nvme_poll leaves the caller's callback in place");
		__CPROVER_assert(g_flags_in_done == g_cqe_stored,
		    "the callback is entered with the status the controller stored");
		__CPROVER_assert(ccb->ccb_flags == 0,
		    "a completed command is not marked orphaned");
	} else {
		__CPROVER_assert(NVME_CQE_SC(rv) != NVME_CQE_SC_SUCCESS,
		    "a timed out command is not reported as a success");
		__CPROVER_assert(rv == (NVME_CQE_SCT_GENERIC |
		    NVME_CQE_SC_CMD_ABRT_REQD),
		    "a timed out command is reported as aborted");
		__CPROVER_assert(g_flags_in_done == (NVME_CQE_SCT_GENERIC |
		    NVME_CQE_SC_CMD_ABRT_REQD),
		    "the callback of a timed out command sees the aborted status");
		__CPROVER_assert(ccb->ccb_done != model_done,
		    "a late completion does not reach the caller's callback");
	}
	if (g_k == 0 && late_first) {
		/* late CQE of the timed-out command before the caller's put */
		ccb->ccb_cqe_flags = nondet_ushort();
		call_done(&g_sc, ccb);
		__CPROVER_assert(SIMPLEQ_EMPTY(&g_sc.sc_ccb_list),
		    "a late completion does not free a command its caller still holds");
		__CPROVER_assert(ccb->ccb_flags == 0,
		    "the late completion clears the orphan state");
	}
	/* the caller releases the command (scsi_io_put) */
	nvme_ccb_put(&g_sc, ccb);
	if (g_k != 0)
		__CPROVER_assert(SIMPLEQ_FIRST(&g_sc.sc_ccb_list) == ccb &&
		    SIMPLEQ_NEXT(ccb, ccb_entry) == NULL,
		    "a completed command goes back to the free list");
	else if (late_first)
		__CPROVER_assert(SIMPLEQ_FIRST(&g_sc.sc_ccb_list) == ccb &&
		    SIMPLEQ_NEXT(ccb, ccb_entry) == NULL,
		    "the late completion then the put return the command once");
	else
		__CPROVER_assert(SIMPLEQ_EMPTY(&g_sc.sc_ccb_list),
		    "a timed out command stays out of the free list");
	if (g_k == 0 && !late_first) {
		/* late CQE of the timed-out command after the put */
		ccb->ccb_cqe_flags = nondet_ushort();
		call_done(&g_sc, ccb);
		__CPROVER_assert(SIMPLEQ_FIRST(&g_sc.sc_ccb_list) == ccb &&
		    SIMPLEQ_NEXT(ccb, ccb_entry) == NULL,
		    "the late completion returns the command to the free list once");
		__CPROVER_assert(ccb->ccb_flags == 0,
		    "the late completion clears the orphan state");
	}
	__CPROVER_assert(g_done_calls == 1,
	    "completion callback runs exactly once per submitted command");
	return (0);
}
