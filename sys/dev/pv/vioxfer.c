/* $OpenBSD$ */
/*
 * Copyright (c) 2013 Google Inc.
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

/*
 * Copyright (c) 2012 Stefan Fritsch.
 * Copyright (c) 2010 Minoura Makoto.
 * Copyright (c) 1998, 2001 Manuel Bouyer.
 * All rights reserved.
 *
 * This code is based in part on the NetBSD ld_virtio driver and the
 * OpenBSD vdsk driver.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *	notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *	notice, this list of conditions and the following disclaimer in the
 *	documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * Copyright (c) 2009, 2011 Mark Kettenis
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

/*
 * Copyright (c) 2026 Chris Cappuccio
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
#include <sys/systm.h>
#include <sys/device.h>
#include <sys/atomic.h>
#include <sys/malloc.h>
#include <sys/mpstorage.h>
#include <sys/bus_dma.h>
#include <dev/pv/virtiovar.h>
#include <scsi/scsi_all.h>
#include <scsi/scsi_disk.h>
#include <scsi/scsiconf.h>
#include <dev/pv/vioxfer.h>

#ifdef MPSTORAGE
enum {
	VIOXFER_RUNNING,
	VIOXFER_RESETTING,
	VIOXFER_RESET_WAIT,
	VIOXFER_DUMP_START,
	VIOXFER_DUMP_UNFENCED,
	VIOXFER_DUMP_READY,
	VIOXFER_DUMP_BUSY,
	VIOXFER_DUMP_FAILED
};

#define VIOXFER_WATCH_MSEC	1000

static void vioxfer_watch(void *);

int
vioxfer_alloc(struct vioxfer *st, struct virtqueue *vq, int nreqs)
{
	struct virtio_softc *vsc = vq->vq_owner;
	int i;

	if (nreqs < 2)
		return 0;
	for (i = 0; i < vsc->sc_nvqs; i++) {
		if (!bus_dmamap_mpsafe_direct(vsc->sc_dmat,
		    vsc->sc_vqs[i].vq_dmamap))
			return 0;
	}
	st->vs_reqs = mallocarray(nreqs, sizeof(*st->vs_reqs), M_DEVBUF,
	    M_NOWAIT | M_ZERO);
	st->vs_nreqs = nreqs;
	return st->vs_reqs != NULL;
}

/* Reserve a request, a mapped data buffer and a separate ring for dumps. */
int
vioxfer_init(struct vioxfer *st, struct virtqueue *vq)
{
	struct virtio_softc *vsc = vq->vq_owner;

	bus_dma_tag_t dmat = vsc->sc_dmat;
	struct vioxfer_req *sr;
	int i, nseg, nreqs = st->vs_nreqs;

	if (st->vs_reqs == NULL)
		return 0;
	for (i = 0; i < nreqs; i++) {
		sr = &st->vs_reqs[i];
		if (!bus_dmamap_mpsafe_direct(dmat, sr->sr_control) ||
		    !bus_dmamap_mpsafe(dmat, sr->sr_data))
			goto failreqs;
	}

	st->vs_pollbuf = malloc(MAXPHYS, M_DEVBUF, M_NOWAIT | M_ZERO);
	if (st->vs_pollbuf == NULL)
		goto failreqs;

	sr = &st->vs_reqs[nreqs - 1];
	if (bus_dmamem_alloc(dmat, st->vs_dumpmax, PAGE_SIZE, 0, &st->vs_dumpseg,
	    1, &nseg, BUS_DMA_NOWAIT | BUS_DMA_64BIT) != 0)
		goto failpoll;
	if (bus_dmamem_map(dmat, &st->vs_dumpseg, 1, st->vs_dumpmax,
	    (caddr_t *)&st->vs_dumpbuf, BUS_DMA_NOWAIT) != 0)
		goto failmem;
	if (bus_dmamap_load(dmat, sr->sr_data, st->vs_dumpbuf,
	    st->vs_dumpmax, NULL, BUS_DMA_WRITE | BUS_DMA_NOWAIT) != 0)
		goto fail;
	if (sr->sr_data->dm_nsegs != 1 ||
	    !bus_dmamap_mpsafe_direct(dmat, sr->sr_data)) {
		bus_dmamap_unload(dmat, sr->sr_data);
		goto fail;
	}

	if (virtio_alloc_vq(vsc, &st->vs_dumpvq, vq->vq_index, 3, "dump"))
		goto failmap;
	if (!bus_dmamap_mpsafe_direct(dmat, st->vs_dumpvq.vq_dmamap))
		goto failvq;
	if (virtio_enqueue_prep(&st->vs_dumpvq, &st->vs_dumpslot) != 0 ||
	    virtio_enqueue_reserve(&st->vs_dumpvq, st->vs_dumpslot, 3) != 0)
		goto failvq;

	st->vs_features = vsc->sc_active_features;
	mtx_init(&st->vs_mtx, IPL_BIO);
	timeout_set_flags(&st->vs_timer, vioxfer_watch, st, KCLOCK_NONE,
	    TIMEOUT_PROC | TIMEOUT_MPSAFE);
	st->vs_vq = vq;
	return 1;

failvq:
	virtio_free_vq_mem(vsc, &st->vs_dumpvq);
failmap:
	bus_dmamap_unload(dmat, sr->sr_data);
fail:
	bus_dmamem_unmap(dmat, st->vs_dumpbuf, st->vs_dumpmax);
failmem:
	bus_dmamem_free(dmat, &st->vs_dumpseg, 1);
	st->vs_dumpbuf = NULL;
failpoll:
	free(st->vs_pollbuf, M_DEVBUF, MAXPHYS);
failreqs:
	free(st->vs_reqs, M_DEVBUF, nreqs * sizeof(*st->vs_reqs));
	st->vs_reqs = NULL;
	return 0;
}

