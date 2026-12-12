/*	$OpenBSD: mpath.c,v 1.59 2025/09/16 12:18:10 hshoexer Exp $ */

/*
 * Copyright (c) 2009 David Gwynne <dlg@openbsd.org>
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
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/device.h>
#include <sys/conf.h>
#include <sys/queue.h>
#include <sys/rwlock.h>
#include <sys/ioctl.h>

#include <scsi/scsi_all.h>
#include <scsi/scsiconf.h>
#include <scsi/mpathvar.h>

#define MPATH_BUSWIDTH 256

int		mpath_match(struct device *, void *, void *);
void		mpath_attach(struct device *, struct device *, void *);

TAILQ_HEAD(mpath_paths, mpath_path);

struct mpath_group {
	TAILQ_ENTRY(mpath_group) g_entry;
	struct mpath_paths	 g_paths;
	struct mpath_dev	*g_dev;
	u_int			 g_id;
};
TAILQ_HEAD(mpath_groups, mpath_group);

#define MPATH_IO_MAX 16
#define MPATH_SCAN_MAX 64
#define MPATH_RETRIES_MAX 8

#ifdef SCSI_IOPOOL_ACYCLIC
/*
 * Locks used to protect struct members in struct mpath_io:
 *	d	d_mtx
 *	x	exclusive access to this transfer
 */
struct mpath_io {
	struct scsi_xfer mi_xs;		/* [x] */
	struct scsi_xfer *mi_child;	/* [x] */
	struct mpath_path *mi_path;	/* [x] */
	u_int mi_busy, mi_retries;	/* [d] mi_busy, [x] mi_retries */
};
#endif

/*
 * Locks used to protect struct members in struct mpath_dev:
 *	d	d_mtx
 */
struct mpath_dev {
	struct mutex		 d_mtx;

	struct scsi_xfer_list	 d_xfers;
	struct mpath_path	*d_next_path;

	struct mpath_groups	 d_groups;

	struct mpath_group	*d_failover_iter;
	/* path in the kernel-locked status callback */
	struct mpath_path	*d_status_path;	/* [d] */
	struct timeout		 d_failover_tmo;
	u_int			 d_failover;

#ifdef SCSI_IOPOOL_ACYCLIC
	struct scsi_iopool d_pool;
	struct mpath_io d_ios[MPATH_IO_MAX];
#endif
	const struct mpath_ops	*d_ops;
	struct devid		*d_id;
};

struct mpath_softc {
	struct device		sc_dev;
	struct scsibus_softc	*sc_scsibus;
	struct mpath_dev	*sc_devs[MPATH_BUSWIDTH];
};
#define DEVNAME(_s) ((_s)->sc_dev.dv_xname)

struct mpath_softc	*mpath;

const struct cfattach mpath_ca = {
	sizeof(struct mpath_softc),
	mpath_match,
	mpath_attach
};

struct cfdriver mpath_cd = {
	NULL,
	"mpath",
	DV_DULL,
	CD_COCOVM
};

void		mpath_cmd(struct scsi_xfer *);
void		mpath_minphys(struct buf *, struct scsi_link *);
int		mpath_probe(struct scsi_link *);
static void	mpath_shutdown(struct scsi_link *);

struct mpath_path *mpath_next_path(struct mpath_dev *);
void		mpath_done(struct scsi_xfer *);

void		mpath_failover(struct mpath_dev *);
void		mpath_failover_start(void *);
void		mpath_failover_check(struct mpath_dev *);

const struct scsi_adapter mpath_switch = {
	mpath_cmd, NULL, mpath_probe, NULL, NULL
};

void		mpath_xs_stuffup(struct scsi_xfer *);
#ifdef SCSI_IOPOOL_ACYCLIC
static int mpath_mp_leaf(struct mpath_path *);
static struct mpath_path *mpath_mp_next(struct mpath_dev *);
static int mpath_mp_ready(void *);
static int mpath_mp_retry(void *);
static void *mpath_io_get(void *);
static void *mpath_io_get_polled(void *);
static void mpath_io_put(void *, void *);
static void mpath_path_leave(struct mpath_path *);
static void mpath_io_child_put(struct mpath_io *);
static struct scsi_xfer *mpath_io_xs(void *, void *);
static void mpath_mp_start(struct scsi_xfer *);
static void mpath_mp_park(struct scsi_xfer *);
static void mpath_mp_done(struct scsi_xfer *);
#endif

int
mpath_match(struct device *parent, void *match, void *aux)
{
	return (1);
}

void
mpath_attach(struct device *parent, struct device *self, void *aux)
{
	struct mpath_softc		*sc = (struct mpath_softc *)self;
	struct scsibus_attach_args	saa;

	mpath = sc;

	printf("\n");

	saa.saa_adapter = &mpath_switch;
	saa.saa_adapter_softc = sc;
	saa.saa_adapter_target = SDEV_NO_ADAPTER_TARGET;
	saa.saa_adapter_buswidth = MPATH_BUSWIDTH;
	saa.saa_luns = 1;
	saa.saa_openings = 1024; /* XXX magical */
	saa.saa_pool = NULL;
	saa.saa_quirks = saa.saa_flags = 0;
	saa.saa_wwpn = saa.saa_wwnn = 0;

	sc->sc_scsibus = (struct scsibus_softc *)config_found(&sc->sc_dev,
	    &saa, scsiprint);
}

