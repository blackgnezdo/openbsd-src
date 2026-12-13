/*	$OpenBSD: kern_bufq.c,v 1.36 2025/05/17 10:13:40 jsg Exp $	*/
/*
 * Copyright (c) 2010 Thordur I. Bjornsson <thib@openbsd.org>
 * Copyright (c) 2010 David Gwynne <dlg@openbsd.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <sys/param.h>
#include <sys/mpstorage.h>
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/mutex.h>
#include <sys/buf.h>
#include <sys/errno.h>
#include <sys/queue.h>

#include <sys/atomic.h>

SLIST_HEAD(, bufq)	bufqs = SLIST_HEAD_INITIALIZER(bufqs);
struct mutex		bufqs_mtx = MUTEX_INITIALIZER(IPL_NONE);
int			bufqs_stop;
static SLIST_HEAD(, bufq_drainhook) bufq_drainhooks =
    SLIST_HEAD_INITIALIZER(bufq_drainhooks);

struct bufq_impl {
	void		*(*impl_create)(void);
	void		 (*impl_destroy)(void *);

	void		 (*impl_queue)(void *, struct buf *);
	struct buf	*(*impl_dequeue)(void *);
	int		 (*impl_peek)(void *);
};

void		*bufq_fifo_create(void);
void		 bufq_fifo_destroy(void *);
void		 bufq_fifo_queue(void *, struct buf *);
struct buf	*bufq_fifo_dequeue(void *);
int		 bufq_fifo_peek(void *);

void		*bufq_nscan_create(void);
void		 bufq_nscan_destroy(void *);
void		 bufq_nscan_queue(void *, struct buf *);
struct buf	*bufq_nscan_dequeue(void *);
int		 bufq_nscan_peek(void *);

static void *bufq_lane_create(void);
static void bufq_lane_destroy(void *);
static void bufq_lane_queue(void *, struct buf *);
static struct buf *bufq_lane_dequeue(void *);
static int bufq_lane_peek(void *);
static void bufq_legacy_wait(struct bufq *);
static int bufq_queue_common(struct bufq *, struct buf *, int);
static struct buf *bufq_take(struct bufq *, int);
static struct buf *bufq_lane_take(struct bufq *, int);
static int bufq_lane_ready(struct bufq *);
static int bufq_lane_shared(struct bufq *);
static int bufq_lane_promote(struct bufq *, struct buf *);

const struct bufq_impl bufq_impls[BUFQ_HOWMANY] = {
	{
		bufq_fifo_create,
		bufq_fifo_destroy,
		bufq_fifo_queue,
		bufq_fifo_dequeue,
		bufq_fifo_peek
	},
	{
		bufq_nscan_create,
		bufq_nscan_destroy,
		bufq_nscan_queue,
		bufq_nscan_dequeue,
		bufq_nscan_peek
	}
	, {
		bufq_lane_create,
		bufq_lane_destroy,
		bufq_lane_queue,
		bufq_lane_dequeue,
		bufq_lane_peek
	}
};

/*
 * This function returns with the lane locked. Keep the device mutex only for
 * background work. Promotion can change the request class while the lane mutex
 * is dropped, so recheck after taking it again.
 */
static int
bufq_request_lock(struct bufq *bq, struct buf *bp)
{
	struct bufq_admission *ba = bq->bufq_admission;

	mtx_enter(&bq->bufq_mtx);
	if (ba == NULL || bp->b_bq != bq ||
	    bp->b_qclass != BUFQ_WB_BACKGROUND)
		return 0;
	mtx_leave(&bq->bufq_mtx);
	mtx_enter(&ba->ba_mtx);
	mtx_enter(&bq->bufq_mtx);
	return 1;
}

static void
bufq_request_unlock(struct bufq *bq, int shared)
{
	mtx_leave(&bq->bufq_mtx);
	if (shared)
		mtx_leave(&bq->bufq_admission->ba_mtx);
}

void
bufq_admission_init(struct bufq_admission *ba)
{
	KERNEL_ASSERT_LOCKED();

	memset(ba, 0, sizeof(*ba));
	mtx_init(&ba->ba_mtx, IPL_BIO);
	SLIST_INIT(&ba->ba_lanes);
	ba->ba_registered = 1;
}

void
bufq_admission_close(struct bufq_admission *ba)
{
	KERNEL_ASSERT_LOCKED();

	if (!ba->ba_registered)
		return;

	mtx_enter(&ba->ba_mtx);
	WRITE_ONCE(ba->ba_closed, 1);
	mtx_leave(&ba->ba_mtx);
}

void
bufq_admission_destroy(struct bufq_admission *ba)
{
	KERNEL_ASSERT_LOCKED();

	if (!ba->ba_registered)
		return;

	mtx_enter(&ba->ba_mtx);
	KASSERT(ba->ba_inflight == 0 && ba->ba_bytes == 0);
	KASSERT(SLIST_EMPTY(&ba->ba_lanes));
	ba->ba_registered = 0;
	mtx_leave(&ba->ba_mtx);
}