void
vioxfer_destroy(struct vioxfer *st)
{
	struct virtio_softc *vsc;
	struct vioxfer_req *sr;

	if (st->vs_vq == NULL)
		return;

	/* Called before the child has attached a SCSI bus. */
	vsc = st->vs_vq->vq_owner;
	free(st->vs_pollbuf, M_DEVBUF, MAXPHYS);
	sr = &st->vs_reqs[st->vs_nreqs - 1];
	virtio_free_vq_mem(vsc, &st->vs_dumpvq);
	bus_dmamap_unload(vsc->sc_dmat, sr->sr_data);
	bus_dmamem_unmap(vsc->sc_dmat, st->vs_dumpbuf, st->vs_dumpmax);
	bus_dmamem_free(vsc->sc_dmat, &st->vs_dumpseg, 1);
	free(st->vs_reqs, M_DEVBUF, st->vs_nreqs * sizeof(*st->vs_reqs));
	st->vs_vq = NULL;
}

static void
vioxfer_finish(struct vioxfer *st, struct vioxfer_req *sr, int error)
{
	struct scsi_xfer *xs = sr->sr_active;

	bus_dma_tag_t dmat = st->vs_vq->vq_owner->sc_dmat;
	int dump = sr == &st->vs_reqs[st->vs_nreqs - 1];

	if (!dump)
		MUTEX_ASSERT_LOCKED(&st->vs_mtx);
	bus_dmamap_sync(dmat, sr->sr_control, 0, st->vs_cmdlen,
	    BUS_DMASYNC_POSTWRITE);
	bus_dmamap_sync(dmat, sr->sr_control, st->vs_resoff, st->vs_reslen,
	    BUS_DMASYNC_POSTREAD);
	if (sr->sr_len) {
		bus_dmamap_sync(dmat, sr->sr_data, 0, sr->sr_len,
		    sr->sr_read ? BUS_DMASYNC_POSTREAD :
		    BUS_DMASYNC_POSTWRITE);
		if (!dump)
			bus_dmamap_unload(dmat, sr->sr_data);
	}
	if (xs != NULL) {
		if (error) {
			xs->error = error;
			xs->resid = xs->datalen;
		} else
			st->vs_result(xs, sr->sr_len);
	}
	if (!dump && st->vs_pollreq == sr) {
		if (xs != NULL && sr->sr_read && xs->resid < xs->datalen &&
		    (xs->error == XS_NOERROR || xs->error == XS_SENSE))
			memcpy(xs->data, st->vs_pollbuf, xs->datalen - xs->resid);
		st->vs_pollreq = NULL;
	}
	sr->sr_active = NULL;
}

SIMPLEQ_HEAD(vioxfer_doneq, scsi_xfer);

static void vioxfer_reset(struct vioxfer *, struct vioxfer_doneq *);