void
mpath_xs_stuffup(struct scsi_xfer *xs)
{
	xs->error = XS_DRIVER_STUFFUP;
	scsi_done(xs);
}

int
mpath_probe(struct scsi_link *link)
{
	struct mpath_softc *sc = link->bus->sb_adapter_softc;
	struct mpath_dev *d = sc->sc_devs[link->target];

	if (link->lun != 0 || d == NULL)
		return (ENXIO);

	link->id = devid_copy(d->d_id);
	link->io_shutdown = mpath_shutdown;
#ifdef SCSI_IOPOOL_ACYCLIC
	if (ISSET(d->d_ops->op_flags, MPATH_OPS_MP_SYMMETRIC) &&
	    mpath_mp_ready(d)) {
		link->pool = &d->d_pool;
		link->openings = MPATH_IO_MAX;
	}
#endif

	return (0);
}

struct mpath_path *
mpath_next_path(struct mpath_dev *d)
{
	struct mpath_group *g;
	struct mpath_path *p;

#ifdef DIAGNOSTIC
	if (d == NULL)
		panic("%s: d is NULL", __func__);
#endif /* DIAGNOSTIC */

	p = d->d_next_path;
	if (p != NULL) {
		d->d_next_path = TAILQ_NEXT(p, p_entry);
		if (d->d_next_path == NULL &&
		    (g = TAILQ_FIRST(&d->d_groups)) != NULL)
			d->d_next_path = TAILQ_FIRST(&g->g_paths);
	}

	return (p);
}

void
mpath_cmd(struct scsi_xfer *xs)
{
	struct scsi_link *link = xs->sc_link;
	struct mpath_softc *sc = link->bus->sb_adapter_softc;
	struct mpath_dev *d = sc->sc_devs[link->target];
	struct mpath_path *p;
	struct scsi_xfer *mxs;

#ifdef DIAGNOSTIC
	if (d == NULL)
		panic("mpath_cmd issued against nonexistent device");
#endif /* DIAGNOSTIC */

#ifdef SCSI_IOPOOL_ACYCLIC
	if (link->pool == &d->d_pool) {
		struct mpath_io *io = xs->io;

		/* Every mode consumes the child reserved by this pool. */
		io->mi_retries = MIN(MAX(xs->retries, 0), MPATH_RETRIES_MAX);
		mpath_mp_start(xs);
		return;
	}
#endif

	if (ISSET(xs->flags, SCSI_POLL)) {
		mtx_enter(&d->d_mtx);
		p = mpath_next_path(d);
		mtx_leave(&d->d_mtx);
		if (p == NULL) {
			mpath_xs_stuffup(xs);
			return;
		}

		mxs = scsi_xs_get(p->p_link, xs->flags);
		if (mxs == NULL) {
			mpath_xs_stuffup(xs);
			return;
		}

		memcpy(&mxs->cmd, &xs->cmd, xs->cmdlen);
		mxs->cmdlen = xs->cmdlen;
		mxs->data = xs->data;
		mxs->datalen = xs->datalen;
		mxs->retries = xs->retries;
		mxs->timeout = xs->timeout;
		mxs->bp = xs->bp;

		scsi_xs_sync(mxs);

		xs->error = mxs->error;
		xs->status = mxs->status;
		xs->resid = mxs->resid;

		memcpy(&xs->sense, &mxs->sense, sizeof(xs->sense));

		scsi_xs_put(mxs);
		scsi_done(xs);
		return;
	}

	mtx_enter(&d->d_mtx);
	if (ISSET(link->state, SDEV_S_DYING)) {
		mtx_leave(&d->d_mtx);
		mpath_xs_stuffup(xs);
		return;
	}
	SIMPLEQ_INSERT_TAIL(&d->d_xfers, xs, xfer_list);
	p = mpath_next_path(d);
	mtx_leave(&d->d_mtx);

	if (p != NULL)
		scsi_xsh_add(&p->p_xsh);
}

