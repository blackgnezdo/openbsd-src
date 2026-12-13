/* $OpenBSD$ */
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

#ifndef _DEV_PV_VIOXFER_H_
#define _DEV_PV_VIOXFER_H_

#include <sys/timeout.h>

/*
 * [I] Set during attach.
 * [m] Protected by vs_mtx. Dump requests are private to the dumping CPU.
 * [a] Atomic.
 * [x] Accessed by the caller holding the SCSI request.
 * [d] Accessed by the dumping CPU after attach.
 */
struct vioxfer_req {
	bus_dmamap_t		 sr_control;	/* [I] command and response */
	bus_dmamap_t		 sr_data;	/* [I] data */
	void			*sr_io;		/* [I] adapter request */
	int			 sr_slot;	/* [I] */
	struct scsi_xfer	*sr_active;	/* [m] */
	struct scsi_xfer	*sr_pending;	/* [m] waiting for reset */
	int			 sr_len;	/* [m] */
	int			 sr_read;	/* [m] */
	struct scsi_xfer	 sr_xfer;	/* [x] */
};

struct vioxfer {
	struct virtqueue	 vs_dumpvq;	/* [d] */
	uint64_t		 vs_features;	/* [I] */
	int			 vs_dumpslot;	/* [I] */
	struct timeout		 vs_timer;	/* [m] */
	int			 vs_timer_armed;	/* [m] */
	/* [I] private buffer for polled I/O */
	void			*vs_pollbuf;
	struct vioxfer_req	*vs_pollreq;	/* [m] */
	size_t			 vs_dumpmax;	/* [I] */
	struct mutex		 vs_mtx;	/* [I] request queue */
	struct virtqueue	*vs_vq;		/* [I] */
	struct vioxfer_req	*vs_reqs;	/* [I] */
	int			 vs_nreqs;	/* [I] */
	int			 vs_failed;	/* [m] */
	unsigned int		 vs_hw;		/* [a] reset and dump state */
	bus_dma_segment_t	 vs_dumpseg;	/* [I] */
	void			*vs_dumpbuf;	/* [I] */
	int			 vs_status_last;	/* [I] */
	size_t			 vs_cmdlen;	/* [I] */
	size_t			 vs_resoff;	/* [I] */
	size_t			 vs_reslen;	/* [I] */
	/* [I] */
	void			(*vs_result)(struct scsi_xfer *, int);
	int			(*vs_check)(struct vioxfer *);	/* [I] */
	/* [I] */
	int			(*vs_cmd)(struct scsi_xfer *, uint64_t);
};

int	vioxfer_alloc(struct vioxfer *, struct virtqueue *, int);
int	vioxfer_init(struct vioxfer *, struct virtqueue *);
void	vioxfer_start(struct vioxfer *, struct vioxfer_req *,
	    struct scsi_xfer *, uint64_t, int);
void	vioxfer_destroy(struct vioxfer *);
int	vioxfer_intr(struct vioxfer *);
int	vioxfer_dump(struct vioxfer *, struct scsi_link *, uint64_t,
	    caddr_t, size_t, uint32_t);

#endif
