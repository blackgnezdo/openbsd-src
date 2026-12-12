/*	$OpenBSD: mpathvar.h,v 1.10 2019/09/27 23:07:42 krw Exp $ */

/*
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

#ifndef _SCSI_MPATHVAR_H
#define _SCSI_MPATHVAR_H

struct mpath_group;
struct mpath_dev;

/*
 * Locks used to protect struct members in struct mpath_ops:
 *	I	immutable after initialization
 */
struct mpath_ops {
	char	op_name[16];
	int	(*op_checksense)(struct scsi_xfer *);
	void	(*op_status)(struct scsi_link *);
	/* [I] supported callbacks and path types */
	u_int op_flags;
#define MPATH_OPS_MP_SYMMETRIC 0x01 /* checksense never requests failover */
};

#define MPATH_SENSE_DECLINED	0 /* path driver declined to interpret sense */
#define MPATH_SENSE_FAILOVER	1 /* sense says controllers have failed over */

#define MPATH_S_UNKNOWN		-1
#define MPATH_S_ACTIVE		0
#define MPATH_S_PASSIVE		1

/*
 * Locks used to protect struct members in struct mpath_path:
 *	C	set during configuration and stable while in use
 *	d	p_dev->d_mtx
 */
struct mpath_path {
	/* the path driver must set these */
	struct scsi_xshandler	 p_xsh;
	struct scsi_link	*p_link;
	int			 p_gid;

	/* the following are private to mpath.c */
	TAILQ_ENTRY(mpath_path)	 p_entry;
	struct mpath_group	*p_group;
	int			 p_state;
	/* valid until path references drain */
	struct mpath_dev	*p_dev;	/* [C] */
	u_int p_closed, p_leases, p_waiters;	/* [d] */
};

int			 mpath_path_probe(struct scsi_link *);
int			 mpath_path_attach(struct mpath_path *, u_int,
			    const struct mpath_ops *);
void			 mpath_path_status(struct mpath_path *, int);
int			 mpath_path_detach(struct mpath_path *);
void			 mpath_path_join(struct mpath_path *);

void			 mpath_start(struct mpath_path *, struct scsi_xfer *);

struct device		*mpath_bootdv(struct device *);

#endif /* _SCSI_MPATHVAR_H */