void
mpath_start(struct mpath_path *p, struct scsi_xfer *mxs)
{
	struct mpath_dev *d = p->p_dev;
	struct scsi_xfer *xs;
	int addxsh = 0;
#ifdef SCSI_IOPOOL_ACYCLIC
	struct mpath_io *io = NULL;
#endif

	if (d == NULL)
		goto fail;

	mtx_enter(&d->d_mtx);
	if (p->p_closed || ISSET(p->p_link->state, SDEV_S_DYING)) {
		mtx_leave(&d->d_mtx);
		goto fail;
	}
	xs = SIMPLEQ_FIRST(&d->d_xfers);
#ifdef SCSI_IOPOOL_ACYCLIC
	if (xs != NULL && xs->sc_link->pool == &d->d_pool) {
		if (!mpath_mp_leaf(p)) {
			mtx_leave(&d->d_mtx);
			goto fail;
		}
		io = xs->io;
		KASSERT(io->mi_child == NULL && io->mi_path == NULL);
		KASSERT(p->p_leases != UINT_MAX);
		p->p_leases++;
		io->mi_path = p;
		io->mi_child = mxs;
	}
#endif
	if (xs != NULL) {
		SIMPLEQ_REMOVE_HEAD(&d->d_xfers, xfer_list);
		if (!SIMPLEQ_EMPTY(&d->d_xfers))
			addxsh = 1;
	}
	mtx_leave(&d->d_mtx);

	if (xs == NULL)
		goto fail;

#ifdef SCSI_IOPOOL_ACYCLIC
	if (io != NULL) {
		mpath_mp_start(xs);
		goto next;
	}
#endif
	memcpy(&mxs->cmd, &xs->cmd, xs->cmdlen);
	mxs->cmdlen = xs->cmdlen;
	mxs->data = xs->data;
	mxs->datalen = xs->datalen;
	mxs->retries = xs->retries;
	mxs->timeout = xs->timeout;
	mxs->bp = xs->bp;
	mxs->flags = xs->flags;
#ifdef SCSI_IOPOOL_ACYCLIC
	/* This submit routine and callback still need the kernel lock. */
	CLR(mxs->flags, SCSI_MPSAFE_DONE | SCSI_MPSAFE_SUBMIT);
#endif

	mxs->cookie = xs;
	mxs->done = mpath_done;

	scsi_xs_exec(mxs);

#ifdef SCSI_IOPOOL_ACYCLIC
next:
#endif
	if (addxsh)
		scsi_xsh_add(&p->p_xsh);

	return;
fail:
	scsi_xs_put(mxs);
}

void
mpath_done(struct scsi_xfer *mxs)
{
	struct scsi_xfer *xs = mxs->cookie;
	struct scsi_link *link = xs->sc_link;
	struct mpath_softc *sc = link->bus->sb_adapter_softc;
	struct mpath_dev *d = sc->sc_devs[link->target];
	struct mpath_path *p;

	switch (mxs->error) {
	case XS_SELTIMEOUT: /* physical path is gone, try the next */
	case XS_RESET:
		mtx_enter(&d->d_mtx);
		if (ISSET(link->state, SDEV_S_DYING)) {
			mtx_leave(&d->d_mtx);
			goto complete;
		}
		SIMPLEQ_INSERT_HEAD(&d->d_xfers, xs, xfer_list);
		p = mpath_next_path(d);
		mtx_leave(&d->d_mtx);

		scsi_xs_put(mxs);

		if (p != NULL)
			scsi_xsh_add(&p->p_xsh);
		return;
	case XS_SENSE:
		switch (d->d_ops->op_checksense(mxs)) {
		case MPATH_SENSE_FAILOVER:
			mtx_enter(&d->d_mtx);
			if (ISSET(link->state, SDEV_S_DYING)) {
				mtx_leave(&d->d_mtx);
				goto complete;
			}
			SIMPLEQ_INSERT_HEAD(&d->d_xfers, xs, xfer_list);
			p = mpath_next_path(d);
			mtx_leave(&d->d_mtx);

			scsi_xs_put(mxs);

			mpath_failover(d);
			return;
		case MPATH_SENSE_DECLINED:
			break;
#ifdef DIAGNOSTIC
		default:
			panic("unexpected return from checksense");
#endif /* DIAGNOSTIC */
		}
		break;
	}

complete:
	xs->error = mxs->error;
	xs->status = mxs->status;
	xs->resid = mxs->resid;

	memcpy(&xs->sense, &mxs->sense, sizeof(xs->sense));

	scsi_xs_put(mxs);

	scsi_done(xs);
}

void
mpath_failover(struct mpath_dev *d)
{
	if (!scsi_pending_start(&d->d_mtx, &d->d_failover))
		return;

	mpath_failover_start(d);
}

void
mpath_failover_start(void *xd)
{
	struct mpath_dev *d = xd;

	mtx_enter(&d->d_mtx);
	d->d_failover_iter = TAILQ_FIRST(&d->d_groups);
	mtx_leave(&d->d_mtx);

	mpath_failover_check(d);
}

void
mpath_failover_check(struct mpath_dev *d)
{
	struct mpath_group *g;
	struct mpath_path *p = NULL;

	KERNEL_ASSERT_LOCKED();

	mtx_enter(&d->d_mtx);
	if (d->d_status_path != NULL) {
		mtx_leave(&d->d_mtx);
		return;
	}
	g = d->d_failover_iter;
	while (g != NULL) {
		TAILQ_FOREACH(p, &g->g_paths, p_entry) {
			if (!p->p_closed && !ISSET(p->p_link->state, SDEV_S_DYING))
				break;
		}
		if (p != NULL)
			break;
		g = TAILQ_NEXT(g, g_entry);
	}
	d->d_failover_iter = g;
	d->d_status_path = p;
	mtx_leave(&d->d_mtx);

	if (p == NULL)
		timeout_add_sec(&d->d_failover_tmo, 1);
	else
		d->d_ops->op_status(p->p_link);
}