void
bufq_admission_attach(struct bufq *bq, struct bufq_admission *ba,
    int (*hold)(void *), void (*kick)(void *), void *cookie)
{
	KERNEL_ASSERT_LOCKED();
	KASSERT(bq->bufq_type == BUFQ_LANE && bq->bufq_outstanding == 0);
	KASSERT(bq->bufq_admission == NULL && ba->ba_registered);

	bq->bufq_admission = ba;
	SLIST_INSERT_HEAD(&ba->ba_lanes, bq, bufq_admission_entry);
	bq->bufq_kick_hold = hold;
	bq->bufq_kick_run = kick;
	bq->bufq_kick_cookie = cookie;
}

int
bufq_kick_prepare(struct bufq *bq, struct bufq_kick *token)
{
	token->bk_run = NULL;
	token->bk_cookie = NULL;

	if (bq == NULL || bq->bufq_kick_hold == NULL ||
	    !bq->bufq_kick_hold(bq->bufq_kick_cookie))
		return 0;

	token->bk_run = bq->bufq_kick_run;
	token->bk_cookie = bq->bufq_kick_cookie;
	return 1;
}

void
bufq_kick_run(struct bufq_kick *token)
{
	void (*run)(void *) = token->bk_run;
	void *cookie = token->bk_cookie;

	token->bk_run = NULL;
	token->bk_cookie = NULL;
	if (run != NULL)
		run(cookie);
}


/*
 * After the doorbell rings the device can complete the request immediately.
 * Marking the buffer first lets promotion recognize an active request.
 */
void
bufq_wb_submit(struct bufq *bq, struct buf *bp)
{
	int shared;

	if (bq == NULL || bq->bufq_admission == NULL)
		return;
	shared = bufq_request_lock(bq, bp);
	KASSERT(bp->b_bq == bq && !ISSET(bp->b_qstate, BUFQ_Q_QUEUED));
	KASSERT(bp->b_qclass != BUFQ_WB_BACKGROUND ||
	    ISSET(bp->b_qstate, BUFQ_Q_PERMIT));
	WRITE_ONCE(bp->b_io_hw, 1);
	bufq_request_unlock(bq, shared);
}

int
bufq_init(struct bufq *bq, int type)
{
	u_int hi = BUFQ_HI, low = BUFQ_LOW;

	if (type >= BUFQ_HOWMANY)
		panic("bufq_init: type %i unknown", type);

	/*
	 * Ensure that writes can't consume the entire amount of kva
	 * available the buffer cache if we only have a limited amount
	 * of kva available to us.
	 */
	if (hi >= (bcstats.kvaslots / 16)) {
		hi = bcstats.kvaslots / 16;
		if (hi < 2)
			hi = 2;
		low = hi / 2;
	}

	mtx_init(&bq->bufq_mtx, IPL_BIO);
	bq->bufq_closed = 0;
	bq->bufq_qwaiters = 0;
	bq->bufq_pageio_hi = hi;
	bq->bufq_pageio_low = low;
	bq->bufq_pageio_waiting = 0;
	bq->bufq_pageio_outstanding = 0;
	bq->bufq_legacy = NULL;
	bq->bufq_legacy_count = 0;
	bq->bufq_queued = 0;

	bq->bufq_admission = NULL;


	bq->bufq_kick_hold = NULL;
	bq->bufq_kick_run = NULL;
	bq->bufq_kick_cookie = NULL;
	bq->bufq_hi = hi;
	bq->bufq_low = low;
	bq->bufq_type = type;
	bq->bufq_impl = &bufq_impls[type];
	bq->bufq_data = bq->bufq_impl->impl_create();
	if (bq->bufq_data == NULL) {
		/*
		 * The fallback is selected before the hardware queues become
		 * available.
		 */
		if (type == BUFQ_LANE)
			return ENOMEM;
		/*
		 * we should actually return failure so disks attaching after
		 * boot in low memory situations dont panic the system.
		 */
		panic("bufq init fail");
	}

	mtx_enter(&bufqs_mtx);
	while (bufqs_stop) {
		msleep_nsec(&bufqs_stop, &bufqs_mtx, PRIBIO, "bqinit", INFSLP);
	}
	SLIST_INSERT_HEAD(&bufqs, bq, bufq_entries);
	mtx_leave(&bufqs_mtx);

	return (0);
}