static int
vioxfer_collect(struct vioxfer *st, struct vioxfer_doneq *q)
{
	struct virtqueue *vq = st->vs_vq;
	struct virtio_softc *vsc = vq->vq_owner;
	struct vioxfer_req *sr;
	struct scsi_xfer *xs;
	int i, slot, handled = 0;

	MUTEX_ASSERT_LOCKED(&st->vs_mtx);

	while (virtio_vq_pending(vsc, vq)) {
		if (virtio_dequeue(vsc, vq, &slot, NULL) != 0)
			goto bad;
		i = vq->vq_entries[slot].qe_vr_index;
		if (i < 0 || i >= st->vs_nreqs - 1)
			goto bad;
		sr = &st->vs_reqs[i];
		xs = sr->sr_active;
		if (sr->sr_slot != slot || xs == NULL)
			goto bad;
		vioxfer_finish(st, sr, 0);
		if (!ISSET(xs->flags, SCSI_POLL))
			SIMPLEQ_INSERT_TAIL(q, xs, xfer_list);
		handled = 1;
	}
	return handled;
bad:
	/* Discard the used ring before returning any completed request. */
	vioxfer_reset(st, q);
	return 1;
}

static void
vioxfer_done(struct vioxfer_doneq *q)
{
	struct scsi_xfer *xs;

	while ((xs = SIMPLEQ_FIRST(q)) != NULL) {
		SIMPLEQ_REMOVE_HEAD(q, xfer_list);
		scsi_done(xs);
	}
}

int
vioxfer_intr(struct vioxfer *st)
{
	struct vioxfer_doneq q = SIMPLEQ_HEAD_INITIALIZER(q);
	int handled = 0;

	if (READ_ONCE(st->vs_hw) >= VIOXFER_DUMP_START)
		return 0;
	mtx_enter(&st->vs_mtx);
	if (READ_ONCE(st->vs_hw) == VIOXFER_RUNNING && !st->vs_failed)
		handled = vioxfer_collect(st, &q);
	mtx_leave(&st->vs_mtx);
	vioxfer_done(&q);
	return handled;
}

static void
vioxfer_arm(struct vioxfer *st)
{
	if (!st->vs_timer_armed) {
		st->vs_timer_armed = 1;
		timeout_add_msec(&st->vs_timer, VIOXFER_WATCH_MSEC);
	}
}

/* Check once. A device still using the old ring must keep its DMA maps. */
static void
vioxfer_recover(struct vioxfer *st, struct vioxfer_doneq *q)
{
	struct virtqueue *vq = st->vs_vq;
	struct virtio_softc *vsc = vq->vq_owner;
	struct vioxfer_req *sr;
	struct scsi_xfer *xs;
	struct virtqueue *ring;
	int i, slot;

	if (virtio_get_status(vsc) != 0) {
		vioxfer_arm(st);
		return;
	}
	if (atomic_cas_uint(&st->vs_hw, VIOXFER_RESET_WAIT,
	    VIOXFER_RESETTING) != VIOXFER_RESET_WAIT)
		return;

	virtio_reset_ack(vsc);
	for (i = 0; i < st->vs_nreqs; i++) {
		sr = &st->vs_reqs[i];
		xs = sr->sr_active;
		if (xs != NULL || sr == st->vs_pollreq) {
			vioxfer_finish(st, sr, XS_RESET);
			if (xs != NULL && !ISSET(xs->flags, SCSI_POLL))
				SIMPLEQ_INSERT_TAIL(q, xs, xfer_list);
		}
		xs = sr->sr_pending;
		if (xs != NULL) {
			sr->sr_pending = NULL;
			xs->error = XS_RESET;
			xs->resid = xs->datalen;
			if (!ISSET(xs->flags, SCSI_POLL))
				SIMPLEQ_INSERT_TAIL(q, xs, xfer_list);
		}
	}

	if (virtio_negotiate_features(vsc, NULL) != 0 ||
	    vsc->sc_active_features != st->vs_features ||
	    (st->vs_check != NULL && !st->vs_check(st)))
		goto fail;

	vsc->sc_ops->setup_intrs(vsc);
	for (i = 0; i < vsc->sc_nvqs; i++) {
		ring = &vsc->sc_vqs[i];
		if (virtio_read_queue_size(vsc, ring->vq_index) != ring->vq_num)
			goto fail;
		virtio_init_vq(vsc, ring);
		virtio_setup_queue(vsc, ring,
		    ring->vq_dmamap->dm_segs[0].ds_addr);
	}
	for (i = 0; i < st->vs_nreqs; i++) {
		sr = &st->vs_reqs[i];
		if (virtio_enqueue_prep(vq, &slot) != 0 ||
		    slot != sr->sr_slot ||
		    virtio_enqueue_reserve(vq, slot, vq->vq_maxnsegs) != 0)
			goto fail;
		vq->vq_entries[slot].qe_vr_index = i;
	}

	virtio_start_vq_intr(vsc, vq);
	virtio_reinit_end(vsc);
	membar_producer();
	WRITE_ONCE(st->vs_hw, VIOXFER_RUNNING);
	return;

fail:
	st->vs_failed = 1;
	virtio_device_reset(vsc);
	membar_producer();
	WRITE_ONCE(st->vs_hw, VIOXFER_RUNNING);
}