void
mpath_path_status(struct mpath_path *p, int status)
{
	struct mpath_dev *d = p->p_dev;
	struct mpath_group *g;

	KERNEL_ASSERT_LOCKED();

	if (d == NULL)
		return;
	mtx_enter(&d->d_mtx);
	/*
	 * The path reference survives acquisition of the kernel lock, but the
	 * device could have been deactivated in the meantime.
	 */
	if (d->d_status_path != p) {
		mtx_leave(&d->d_mtx);
		return;
	}
	d->d_status_path = NULL;
	g = p->p_group;
	if (p->p_closed || g == NULL || ISSET(p->p_link->state, SDEV_S_DYING)) {
		mtx_leave(&d->d_mtx);
		mpath_failover_check(d);
		return;
	}
	if (status == MPATH_S_ACTIVE) {
		TAILQ_REMOVE(&d->d_groups, g, g_entry);
		TAILQ_INSERT_HEAD(&d->d_groups, g, g_entry);
		d->d_next_path = p;
	} else
		d->d_failover_iter = TAILQ_NEXT(g, g_entry);
	mtx_leave(&d->d_mtx);

	if (status == MPATH_S_ACTIVE) {
		scsi_xsh_add(&p->p_xsh);
		if (!scsi_pending_finish(&d->d_mtx, &d->d_failover))
			mpath_failover_start(d);
	} else
		mpath_failover_check(d);
}

void
mpath_minphys(struct buf *bp, struct scsi_link *link)
{
	struct mpath_softc *sc = link->bus->sb_adapter_softc;
	struct mpath_dev *d = sc->sc_devs[link->target];
	struct mpath_group *g;
	struct mpath_path *p;

#ifdef DIAGNOSTIC
	if (d == NULL)
		panic("mpath_minphys against nonexistent device");
#endif /* DIAGNOSTIC */

	mtx_enter(&d->d_mtx);
	TAILQ_FOREACH(g, &d->d_groups, g_entry) {
		TAILQ_FOREACH(p, &g->g_paths, p_entry) {
			/* XXX crossing layers with mutex held */
			if (p->p_link->bus->sb_adapter->dev_minphys != NULL)
				p->p_link->bus->sb_adapter->dev_minphys(bp,
				    p->p_link);
		}
	}
	mtx_leave(&d->d_mtx);
}

int
mpath_path_probe(struct scsi_link *link)
{
	if (mpath == NULL)
		return (ENXIO);

	if (link->id == NULL)
		return (EINVAL);

	if (ISSET(link->flags, SDEV_UMASS))
		return (EINVAL);

	if (mpath == link->bus->sb_adapter_softc)
		return (ENXIO);

	return (0);
}

int
mpath_path_attach(struct mpath_path *p, u_int g_id, const struct mpath_ops *ops)
{
	struct mpath_softc *sc = mpath;
	struct scsi_link *link = p->p_link;
	struct mpath_dev *d = NULL;
	struct mpath_group *g;
	int newdev = 0, addxsh = 0;
	int target;

#ifdef DIAGNOSTIC
	if (p->p_link == NULL)
		panic("mpath_path_attach: NULL link");
	if (p->p_group != NULL)
		panic("mpath_path_attach: group is not NULL");
#endif /* DIAGNOSTIC */

	for (target = 0; target < MPATH_BUSWIDTH; target++) {
		if ((d = sc->sc_devs[target]) == NULL)
			continue;

		if (DEVID_CMP(d->d_id, link->id) && d->d_ops == ops)
			break;

		d = NULL;
	}

	if (d == NULL) {
		for (target = 0; target < MPATH_BUSWIDTH; target++) {
			if (sc->sc_devs[target] == NULL)
				break;
		}
		if (target >= MPATH_BUSWIDTH)
			return (ENXIO);

		d = malloc(sizeof(*d), M_DEVBUF, M_WAITOK | M_CANFAIL | M_ZERO);
		if (d == NULL)
			return (ENOMEM);

		mtx_init(&d->d_mtx, IPL_BIO);
		TAILQ_INIT(&d->d_groups);
		SIMPLEQ_INIT(&d->d_xfers);
		d->d_id = devid_copy(link->id);
		d->d_ops = ops;
#ifdef SCSI_IOPOOL_ACYCLIC
		if (ISSET(ops->op_flags, MPATH_OPS_MP_SYMMETRIC)) {
			scsi_iopool_init_mpsafe(&d->d_pool, d, mpath_io_get, mpath_io_put);
			d->d_pool.io_get_polled = mpath_io_get_polled;
			d->d_pool.io_retry = mpath_mp_retry;
			d->d_pool.io_xs = mpath_io_xs;
			d->d_pool.flags |= SCSI_IOPOOL_MPSAFE_SUBMIT |
			    SCSI_IOPOOL_ACYCLIC |
			    SCSI_IOPOOL_NODUMP;
#ifdef UPC
			d->d_pool.flags |= SCSI_IOPOOL_UNMAPPED;
#else
			d->d_pool.flags |= SCSI_IOPOOL_MAPPED_BIO;
#endif
		}
#endif

		timeout_set(&d->d_failover_tmo, mpath_failover_start, d);

		sc->sc_devs[target] = d;
		newdev = 1;
	} else {
		/*
		 * instead of carrying identical values in different devid
		 * instances, delete the new one and reference the old one in
		 * the new scsi_link.
		 */
		devid_free(link->id);
		link->id = devid_copy(d->d_id);
	}

	TAILQ_FOREACH(g, &d->d_groups, g_entry) {
		if (g->g_id == g_id)
			break;
	}

	if (g == NULL) {
		g = malloc(sizeof(*g),  M_DEVBUF,
		    M_WAITOK | M_CANFAIL | M_ZERO);
		if (g == NULL) {
			if (newdev) {
				free(d, M_DEVBUF, sizeof(*d));
				sc->sc_devs[target] = NULL;
			}

			return (ENOMEM);
		}

		TAILQ_INIT(&g->g_paths);
		g->g_dev = d;
		g->g_id = g_id;

		mtx_enter(&d->d_mtx);
		TAILQ_INSERT_TAIL(&d->d_groups, g, g_entry);
		mtx_leave(&d->d_mtx);
	}

	p->p_group = g;
	p->p_dev = d;
	p->p_closed = p->p_leases = p->p_waiters = 0;

	mtx_enter(&d->d_mtx);
	TAILQ_INSERT_TAIL(&g->g_paths, p, p_entry);
	if (!SIMPLEQ_EMPTY(&d->d_xfers))
		addxsh = 1;

	if (d->d_next_path == NULL)
		d->d_next_path = p;
	mtx_leave(&d->d_mtx);

	if (newdev)
		scsi_probe_target(mpath->sc_scsibus, target);
	else if (addxsh)
		scsi_xsh_add(&p->p_xsh);
#ifdef SCSI_IOPOOL_ACYCLIC
	if (ISSET(ops->op_flags, MPATH_OPS_MP_SYMMETRIC))
		scsi_iopool_run(&d->d_pool);
#endif

	return (0);
}