void
bufq_destroy(struct bufq *bq)
{
	struct bufq_admission *ba = bq->bufq_admission;

	bufq_drain(bq);

	/*
	 * The caller has stopped submissions. Let throttled writers leave
	 * before the caller can free the queue containing their sleep state.
	 */
	mtx_enter(&bq->bufq_mtx);
	WRITE_ONCE(bq->bufq_hi, 0);
	WRITE_ONCE(bq->bufq_pageio_hi, 0);
	wakeup(&bq->bufq_pageio_waiting);
	wakeup(&bq->bufq_waiting);
	while (bq->bufq_waiting != 0) {
		msleep_nsec(&bq->bufq_waiting, &bq->bufq_mtx,
		    PRIBIO, "bqdrain", INFSLP);
	}
	while (bq->bufq_pageio_waiting != 0)
		msleep_nsec(&bq->bufq_pageio_waiting, &bq->bufq_mtx,
		    PRIBIO, "bqpgdrain", INFSLP);
	mtx_leave(&bq->bufq_mtx);

	if (ba != NULL) {
		KERNEL_ASSERT_LOCKED();
		mtx_enter(&ba->ba_mtx);
		KASSERT(bq->bufq_outstanding == 0);
		SLIST_REMOVE(&ba->ba_lanes, bq, bufq, bufq_admission_entry);
		mtx_leave(&ba->ba_mtx);
	}

	bq->bufq_impl->impl_destroy(bq->bufq_data);
	bq->bufq_data = NULL;

	mtx_enter(&bufqs_mtx);
	while (bufqs_stop) {
		msleep_nsec(&bufqs_stop, &bufqs_mtx, PRIBIO, "bqdest", INFSLP);
	}
	SLIST_REMOVE(&bufqs, bq, bufq, bufq_entries);
	mtx_leave(&bufqs_mtx);
}


/*
 * Sample queued and active requests without waiting for completion. Checked
 * enqueuers blocked by suspend also keep the queue pending.
 */
int
bufq_iopending(struct bufq *bq)
{
	int pending;

	mtx_enter(&bq->bufq_mtx);
	pending = bq->bufq_outstanding != 0 || bq->bufq_qwaiters != 0;
	mtx_leave(&bq->bufq_mtx);
	return pending;
}

/* A request records its queue and resource class once at submission. */
static void
bufq_enqueue(struct bufq *bq, struct buf *bp, int admitted)
{
	MUTEX_ASSERT_LOCKED(&bq->bufq_mtx);
	KASSERT(!bq->bufq_closed);

	bp->b_bq = bq;
	bp->b_qstate = BUFQ_Q_QUEUED |
	    (admitted ? BUFQ_Q_ADMITTED : 0);
	KASSERT(bp->b_bcount >= 0);
	bp->b_qbytes = bp->b_bcount;
	bp->b_qseq = bq->bufq_queued;
	WRITE_ONCE(bp->b_io_submit, 0);
	WRITE_ONCE(bp->b_io_hw, 0);

	/*
	 * Pair with urgency latch/barrier before the promoter's queue lookup.
	 */
	if (admitted)
		membar_sync();
	if (ISSET(bp->b_flags, B_READ))
		bp->b_qclass = BUFQ_WB_READ;
	else if (admitted && ISSET(bp->b_flags, B_BACKGROUND) &&
	    READ_ONCE(bp->b_io_urgent) == 0)
		bp->b_qclass = BUFQ_WB_BACKGROUND;
	else
		bp->b_qclass = BUFQ_WB_NORMAL;

	bq->bufq_outstanding++;
	if (ISSET(bp->b_flags, B_PAGEIO))
		bq->bufq_pageio_outstanding++;
	else if (bq->bufq_legacy != NULL)
		atomic_inc_int(&bq->bufq_legacy->bufq_legacy_count);
	bq->bufq_queued++;
	bq->bufq_impl->impl_queue(bq->bufq_data, bp);
}

/* These callers must keep the producer and queue alive. */
void
bufq_queue(struct bufq *bq, struct buf *bp)
{
	mtx_enter(&bq->bufq_mtx);
	while (bq->bufq_stop) {
		msleep_nsec(&bq->bufq_stop, &bq->bufq_mtx, PRIBIO, "bqqueue",
		    INFSLP);
	}

	bufq_enqueue(bq, bp, 0);
	mtx_leave(&bq->bufq_mtx);
}

/*
 * The caller keeps bq alive through completion on success. The queue mutex
 * serializes enqueue with final close. A producer sleeping during suspend
 * must recheck close before it can enqueue a request.
 */
int
bufq_queue_checked(struct bufq *bq, struct buf *bp)
{
	return bufq_queue_common(bq, bp, 0);
}

/*
 * The caller already holds the provider and buffer references needed by the
 * queue.
 */
int
bufq_queue_admitted(struct bufq *bq, struct buf *bp)
{
	return bufq_queue_common(bq, bp, 1);
}

static int
bufq_queue_common(struct bufq *bq, struct buf *bp, int admitted)
{
	mtx_enter(&bq->bufq_mtx);
	while (bq->bufq_stop && !bq->bufq_closed) {
		bq->bufq_qwaiters++;
		msleep_nsec(&bq->bufq_stop, &bq->bufq_mtx, PRIBIO, "bqqueue",
		    INFSLP);
		bq->bufq_qwaiters--;
		if (bq->bufq_closed && bq->bufq_qwaiters == 0)
			wakeup(&bq->bufq_qwaiters);
	}
	if (bq->bufq_closed) {
		mtx_leave(&bq->bufq_mtx);
		return ENXIO;
	}

	bufq_enqueue(bq, bp, admitted);
	mtx_leave(&bq->bufq_mtx);
	return 0;
}

/*
 * All lanes stop accepting requests before the caller waits on any one lane.
 * Physical completion stays live.
 */