static void
vioxfer_reset(struct vioxfer *st, struct vioxfer_doneq *q)
{

	if (atomic_cas_uint(&st->vs_hw, VIOXFER_RUNNING,
	    VIOXFER_RESETTING) != VIOXFER_RUNNING)
		return;
	virtio_device_reset(st->vs_vq->vq_owner);
	membar_producer();
	WRITE_ONCE(st->vs_hw, VIOXFER_RESET_WAIT);
	vioxfer_recover(st, q);
}

static void
vioxfer_watch(void *arg)
{
	struct vioxfer *st = arg;
	struct vioxfer_doneq q = SIMPLEQ_HEAD_INITIALIZER(q);
	struct vioxfer_req *sr;
	int i;

	if (READ_ONCE(st->vs_hw) >= VIOXFER_DUMP_START)
		return;
	mtx_enter(&st->vs_mtx);
	st->vs_timer_armed = 0;
	if (READ_ONCE(st->vs_hw) == VIOXFER_RESET_WAIT)
		vioxfer_recover(st, &q);
	else if (READ_ONCE(st->vs_hw) == VIOXFER_RUNNING && !st->vs_failed) {
		/* Poll for a missed interrupt without resetting a slow device. */
		vioxfer_collect(st, &q);
		for (i = 0; i < st->vs_nreqs - 1; i++) {
			sr = &st->vs_reqs[i];
			if (sr->sr_active != NULL) {
				vioxfer_arm(st);
				break;
			}
		}
	}
	mtx_leave(&st->vs_mtx);
	vioxfer_done(&q);
}

static void
vioxfer_submit(struct vioxfer *st, struct vioxfer_req *sr,
    struct scsi_xfer *xs, int len, int dump)
{
	struct virtqueue *vq = dump ? &st->vs_dumpvq : st->vs_vq;
	struct virtio_softc *vsc = vq->vq_owner;

	bus_dma_tag_t dmat = vsc->sc_dmat;
	int out = ISSET(xs->flags, SCSI_DATA_OUT);
	int slot = dump ? st->vs_dumpslot : sr->sr_slot;

	if (!dump)
		MUTEX_ASSERT_LOCKED(&st->vs_mtx);
	KASSERT(sr->sr_active == NULL);
	sr->sr_active = xs;
	sr->sr_len = len;
	sr->sr_read = ISSET(xs->flags, SCSI_DATA_IN);
	virtio_enqueue_trim(vq, slot, 2 + (len ? sr->sr_data->dm_nsegs : 0));
	bus_dmamap_sync(dmat, sr->sr_control, 0, st->vs_cmdlen,
	    BUS_DMASYNC_PREWRITE);
	bus_dmamap_sync(dmat, sr->sr_control, st->vs_resoff, st->vs_reslen,
	    BUS_DMASYNC_PREREAD);
	if (len)
		bus_dmamap_sync(dmat, sr->sr_data, 0, len,
		    out ? BUS_DMASYNC_PREWRITE : BUS_DMASYNC_PREREAD);
	virtio_enqueue_p(vq, slot, sr->sr_control, 0, st->vs_cmdlen, 1);
	if (len && (out || st->vs_status_last)) {
		if (dump)
			virtio_enqueue_p(vq, slot, sr->sr_data, 0, len, 1);
		else
			virtio_enqueue(vq, slot, sr->sr_data, out);
	}
	virtio_enqueue_p(vq, slot, sr->sr_control, st->vs_resoff,
	    st->vs_reslen, 0);
	if (len && !out && !st->vs_status_last)
		virtio_enqueue(vq, slot, sr->sr_data, 0);
	virtio_enqueue_commit(vsc, vq, slot, 1);
}