int
mpath_path_detach(struct mpath_path *p)
{
	struct mpath_group *g = p->p_group;
	struct mpath_dev *d;
	struct mpath_path *np = NULL;
	int empty, checkstatus = 0;

#ifdef DIAGNOSTIC
	if (g == NULL)
		panic("mpath: detaching a path from a nonexistent bus");
#endif /* DIAGNOSTIC */
	d = g->g_dev;
	mtx_enter(&d->d_mtx);
	p->p_closed = 1;
	p->p_group = NULL;
	if (d->d_status_path == p) {
		d->d_status_path = NULL;
		checkstatus = 1;
	}
	TAILQ_REMOVE(&g->g_paths, p, p_entry);
	if (d->d_next_path == p)
		d->d_next_path = TAILQ_FIRST(&g->g_paths);

	if (TAILQ_EMPTY(&g->g_paths)) {
		if (d->d_failover_iter == g)
			d->d_failover_iter = TAILQ_NEXT(g, g_entry);
		TAILQ_REMOVE(&d->d_groups, g, g_entry);
	}
	else
		g = NULL;

	if (!SIMPLEQ_EMPTY(&d->d_xfers)) {
		np = d->d_next_path;
#ifdef SCSI_IOPOOL_ACYCLIC
		if (SIMPLEQ_FIRST(&d->d_xfers)->sc_link->pool == &d->d_pool)
			np = mpath_mp_next(d);
#endif
	}
	empty = TAILQ_EMPTY(&d->d_groups) &&
	    ISSET(d->d_ops->op_flags, MPATH_OPS_MP_SYMMETRIC);
	if (empty)
		d->d_failover = 0;
	mtx_leave(&d->d_mtx);

	if (g != NULL)
		free(g, M_DEVBUF, sizeof(*g));

	scsi_xsh_del(&p->p_xsh);

	if (empty)
		timeout_del(&d->d_failover_tmo);
	else if (checkstatus)
		mpath_failover_check(d);
	else if (np == NULL)
		mpath_failover(d);
	else
		scsi_xsh_add(&np->p_xsh);

	return (0);
}

/*
 * Only shutdown of the upper device cancels commands waiting for a path.
 */
static void
mpath_shutdown(struct scsi_link *link)
{
	struct mpath_softc *sc = link->bus->sb_adapter_softc;
	struct mpath_dev *d = sc->sc_devs[link->target];
	struct scsi_xfer_list canceled = SIMPLEQ_HEAD_INITIALIZER(canceled);
	struct scsi_xfer_list retained = SIMPLEQ_HEAD_INITIALIZER(retained);
	struct scsi_xfer *xs;

	KERNEL_ASSERT_LOCKED();
	KASSERT(ISSET(link->state, SDEV_S_DYING));

	if (d == NULL)
		return;
	mtx_enter(&d->d_mtx);
	while ((xs = SIMPLEQ_FIRST(&d->d_xfers)) != NULL) {
		SIMPLEQ_REMOVE_HEAD(&d->d_xfers, xfer_list);
		if (xs->sc_link == link)
			SIMPLEQ_INSERT_TAIL(&canceled, xs, xfer_list);
		else
			SIMPLEQ_INSERT_TAIL(&retained, xs, xfer_list);
	}
	SIMPLEQ_CONCAT(&d->d_xfers, &retained);
	mtx_leave(&d->d_mtx);
	while ((xs = SIMPLEQ_FIRST(&canceled)) != NULL) {
		SIMPLEQ_REMOVE_HEAD(&canceled, xfer_list);
		mpath_xs_stuffup(xs);
	}
}