void
bufq_close(struct bufq *bq)
{
	mtx_enter(&bq->bufq_mtx);
	bq->bufq_closed = 1;
	WRITE_ONCE(bq->bufq_hi, 0);
	WRITE_ONCE(bq->bufq_pageio_hi, 0);
	wakeup(&bq->bufq_pageio_waiting);
	wakeup(&bq->bufq_stop);
	wakeup(&bq->bufq_waiting);
	mtx_leave(&bq->bufq_mtx);
}

/*
 * Dispatch must have stopped on entry. Keep physical completions runnable
 * afterward.
 */
void
bufq_shutdown(struct bufq *bq)
{
	bufq_close(bq);

	mtx_enter(&bq->bufq_mtx);
	while (bq->bufq_qwaiters != 0)
		msleep_nsec(&bq->bufq_qwaiters, &bq->bufq_mtx, PRIBIO,
		    "bqclose", INFSLP);
	mtx_leave(&bq->bufq_mtx);

	bufq_drain(bq);
}

struct buf *
bufq_dequeue(struct bufq *bq)
{
	/* Cancellation visits every class and never acquires a new permit. */
	return bufq_take(bq, 0);
}

struct buf *
bufq_dequeue_ready(struct bufq *bq)
{
	return bufq_take(bq, 1);
}

static struct buf *
bufq_take(struct bufq *bq, int dispatch)
{
	struct buf *bp;
	struct bufq_admission *ba = bq->bufq_admission;
	int shared = 0;

	mtx_enter(&bq->bufq_mtx);
	if (dispatch && ba != NULL && bufq_lane_shared(bq)) {
		mtx_leave(&bq->bufq_mtx);
		mtx_enter(&ba->ba_mtx);
		mtx_enter(&bq->bufq_mtx);
		shared = 1;
	}
	if (bq->bufq_type == BUFQ_LANE)
		bp = bufq_lane_take(bq, dispatch);
	else
		bp = bq->bufq_impl->impl_dequeue(bq->bufq_data);
	if (bp != NULL)
		CLR(bp->b_qstate, BUFQ_Q_QUEUED);

	bufq_request_unlock(bq, shared);
	return bp;
}

int
bufq_runnable(struct bufq *bq)
{
	int ready;

	mtx_enter(&bq->bufq_mtx);
	ready = !bq->bufq_closed &&
	    (bq->bufq_type == BUFQ_LANE ? bufq_lane_ready(bq) :
	    bq->bufq_impl->impl_peek(bq->bufq_data));
	mtx_leave(&bq->bufq_mtx);
	return ready;
}

int
bufq_peek(struct bufq *bq)
{
	int		rv;

	mtx_enter(&bq->bufq_mtx);
	rv = bq->bufq_impl->impl_peek(bq->bufq_data);
	mtx_leave(&bq->bufq_mtx);

	return (rv);
}

void
bufq_drain(struct bufq *bq)
{
	struct buf	*bp;
	int		 s;

	while ((bp = bufq_dequeue(bq)) != NULL) {
		bp->b_error = ENXIO;
		bp->b_flags |= B_ERROR;
		s = splbio();
		biodone(bp);
		splx(s);
	}
}

void
bufq_wait(struct bufq *bq)
{
	if (bq->bufq_legacy != NULL) {
		bufq_legacy_wait(bq->bufq_legacy);
		return;
	}
	/*
	 * Once the queue is visible, zero means permanently closed. The
	 * caller keeps bq alive.
	 */
	if (READ_ONCE(bq->bufq_hi) != 0) {
		assertwaitok();
		mtx_enter(&bq->bufq_mtx);
		while (bq->bufq_hi != 0 &&
		    bq->bufq_outstanding >= bq->bufq_hi) {
			bq->bufq_waiting++;
			msleep_nsec(&bq->bufq_waiting, &bq->bufq_mtx,
			    PRIBIO, "bqwait", INFSLP);
			bq->bufq_waiting--;
			if (bq->bufq_hi == 0 && bq->bufq_waiting == 0)
				wakeup(&bq->bufq_waiting);
		}
		mtx_leave(&bq->bufq_mtx);
	}
}

/*
 * PAGEIO has separately bounded headers, mappings and VM pages and needs no
 * buffer-cache KVA slot. Scale only its watermarks to the hardware credits.
 * Keep the KVA-derived watermarks for other buffers. Set them before
 * attaching sd. Zero means the queue was closed.
 */
void
bufq_pageio_depth(struct bufq *bq, u_int openings)
{
	mtx_enter(&bq->bufq_mtx);
	KASSERT(!bq->bufq_closed && bq->bufq_outstanding == 0);
	bq->bufq_pageio_hi = MAX(1, MIN(openings, 65535));
	bq->bufq_pageio_low = MAX(1, bq->bufq_pageio_hi / 2);
	mtx_leave(&bq->bufq_mtx);
}