void
vioxfer_start(struct vioxfer *st, struct vioxfer_req *sr,
    struct scsi_xfer *xs, uint64_t lba, int len)
{
	struct vioxfer_doneq q = SIMPLEQ_HEAD_INITIALIZER(q);
	void *data = xs->data;
	unsigned int hw;
	int poll = ISSET(xs->flags, SCSI_POLL);
	int resetwait = VIOXFER_WATCH_MSEC;
	int error = XS_DRIVER_STUFFUP;

	if (poll)
		data = st->vs_pollbuf;
	mtx_enter(&st->vs_mtx);
	hw = READ_ONCE(st->vs_hw);
	if (hw == VIOXFER_RESETTING || hw == VIOXFER_RESET_WAIT) {
		/* Retry after reset, without loading or changing a DMA map. */
		KASSERT(sr->sr_active == NULL && sr->sr_pending == NULL);
		sr->sr_pending = xs;
		goto queued;
	}
	if (poll && st->vs_pollreq != NULL)
		error = XS_BUSY;
	if (st->vs_failed || hw != VIOXFER_RUNNING || error == XS_BUSY ||
	    st->vs_cmd(xs, lba) != 0 ||
	    (len && bus_dmamap_load(st->vs_vq->vq_owner->sc_dmat, sr->sr_data,
	    data, len, NULL, BUS_DMA_NOWAIT | (ISSET(xs->flags, SCSI_DATA_IN) ?
	    BUS_DMA_READ : BUS_DMA_WRITE)) != 0)) {
		mtx_leave(&st->vs_mtx);
		xs->resid = xs->datalen;
		xs->error = error;
		scsi_done(xs);
		return;
	}

	if (poll) {
		st->vs_pollreq = sr;
		if (len && ISSET(xs->flags, SCSI_DATA_OUT))
			memcpy(data, xs->data, len);
		else if (len)
			memset(data, 0, len);
	} else
		vioxfer_arm(st);
	vioxfer_submit(st, sr, xs, len, 0);

queued:
	mtx_leave(&st->vs_mtx);
	if (!poll)
		return;

	for (;;) {
		mtx_enter(&st->vs_mtx);
		hw = READ_ONCE(st->vs_hw);
		if (hw == VIOXFER_RUNNING && !st->vs_failed)
			vioxfer_collect(st, &q);
		else if (hw == VIOXFER_RESET_WAIT)
			vioxfer_recover(st, &q);
		else if (hw >= VIOXFER_DUMP_READY && sr->sr_active != NULL)
			vioxfer_finish(st, sr, XS_RESET);
		if (sr->sr_active != NULL && hw != VIOXFER_RUNNING &&
		    --resetwait == 0) {
			/* Only the private buffer and command can still be in use. */
			sr->sr_active = NULL;
			/* A retry could execute the same write twice. */
			xs->error = XS_DRIVER_STUFFUP;
			xs->resid = xs->datalen;
		}
		poll = sr->sr_active != NULL || sr->sr_pending != NULL;
		mtx_leave(&st->vs_mtx);
		vioxfer_done(&q);
		if (!poll)
			break;
		delay(1000);
	}

	scsi_done(xs);
}

/*
 * Reset stops DMA to the working ring. A CPU interrupted during enqueue
 * can only notify the same queue index. Its descriptors are in the old
 * ring. A concurrent reset could reprogram the device and is excluded.
 */