struct device *
mpath_bootdv(struct device *dev)
{
	struct mpath_softc *sc = mpath;
	struct mpath_dev *d;
	struct mpath_group *g;
	struct mpath_path *p;
	int target;

	if (sc == NULL)
		return (dev);

	for (target = 0; target < MPATH_BUSWIDTH; target++) {
		if ((d = sc->sc_devs[target]) == NULL)
			continue;

		TAILQ_FOREACH(g, &d->d_groups, g_entry) {
			TAILQ_FOREACH(p, &g->g_paths, p_entry) {
				if (p->p_link->device_softc == dev) {
					return (scsi_get_link(mpath->sc_scsibus,
					    target, 0)->device_softc);
				}
			}
		}
	}

	return (dev);
}

#ifdef SCSI_IOPOOL_ACYCLIC
/*
 * A symmetric path refers to one hardware device. d_mtx protects path
 * selection, closure and reference counts. MP callbacks run without the kernel
 * lock. Legacy and polled commands require it. Neither path enters VFS, touches
 * user memory or submits to another mpath pool. Queueing requires a descriptor,
 * a path reference and a child transfer. An incomplete scan or a credit
 * shortage can be retried.
 */
static int
mpath_mp_leaf(struct mpath_path *p)
{
	struct scsi_iopool *pool = p->p_link->pool;
	u_int need = SCSI_IOPOOL_MPSAFE | SCSI_IOPOOL_MPSAFE_SUBMIT |
	    SCSI_IOPOOL_LEAF;

#ifdef UPC
	/* Each upper slot must support loading an array of pages. */
	need |= SCSI_IOPOOL_UNMAPPED;
#else
	/* Preserve SD's separate stock mapped-buffer opt-in boundary. */
	need |= SCSI_IOPOOL_MAPPED_BIO;
#endif
	return !p->p_closed && !ISSET(p->p_link->state, SDEV_S_DYING) &&
	    (pool->flags & need) == need && pool->io_xs != NULL;
}

static int
mpath_mp_ready(void *cookie)
{
	struct mpath_dev *d = cookie;
	struct mpath_group *g;
	struct mpath_path *p;
	u_int left = MPATH_SCAN_MAX;
	int ready = 0;

	mtx_enter(&d->d_mtx);
	TAILQ_FOREACH(g, &d->d_groups, g_entry) {
		TAILQ_FOREACH(p, &g->g_paths, p_entry) {
			if (left-- == 0)
				goto out;
			if (mpath_mp_leaf(p)) {
				ready = 1;
				goto out;
			}
		}
	}
out:
	mtx_leave(&d->d_mtx);
	return ready;
}

/* Choose the path that will wake the waiting MP command under d_mtx. */
static struct mpath_path *
mpath_mp_next(struct mpath_dev *d)
{
	struct mpath_path *p, *first = d->d_next_path;

	MUTEX_ASSERT_LOCKED(&d->d_mtx);

	while ((p = mpath_next_path(d)) != NULL) {
		if (mpath_mp_leaf(p))
			return p;
		if (d->d_next_path == first)
			break;
	}
	return NULL;
}

/* Absent paths wait for attach. Only resource pressure needs a timed retry. */
static int
mpath_mp_retry(void *cookie)
{
	struct mpath_dev *d = cookie;
	struct mpath_group *g;
	struct mpath_path *p;
	int retry = 0;

	mtx_enter(&d->d_mtx);
	TAILQ_FOREACH(g, &d->d_groups, g_entry) {
		TAILQ_FOREACH(p, &g->g_paths, p_entry) {
			if (mpath_mp_leaf(p)) {
				retry = 1;
				goto out;
			}
		}
	}
out:
	mtx_leave(&d->d_mtx);
	return retry;
}

/*
 * sym_mpath_sym_ops puts all paths in group zero. A path reference permits
 * d_mtx to be dropped for a nonblocking child allocation. Only referenced paths
 * can be examined without that lock. A scan that finds no eligible path
 * finishes with d_mtx held. If another scan moves the cursor during allocation,
 * this one may return EAGAIN.
 */
static int
mpath_mp_reserve(struct mpath_dev *d, struct mpath_path *skip, int flags,
    struct mpath_path **path, struct scsi_xfer **xfer)
{
	struct mpath_path *first, *p;
	struct scsi_xfer *child;
	u_int left = MPATH_SCAN_MAX;
	int seen = 0, complete = 0;

	*path = NULL;
	*xfer = NULL;
	mtx_enter(&d->d_mtx);
	first = d->d_next_path;
	if (first == NULL) {
		mtx_leave(&d->d_mtx);
		return ENXIO;
	}
	KASSERT(first->p_leases != UINT_MAX);
	first->p_leases++;
	while (left-- != 0 && (p = mpath_next_path(d)) != NULL) {
		complete = (d->d_next_path == first);
		if (p != skip && mpath_mp_leaf(p)) {
			seen = 1;
			KASSERT(p->p_leases != UINT_MAX);
			p->p_leases++;
			mtx_leave(&d->d_mtx);
			child = scsi_xs_get(p->p_link, flags);
			if (child != NULL) {
				*path = p;
				*xfer = child;
				mpath_path_leave(first);
				return 0;
			}
			mpath_path_leave(p);
			mtx_enter(&d->d_mtx);
		}
		if (complete)
			break;
	}
	mtx_leave(&d->d_mtx);
	mpath_path_leave(first);
	return seen || !complete ? EAGAIN : ENXIO;
}