void
bufq_pageio_wait(struct bufq *bq)
{
	if (READ_ONCE(bq->bufq_pageio_hi) == 0)
		return;
	assertwaitok();
	mtx_enter(&bq->bufq_mtx);
	while (bq->bufq_pageio_hi != 0 &&
	    bq->bufq_pageio_outstanding >= bq->bufq_pageio_hi) {
		bq->bufq_pageio_waiting++;
		msleep_nsec(&bq->bufq_pageio_waiting, &bq->bufq_mtx,
		    PRIBIO, "bqpgwait", INFSLP);
		bq->bufq_pageio_waiting--;
		if (bq->bufq_pageio_hi == 0 && bq->bufq_pageio_waiting == 0)
			wakeup(&bq->bufq_pageio_waiting);
	}
	mtx_leave(&bq->bufq_mtx);
}

void
bufq_done(struct bufq *bq, struct buf *bp)
{
	struct bufq *quota = !ISSET(bp->b_flags, B_PAGEIO) ? bq->bufq_legacy : NULL;
	struct bufq_admission *ba = bq->bufq_admission;
	int shared;

	shared = bufq_request_lock(bq, bp);
	KASSERT(bq->bufq_outstanding > 0);
	KASSERT(bp->b_bq == bq);

	if (ba != NULL && ISSET(bp->b_qstate, BUFQ_Q_PERMIT)) {
		MUTEX_ASSERT_LOCKED(&ba->ba_mtx);
		KASSERT(ba->ba_inflight > 0 &&
		    ba->ba_bytes >= bp->b_qbytes);
		ba->ba_inflight--;
		ba->ba_bytes -= bp->b_qbytes;
		CLR(bp->b_qstate, BUFQ_Q_PERMIT);
	}

	bp->b_bq = NULL;
	bq->bufq_outstanding--;
	if (ISSET(bp->b_flags, B_PAGEIO)) {
		KASSERT(bq->bufq_pageio_outstanding > 0);
		bq->bufq_pageio_outstanding--;
	}

	if (bq->bufq_stop && bq->bufq_outstanding == 0)
		wakeup(&bq->bufq_outstanding);
	if (bq->bufq_waiting && bq->bufq_outstanding < bq->bufq_low)
		wakeup(&bq->bufq_waiting);
	if (bq->bufq_pageio_waiting &&
	    bq->bufq_pageio_outstanding < bq->bufq_pageio_low)
		wakeup(&bq->bufq_pageio_waiting);
	bufq_request_unlock(bq, shared);

	if (quota != NULL) {
		u_int remaining = atomic_dec_int_nv(&quota->bufq_legacy_count);

		/*
		 * Pair with the waiter's barrier before it rechecks the
		 * count.
		 */
		membar_sync();
		/*
		 * Normal completions never acquire the shared KVA-budget mutex.
		 */
		if (READ_ONCE(quota->bufq_waiting) != 0 &&
		    remaining < quota->bufq_low) {
			mtx_enter(&quota->bufq_mtx);
			if (quota->bufq_waiting != 0 &&
			    READ_ONCE(quota->bufq_legacy_count) < quota->bufq_low)
				wakeup(&quota->bufq_waiting);
			mtx_leave(&quota->bufq_mtx);
		}
	}
	/* Drop the request or completion lock before kicking the driver. */
}

/*
 * The embedding backend retains this hook and its cookie until unregister
 * returns. Freeze covers callbacks as well as list traversal. No callback
 * may register/unregister, recursively restart, or destroy a queue.
 */
void
bufq_drainhook_register(struct bufq_drainhook *hook,
    void (*drain)(void *), void (*thaw)(void *), void *cookie)
{
	KERNEL_ASSERT_LOCKED();
	KASSERT(drain != NULL && thaw != NULL);

	mtx_enter(&bufqs_mtx);
	while (bufqs_stop)
		msleep_nsec(&bufqs_stop, &bufqs_mtx, PRIBIO, "bqdhreg", INFSLP);
	KASSERT(!hook->bdh_registered);

	hook->bdh_drain = drain;
	hook->bdh_thaw = thaw;
	hook->bdh_cookie = cookie;
	hook->bdh_registered = 1;
	SLIST_INSERT_HEAD(&bufq_drainhooks, hook, bdh_entry);
	mtx_leave(&bufqs_mtx);
}

void
bufq_drainhook_unregister(struct bufq_drainhook *hook)
{
	KERNEL_ASSERT_LOCKED();

	mtx_enter(&bufqs_mtx);
	while (bufqs_stop)
		msleep_nsec(&bufqs_stop, &bufqs_mtx, PRIBIO, "bqdhdel", INFSLP);

	if (hook->bdh_registered) {
		SLIST_REMOVE(&bufq_drainhooks, hook, bufq_drainhook, bdh_entry);
		hook->bdh_registered = 0;
	}
	mtx_leave(&bufqs_mtx);
}