int
vioxfer_dump(struct vioxfer *st, struct scsi_link *link, uint64_t lba,
    caddr_t data, size_t size, uint32_t secsize)
{
	struct virtqueue *vq = &st->vs_dumpvq;
	struct virtio_softc *vsc = vq->vq_owner;
	struct vioxfer_req *sr = &st->vs_reqs[st->vs_nreqs - 1];
	struct scsi_xfer *xs = &sr->sr_xfer;
	struct scsi_rw_10 *rw;
	struct scsi_rw_16 *rw16;
	size_t chunk;
	uint32_t blocks;
	unsigned int hw;
	int slot, t, error = 0;

	if (!cold && panicstr == NULL && !db_active)
		return EBUSY;
	if (secsize == 0 || secsize > st->vs_dumpmax || size % secsize ||
	    lba > UINT64_MAX - size / secsize)
		return EINVAL;

	hw = atomic_cas_uint(&st->vs_hw, VIOXFER_RUNNING, VIOXFER_DUMP_START);
	if (hw == VIOXFER_RESET_WAIT &&
	    atomic_cas_uint(&st->vs_hw, VIOXFER_RESET_WAIT,
	    VIOXFER_DUMP_START) == VIOXFER_RESET_WAIT)
		hw = VIOXFER_RUNNING;
	if (hw == VIOXFER_RUNNING) {
		error = virtio_reset_wait(vsc, 15000);
		if (error) {
			/* DMA to the working ring may still be active. */
			WRITE_ONCE(st->vs_hw, VIOXFER_DUMP_UNFENCED);
			return error;
		}
		if (virtio_negotiate_features(vsc, NULL) != 0 ||
		    vsc->sc_active_features != st->vs_features ||
		    (st->vs_check != NULL && !st->vs_check(st)) ||
		    virtio_read_queue_size(vsc, vq->vq_index) != vq->vq_num) {
			error = EIO;
			goto fail;
		}
		virtio_setup_queue(vsc, vq, vq->vq_dmamap->dm_segs[0].ds_addr);
		/* PCI kicks use the notify offset for this hardware queue. */
		if (vq->vq_notify_off != st->vs_vq->vq_notify_off) {
			error = EIO;
			goto fail;
		}
		virtio_stop_vq_intr(vsc, vq);
		virtio_reinit_end(vsc);
		WRITE_ONCE(st->vs_hw, VIOXFER_DUMP_BUSY);
	} else if (atomic_cas_uint(&st->vs_hw, VIOXFER_DUMP_READY,
	    VIOXFER_DUMP_BUSY) != VIOXFER_DUMP_READY)
		return hw == VIOXFER_DUMP_FAILED ? EIO :
		    hw == VIOXFER_DUMP_UNFENCED ? ETIMEDOUT : EBUSY;

	while (size != 0) {
		memset(xs, 0, sizeof(*xs));
		xs->sc_link = link;
		xs->io = sr->sr_io;
		xs->flags = SCSI_NOSLEEP | SCSI_POLL;
		chunk = MIN(size, st->vs_dumpmax);
		chunk -= chunk % secsize;
		blocks = chunk / secsize;
		memcpy(st->vs_dumpbuf, data, chunk);
		xs->data = st->vs_dumpbuf;
		xs->datalen = chunk;
		xs->flags |= SCSI_DATA_OUT;
		if (lba + blocks - 1 <= UINT32_MAX && blocks <= UINT16_MAX) {
			rw = (struct scsi_rw_10 *)&xs->cmd;
			rw->opcode = WRITE_10;
			_lto4b(lba, rw->addr);
			_lto2b(blocks, rw->length);
			xs->cmdlen = sizeof(*rw);
		} else {
			rw16 = (struct scsi_rw_16 *)&xs->cmd;
			rw16->opcode = WRITE_16;
			_lto8b(lba, rw16->addr);
			_lto4b(blocks, rw16->length);
			xs->cmdlen = sizeof(*rw16);
		}

		error = st->vs_cmd(xs, lba);
		if (error)
			goto fail;
		vioxfer_submit(st, sr, xs, chunk, 1);
		for (t = 0; t < 15000; t++) {
			if (virtio_vq_pending(vsc, vq)) {
				error = virtio_dequeue(vsc, vq, &slot, NULL);
				if (error)
					goto fail;
				break;
			}
			delay(1000);
		}
		if (t == 15000 || slot != st->vs_dumpslot ||
		    virtio_vq_pending(vsc, vq)) {
			error = t == 15000 ? ETIMEDOUT : EIO;
			goto fail;
		}

		vioxfer_finish(st, sr, 0);
		if (xs->error || xs->resid) {
			error = EIO;
			goto fail;
		}

		data += chunk;
		lba += blocks;
		size -= chunk;
	}

	membar_producer();
	WRITE_ONCE(st->vs_hw, VIOXFER_DUMP_READY);
	return 0;

fail:
	/* A timed-out device may still be using the dump buffer. */
	WRITE_ONCE(st->vs_hw, VIOXFER_DUMP_FAILED);
	return error;
}
#endif