static void *
mpath_io_get_common(struct mpath_dev *d, int flags)
{
	struct mpath_io *io = NULL;
	u_int i;
	int error;

	mtx_enter(&d->d_mtx);
	for (i = 0; i < nitems(d->d_ios); i++) {
		if (!d->d_ios[i].mi_busy) {
			io = &d->d_ios[i];
			io->mi_busy = 1;
			break;
		}
	}
	mtx_leave(&d->d_mtx);
	if (io == NULL)
		return NULL;
	KASSERT(io->mi_child == NULL && io->mi_path == NULL);
	error = mpath_mp_reserve(d, NULL, flags, &io->mi_path, &io->mi_child);
	if (error != 0) {
		/*
		 * The request remains on the upper queue until a path and a
		 * child transfer are available.
		 */
		mtx_enter(&d->d_mtx);
		io->mi_busy = 0;
		mtx_leave(&d->d_mtx);
		return NULL;
	}
	return io;
}

static void *
mpath_io_get(void *cookie)
{
	return mpath_io_get_common(cookie, SCSI_NOSLEEP);
}

static void *
mpath_io_get_polled(void *cookie)
{
	KERNEL_ASSERT_LOCKED();
	KASSERT(cold);
	return mpath_io_get_common(cookie, SCSI_AUTOCONF);
}

static void
mpath_path_leave(struct mpath_path *p)
{
	struct mpath_dev *d = p->p_dev;

	mtx_enter(&d->d_mtx);
	KASSERT(p->p_leases != 0);
	if (--p->p_leases == 0 && p->p_waiters != 0)
		wakeup(&p->p_leases);
	mtx_leave(&d->d_mtx);
}

static void
mpath_io_child_put(struct mpath_io *io)
{
	struct mpath_path *p = io->mi_path;
	struct scsi_xfer *child = io->mi_child;

	io->mi_path = NULL;
	io->mi_child = NULL;
	if (child != NULL)
		scsi_xs_put(child);
	if (p != NULL)
		mpath_path_leave(p);
}

static void
mpath_io_put(void *cookie, void *xio)
{
	struct mpath_dev *d = cookie;
	struct mpath_io *io = xio;

	mpath_io_child_put(io);
	mtx_enter(&d->d_mtx);
	KASSERT(io->mi_busy);
	io->mi_busy = 0;
	mtx_leave(&d->d_mtx);
}

static struct scsi_xfer *
mpath_io_xs(void *cookie, void *xio)
{
	struct mpath_io *io = xio;

	return &io->mi_xs;
}

static void
mpath_mp_replace(struct mpath_io *io, struct mpath_path *path,
    struct scsi_xfer *child)
{
	struct mpath_path *oldpath = io->mi_path;
	struct scsi_xfer *oldchild = io->mi_child;

	io->mi_path = path;
	io->mi_child = child;
	if (oldchild != NULL)
		scsi_xs_put(oldchild);
	if (oldpath != NULL)
		mpath_path_leave(oldpath);
}

/*
 * A waiting command retains its descriptor but releases the child transfer and
 * path reference so detach can finish. The search for a path to wake the
 * command runs under d_mtx without allocating another child. A reference keeps
 * p_xsh valid while queueing it after unlocking.
 */
static void
mpath_mp_park(struct scsi_xfer *xs)
{
	struct mpath_softc *sc = xs->sc_link->bus->sb_adapter_softc;
	struct mpath_dev *d = sc->sc_devs[xs->sc_link->target];
	struct mpath_io *io = xs->io;
	struct mpath_path *p = NULL;
	int dying;

	KASSERT(!ISSET(xs->flags, SCSI_POLL));

	mpath_io_child_put(io);
	mtx_enter(&d->d_mtx);
	dying = ISSET(xs->sc_link->state, SDEV_S_DYING);
	if (!dying) {
		SIMPLEQ_INSERT_TAIL(&d->d_xfers, xs, xfer_list);
		p = mpath_mp_next(d);
		if (p != NULL) {
			KASSERT(p->p_leases != UINT_MAX);
			p->p_leases++;
		}
	}
	mtx_leave(&d->d_mtx);
	if (dying) {
		mpath_xs_stuffup(xs);
		return;
	}
	if (p != NULL) {
		scsi_xsh_add(&p->p_xsh);
		mpath_path_leave(p);
	}
}