void
bufq_quiesce(void)
{
	struct bufq		*bq;
	struct bufq_drainhook	*hook;

	mtx_enter(&bufqs_mtx);
	KASSERT(!bufqs_stop);	/* only one suspend at a time */
	bufqs_stop = 1;
	mtx_leave(&bufqs_mtx);
	/*
	 * We can safely walk the list since it can't be modified as
	 * long as bufqs_stop is non-zero.
	 */
	SLIST_FOREACH(bq, &bufqs, bufq_entries) {
		mtx_enter(&bq->bufq_mtx);
		bq->bufq_stop = 1;
		while (bq->bufq_outstanding) {
			msleep_nsec(&bq->bufq_outstanding, &bq->bufq_mtx,
			    PRIBIO, "bqquies", INFSLP);
		}
		mtx_leave(&bq->bufq_mtx);
	}
	/*
	 * All queues are closed/drained. Normal scheduling is still available.
	 */
	SLIST_FOREACH(hook, &bufq_drainhooks, bdh_entry)
		hook->bdh_drain(hook->bdh_cookie);
}

void
bufq_restart(void)
{
	struct bufq		*bq;
	struct bufq_drainhook	*hook;

	/*
	 * Callbacks may join/sleep. Never retain the registry mutex across one.
	 */
	mtx_enter(&bufqs_mtx);
	KASSERT(bufqs_stop);
	mtx_leave(&bufqs_mtx);
	SLIST_FOREACH(hook, &bufq_drainhooks, bdh_entry)
		hook->bdh_thaw(hook->bdh_cookie);

	mtx_enter(&bufqs_mtx);
	SLIST_FOREACH(bq, &bufqs, bufq_entries) {
		mtx_enter(&bq->bufq_mtx);
		bq->bufq_stop = 0;
		wakeup(&bq->bufq_stop);
		mtx_leave(&bq->bufq_mtx);
	}
	bufqs_stop = 0;
	wakeup(&bufqs_stop);
	mtx_leave(&bufqs_mtx);
}


/*
 * fifo implementation
 */

void *
bufq_fifo_create(void)
{
	struct bufq_fifo_head	*head;

	head = malloc(sizeof(*head), M_DEVBUF, M_NOWAIT | M_ZERO);
	if (head == NULL)
		return (NULL);

	SIMPLEQ_INIT(head);

	return (head);
}

void
bufq_fifo_destroy(void *data)
{
	struct bufq_fifo_head	*head = data;

	free(head, M_DEVBUF, sizeof(*head));
}

void
bufq_fifo_queue(void *data, struct buf *bp)
{
	struct bufq_fifo_head	*head = data;

	SIMPLEQ_INSERT_TAIL(head, bp, b_bufq.bufq_data_fifo.bqf_entries);
}

struct buf *
bufq_fifo_dequeue(void *data)
{
	struct bufq_fifo_head	*head = data;
	struct buf		*bp;

	bp = SIMPLEQ_FIRST(head);
	if (bp != NULL)
		SIMPLEQ_REMOVE_HEAD(head, b_bufq.bufq_data_fifo.bqf_entries);

	return (bp);
}

int
bufq_fifo_peek(void *data)
{
	struct bufq_fifo_head	*head = data;

	return (SIMPLEQ_FIRST(head) != NULL);
}

/*
 * An urgent write takes precedence. Other writes run in enqueue order.
 * At most eight reads run ahead of a waiting write.
 */
#define BUFQ_READ_BURST	8

/*
 * Locks used to protect struct members in struct bufq_lane_data:
 *	q	bufq_mtx
 */
struct bufq_lane_data {
	struct bufq_lane_head reads, writes, background;	/* [q] */
	u_int read_burst;					/* [q] */
};

static void *
bufq_lane_create(void)
{
	struct bufq_lane_data *data;

	data = malloc(sizeof(*data), M_DEVBUF, M_NOWAIT | M_ZERO);
	if (data != NULL) {
		TAILQ_INIT(&data->reads);
		TAILQ_INIT(&data->writes);
		TAILQ_INIT(&data->background);
	}

	return data;
}

static void
bufq_lane_destroy(void *cookie)
{
	struct bufq_lane_data *data = cookie;

	KASSERT(TAILQ_EMPTY(&data->reads) && TAILQ_EMPTY(&data->writes) &&
	    TAILQ_EMPTY(&data->background));
	free(data, M_DEVBUF, sizeof(*data));
}

static void
bufq_lane_queue(void *cookie, struct buf *bp)
{
	struct bufq_lane_data *data = cookie;
	struct bufq_lane_head *head;

	if (bp->b_qclass == BUFQ_WB_READ)
		head = &data->reads;
	else if (bp->b_qclass == BUFQ_WB_BACKGROUND)
		head = &data->background;
	else
		head = &data->writes;
	TAILQ_INSERT_TAIL(head, bp, b_bufq.bufq_data_lane);
}

static struct bufq_lane_head *
bufq_lane_choose(struct bufq_lane_data *data, int advance)
{
	struct bufq_lane_head *head;
	struct buf *normal = TAILQ_FIRST(&data->writes);
	struct buf *back = TAILQ_FIRST(&data->background);

	if (normal == NULL)
		head = back != NULL ? &data->background : NULL;
	else if (back == NULL)
		head = &data->writes;
	else if (ISSET(normal->b_qstate, BUFQ_Q_PROMOTED))
		head = &data->writes;
	else
		head = (int64_t)(normal->b_qseq - back->b_qseq) < 0 ?
		    &data->writes : &data->background;
	if (!TAILQ_EMPTY(&data->reads) &&
	    (data->read_burst < BUFQ_READ_BURST || head == NULL)) {
		head = &data->reads;
		if (advance && data->read_burst < BUFQ_READ_BURST)
			data->read_burst++;
	} else if (advance)
		data->read_burst = 0;
	return head;
}

/* Inspect the next request without advancing the read count. */
static int
bufq_lane_shared(struct bufq *bq)
{
	struct bufq_lane_data *data = bq->bufq_data;
	struct bufq_lane_head *head;

	MUTEX_ASSERT_LOCKED(&bq->bufq_mtx);
	head = bufq_lane_choose(data, 0);
	return head != NULL &&
	    TAILQ_FIRST(head)->b_qclass == BUFQ_WB_BACKGROUND;
}

static struct buf *
bufq_lane_dequeue(void *cookie)
{
	struct bufq_lane_data *data = cookie;
	struct bufq_lane_head *head;
	struct buf *bp;

	head = bufq_lane_choose(data, 1);
	if (head == NULL)
		return NULL;
	bp = TAILQ_FIRST(head);
	TAILQ_REMOVE(head, bp, b_bufq.bufq_data_lane);
	return bp;
}

static int
bufq_lane_ready(struct bufq *bq)
{
	struct bufq_admission *ba = bq->bufq_admission;

	if (ba != NULL && READ_ONCE(ba->ba_closed))
		return 0;
	return bufq_lane_choose(bq->bufq_data, 0) != NULL;
}

static struct buf *
bufq_lane_take(struct bufq *bq, int dispatch)
{
	struct bufq_lane_data *data = bq->bufq_data;
	struct bufq_admission *ba = bq->bufq_admission;
	struct bufq_lane_head *head;
	struct buf *bp;

	if (dispatch && (bq->bufq_closed ||
	    (ba != NULL && READ_ONCE(ba->ba_closed))))
		return NULL;
	head = bufq_lane_choose(data, 1);
	if (head == NULL)
		return NULL;
	bp = TAILQ_FIRST(head);
	TAILQ_REMOVE(head, bp, b_bufq.bufq_data_lane);
	if (ba != NULL && dispatch && bp->b_qclass == BUFQ_WB_BACKGROUND) {
		MUTEX_ASSERT_LOCKED(&ba->ba_mtx);
		KASSERT(ISSET(bp->b_qstate, BUFQ_Q_ADMITTED));
		KASSERT(!ISSET(bp->b_qstate, BUFQ_Q_PERMIT));
		KASSERT(ba->ba_inflight != UINT_MAX &&
		    bp->b_qbytes <= UINT64_MAX - ba->ba_bytes);
		ba->ba_inflight++;
		ba->ba_bytes += bp->b_qbytes;
		SET(bp->b_qstate, BUFQ_Q_PERMIT);
	}
	return bp;
}

/*
 * bufq_mtx protects the queued buffer while it moves from the background FIFO
 * to the head of the normal write queue. Promotion does not depend on its old
 * FIFO position.
 */
static int
bufq_lane_promote(struct bufq *bq, struct buf *bp)
{
	struct bufq_lane_data *data = bq->bufq_data;

	MUTEX_ASSERT_LOCKED(&bq->bufq_mtx);
	KASSERT(bp->b_bq == bq && bp->b_qclass == BUFQ_WB_BACKGROUND &&
	    ISSET(bp->b_qstate, BUFQ_Q_QUEUED));

	TAILQ_REMOVE(&data->background, bp, b_bufq.bufq_data_lane);
	TAILQ_INSERT_HEAD(&data->writes, bp, b_bufq.bufq_data_lane);
	bp->b_qclass = BUFQ_WB_NORMAL;

	return BUFQ_PROMOTE_QUEUED;
}

int
bufq_promote(struct bufq *bq, struct buf *bp)
{
	int result = BUFQ_PROMOTE_NONE, shared;

	WRITE_ONCE(bp->b_io_urgent, 1);
	if (bq == NULL)
		return result;
	shared = bufq_request_lock(bq, bp);
	if (bp->b_bq == bq && bp->b_qclass == BUFQ_WB_BACKGROUND &&
	    bq->bufq_type == BUFQ_LANE &&
	    !ISSET(bp->b_qstate, BUFQ_Q_PROMOTED)) {
		SET(bp->b_qstate, BUFQ_Q_PROMOTED);
		if (ISSET(bp->b_qstate, BUFQ_Q_QUEUED))
			result = bufq_lane_promote(bq, bp);
		else if (READ_ONCE(bp->b_io_hw))
			result = BUFQ_PROMOTE_ACTIVE;
		else if (READ_ONCE(bp->b_io_submit))
			result = BUFQ_PROMOTE_SUBMITTED;
		else
			result = BUFQ_PROMOTE_SELECTED;
	}
	bufq_request_unlock(bq, shared);
	return result;
}

static int
bufq_lane_peek(void *cookie)
{
	struct bufq_lane_data *data = cookie;

	return !TAILQ_EMPTY(&data->reads) || !TAILQ_EMPTY(&data->writes) ||
	    !TAILQ_EMPTY(&data->background);
}