static void
mpath_mp_start(struct scsi_xfer *xs)
{
	struct mpath_io *io = xs->io;
	struct mpath_softc *sc = xs->sc_link->bus->sb_adapter_softc;
	struct mpath_dev *d = sc->sc_devs[xs->sc_link->target];
	struct mpath_path *p = io->mi_path;
	struct scsi_xfer *child = io->mi_child;
	int live, flags = SCSI_NOSLEEP;

	if (cold && (xs->flags & SCSI_AUTOCONF) == SCSI_AUTOCONF)
		flags = SCSI_AUTOCONF;
	KASSERT(ISSET(d->d_ops->op_flags, MPATH_OPS_MP_SYMMETRIC));
	mtx_enter(&d->d_mtx);
	live = p != NULL && !ISSET(xs->sc_link->state, SDEV_S_DYING) &&
	    mpath_mp_leaf(p);
	mtx_leave(&d->d_mtx);
	if (!live && !ISSET(xs->sc_link->state, SDEV_S_DYING) &&
	    mpath_mp_reserve(d, p, flags, &p, &child) == 0) {
		/* A vanished path permits one retry on another path. */
		mpath_mp_replace(io, p, child);
		mtx_enter(&d->d_mtx);
		live = mpath_mp_leaf(p);
		mtx_leave(&d->d_mtx);
	}
	if (!live) {
		if (!ISSET(xs->sc_link->state, SDEV_S_DYING) &&
		    !ISSET(xs->flags, SCSI_POLL)) {
			mpath_mp_park(xs);
			return;
		}
		mpath_xs_stuffup(xs);
		return;
	}
	KASSERT(child != NULL);
	memcpy(&child->cmd, &xs->cmd, xs->cmdlen);
	child->cmdlen = xs->cmdlen;
	child->data = xs->data;
	child->datalen = xs->datalen;
	child->retries = xs->retries;
	child->timeout = xs->timeout;
	child->bp = xs->bp;
	child->flags = xs->flags;

	/*
	 * Completion-only and polled callers run callbacks under the kernel
	 * lock.
	 */
	if (!ISSET(child->flags, SCSI_MPSAFE_SUBMIT))
		CLR(child->flags, SCSI_MPSAFE_DONE);
#ifdef UPC
	child->data_pages = xs->data_pages;
	child->data_offset = xs->data_offset;
	child->data_npages = xs->data_npages;
#endif
	child->cookie = xs;
	child->done = mpath_mp_done;
	scsi_xs_exec(child);

	/* Inline completion may return both descriptors to their pools. */
}

static void
mpath_mp_done(struct scsi_xfer *child)
{
	struct scsi_xfer *xs = child->cookie;
	struct mpath_io *io = xs->io;
	struct mpath_dev *d = io->mi_path->p_dev;
	struct mpath_path *path;
	struct scsi_xfer *next;
	int sense, live, flags = SCSI_NOSLEEP;

	if (cold && (xs->flags & SCSI_AUTOCONF) == SCSI_AUTOCONF)
		flags = SCSI_AUTOCONF;

	if ((child->error == XS_SELTIMEOUT || child->error == XS_RESET) &&
	    !ISSET(xs->sc_link->state, SDEV_S_DYING) &&
	    !ISSET(xs->flags, SCSI_POLL)) {
		mtx_enter(&d->d_mtx);
		live = mpath_mp_leaf(io->mi_path);
		mtx_leave(&d->d_mtx);
		if (!live) {
			mpath_mp_park(xs);
			return;
		}
	}
	if ((child->error == XS_SELTIMEOUT || child->error == XS_RESET) &&
	    io->mi_retries != 0 && xs->retries > 0 &&
	    !ISSET(xs->sc_link->state, SDEV_S_DYING)) {
		io->mi_retries--;
		xs->retries--;
		if (mpath_mp_reserve(d, io->mi_path, flags, &path, &next) == 0) {
			/*
			 * release the old child before submitting its
			 * replacement
			 */
			mpath_mp_replace(io, path, next);
			mpath_mp_start(xs);
			return;
		}
		mtx_enter(&d->d_mtx);
		live = mpath_mp_leaf(io->mi_path);
		mtx_leave(&d->d_mtx);
		if (live) {
			/*
			 * The retry reuses the current credit. If resources are
			 * scarce, the original hardware error is returned.
			 */
			mpath_mp_start(xs);
			return;
		}
		if (!ISSET(xs->flags, SCSI_POLL)) {
			mpath_mp_park(xs);
			return;
		}
	}
	if (child->error == XS_SENSE) {
		/* MP commands use the same classification for path errors. */
		sense = d->d_ops->op_checksense(child);
		KASSERT(sense == MPATH_SENSE_DECLINED);
		(void)sense;
	}
	xs->error = child->error;
	xs->status = child->status;
	xs->resid = child->resid;
	memcpy(&xs->sense, &child->sense, sizeof(xs->sense));
	scsi_done(xs);

	/*
	 * Neither the child nor the path can be used after completion drops
	 * their references.
	 */
}
#endif /* SCSI_IOPOOL_ACYCLIC */

/*
 * Deactivate blocks new requests. Detach waits after the parent can cancel
 * commands.
 */
void
mpath_path_join(struct mpath_path *p)
{
	struct mpath_dev *d = p->p_dev;

	KERNEL_ASSERT_LOCKED();

	if (d == NULL)
		return;
#ifdef SCSI_IOPOOL_ACYCLIC
	scsi_xsh_shutdown(&p->p_xsh);
#endif
	mtx_enter(&d->d_mtx);
	KASSERT(p->p_closed);
	p->p_waiters++;
	while (p->p_leases != 0)
		msleep_nsec(&p->p_leases, &d->d_mtx, PRIBIO, "mppath", INFSLP);
	p->p_waiters--;
	mtx_leave(&d->d_mtx);
}