void
bufq_legacy_share(struct bufq *bq, struct bufq *quota)
{
	KASSERT(bq->bufq_outstanding == 0 && !bq->bufq_closed);
	bq->bufq_legacy = quota;
}

static void
bufq_legacy_wait(struct bufq *quota)
{
	if (READ_ONCE(quota->bufq_hi) == 0 ||
	    READ_ONCE(quota->bufq_legacy_count) < quota->bufq_hi)
		return;

	assertwaitok();
	mtx_enter(&quota->bufq_mtx);
	while (quota->bufq_hi != 0 &&
	    READ_ONCE(quota->bufq_legacy_count) >= quota->bufq_hi) {
		atomic_inc_int((u_int *)&quota->bufq_waiting);
		/*
		 * Register the waiter before checking for a concurrent last
		 * completion.
		 */
		membar_sync();
		if (READ_ONCE(quota->bufq_legacy_count) >= quota->bufq_hi)
			msleep_nsec(&quota->bufq_waiting, &quota->bufq_mtx,
			    PRIBIO, "bqkva", INFSLP);
		atomic_dec_int((u_int *)&quota->bufq_waiting);
		if (quota->bufq_hi == 0 && quota->bufq_waiting == 0)
			wakeup(&quota->bufq_waiting);
	}
	mtx_leave(&quota->bufq_mtx);
}

/*
 * nscan implementation
 */

#define BUF_INORDER(ba, bb) ((ba)->b_blkno < (bb)->b_blkno)

#define dsentries b_bufq.bufq_data_nscan.bqf_entries

struct bufq_nscan_data {
	struct bufq_nscan_head sorted;
	struct bufq_nscan_head fifo;
	int leftoverroom; /* Remaining number of buffer inserts allowed  */
};

void bufq_nscan_resort(struct bufq_nscan_data *data);
void bufq_simple_nscan(struct bufq_nscan_head *, struct buf *);

void
bufq_simple_nscan(struct bufq_nscan_head *head, struct buf *bp)
{
	struct buf *cur, *prev;

	prev = NULL;
	/*
	 * We look for the first slot where we would fit, then insert
	 * after the element we just passed.
	 */
	SIMPLEQ_FOREACH(cur, head, dsentries) {
		if (BUF_INORDER(bp, cur))
			break;
		prev = cur;
	}
	if (prev)
		SIMPLEQ_INSERT_AFTER(head, prev, bp, dsentries);
	else
		SIMPLEQ_INSERT_HEAD(head, bp, dsentries);

}

/*
 * Take N elements from the fifo queue and sort them
 */
void
bufq_nscan_resort(struct bufq_nscan_data *data)
{
	struct bufq_nscan_head *fifo = &data->fifo;
	struct bufq_nscan_head *sorted = &data->sorted;
	int count, segmentsize = BUFQ_NSCAN_N;
	struct buf *bp;

	for (count = 0; count < segmentsize; count++) {
		bp = SIMPLEQ_FIRST(fifo);
		if (!bp)
			break;
		SIMPLEQ_REMOVE_HEAD(fifo, dsentries);
		bufq_simple_nscan(sorted, bp);
	}
	data->leftoverroom = segmentsize - count;
}

void *
bufq_nscan_create(void)
{
	struct bufq_nscan_data *data;

	data = malloc(sizeof(*data), M_DEVBUF, M_NOWAIT | M_ZERO);
	if (!data)
		return NULL;
	SIMPLEQ_INIT(&data->sorted);
	SIMPLEQ_INIT(&data->fifo);

	return data;
}

void
bufq_nscan_destroy(void *vdata)
{
	struct bufq_nscan_data *data = vdata;

	free(data, M_DEVBUF, sizeof(*data));
}

void
bufq_nscan_queue(void *vdata, struct buf *bp)
{
	struct bufq_nscan_data *data = vdata;

	/*
	 * If the previous sorted segment was small, we will continue
	 * packing in bufs as long as they're in order.
	 */
	if (data->leftoverroom) {
		struct buf *next = SIMPLEQ_FIRST(&data->sorted);
		if (next && BUF_INORDER(next, bp)) {
			bufq_simple_nscan(&data->sorted, bp);
			data->leftoverroom--;
			return;
		}
	}

	SIMPLEQ_INSERT_TAIL(&data->fifo, bp, dsentries);

}

struct buf *
bufq_nscan_dequeue(void *vdata)
{
	struct bufq_nscan_data *data = vdata;
	struct bufq_nscan_head *sorted = &data->sorted;
	struct buf	*bp;

	if (SIMPLEQ_FIRST(sorted) == NULL)
		bufq_nscan_resort(data);

	bp = SIMPLEQ_FIRST(sorted);
	if (bp != NULL)
		SIMPLEQ_REMOVE_HEAD(sorted, dsentries);

	return (bp);
}

int
bufq_nscan_peek(void *vdata)
{
	struct bufq_nscan_data *data = vdata;

	return (SIMPLEQ_FIRST(&data->sorted) != NULL) ||
	    (SIMPLEQ_FIRST(&data->fifo) != NULL);
}
