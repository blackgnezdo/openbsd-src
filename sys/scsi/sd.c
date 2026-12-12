/*	$OpenBSD: sd.c,v 1.343 2026/06/24 17:03:06 krw Exp $	*/
/*	$NetBSD: sd.c,v 1.111 1997/04/02 02:29:41 mycroft Exp $	*/

/*-
 * Copyright (c) 1998, 2003, 2004 The NetBSD Foundation, Inc.
 * All rights reserved.
 *
 * This code is derived from software contributed to The NetBSD Foundation
 * by Charles M. Hannum.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE NETBSD FOUNDATION, INC. AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 * TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE FOUNDATION OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * Originally written by Julian Elischer (julian@dialix.oz.au)
 * for TRW Financial Systems for use under the MACH(2.5) operating system.
 *
 * TRW Financial Systems, in accordance with their agreement with Carnegie
 * Mellon University, makes this software available to CMU to distribute
 * or use in any manner that they see fit as long as this message is kept with
 * the software. For this reason TFS also grants any other persons or
 * organisations permission to use or modify this software.
 *
 * TFS supplies this software to be publicly redistributed
 * on the understanding that TFS is not responsible for the correct
 * functioning of this software in any circumstances.
 *
 * Ported to run under 386BSD by Julian Elischer (julian@dialix.oz.au) Sept 1992
 */

#include <sys/stdint.h>
#include <sys/param.h>
#include <sys/atomic.h>
#include <sys/mpstorage.h>
#include <sys/systm.h>
#include <sys/timeout.h>
#include <sys/fcntl.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/mtio.h>
#include <sys/mutex.h>
#include <sys/buf.h>
#include <sys/uio.h>
#include <sys/malloc.h>
#include <sys/pool.h>
#include <sys/errno.h>
#include <sys/device.h>
#include <sys/disklabel.h>
#include <sys/disk.h>
#include <sys/conf.h>
#include <sys/scsiio.h>
#include <sys/dkio.h>
#include <sys/reboot.h>

#include <scsi/scsi_all.h>
#include <scsi/scsi_debug.h>
#include <scsi/scsi_disk.h>
#include <scsi/scsiconf.h>
#include <scsi/sdvar.h>

static u_int16_t sd_link_flags(struct scsi_link *);

#include <sys/vnode.h>
#include <sys/specdev.h>
#include <scsi/sd_provider.h>

void	sdminphys(struct buf *);

static const struct bio_provider_ops sd_bio_provider_ops;
static struct bio_provider *sd_bio_get(struct vnode *);
static int sd_bio_iopending(struct vnode *);
#ifdef UPC
static u_int sd_bio_caps(struct vnode *);
static u_int sd_bio_openings(struct vnode *);
static int sd_bio_throttle(struct vnode *);
#endif
#if defined(SD_MP_ENABLED) && !defined(SCSIDEBUG)
#define SD_BIO_ENABLED 1
#else
#define SD_BIO_ENABLED 0
#endif
const struct bio_device_ops sd_bio_ops = {
	.bdo_iopending = sd_bio_iopending,
	.bdo_get = SD_BIO_ENABLED ? sd_bio_get : NULL,
#ifdef UPC
	.bdo_openings = sd_bio_openings,
	.bdo_minphys = sdminphys,
	.bdo_caps = sd_bio_caps,
	.bdo_flags = BIO_DEVICE_PAGEIO,
	.bdo_throttle = sd_bio_throttle,
#endif
};

/* flags is an int. Every RMW must preserve the unlocked DIRTY writer. */
#define SD_FLAGS(sc) (u_int)READ_ONCE((sc)->flags)
#define SD_SETFLAGS(sc, bits) atomic_setbits_int((u_int *)&(sc)->flags, bits)
#define SD_CLRFLAGS(sc, bits) atomic_clearbits_int((u_int *)&(sc)->flags, bits)

#ifdef UPC
#include <uvm/uvm_pc.h>
#include "vscsi.h"
#include "softraid.h"
#include "mpath.h"
#if NVSCSI > 0
void	vscsi_cmd(struct scsi_xfer *);
#endif
#if NSOFTRAID > 0
void	sr_scsi_cmd(struct scsi_xfer *);
int	sr_chunks_can_throttle(struct scsi_link *,
	    int (*)(dev_t, void *), void *, unsigned int *);
#endif
#if NMPATH > 0
void	mpath_cmd(struct scsi_xfer *);
#endif
#endif

int	sdmatch(struct device *, void *, void *);
void	sdattach(struct device *, struct device *, void *);
int	sdactivate(struct device *, int);
int	sddetach(struct device *, int);

int	sdgetdisklabel(dev_t, struct sd_softc *, struct disklabel *, int);
void	sdstart(struct scsi_xfer *);
int	sd_interpret_sense(struct scsi_xfer *);
int	sd_read_cap_10(struct sd_softc *, int);
int	sd_read_cap_16(struct sd_softc *, int);
int	sd_read_cap(struct sd_softc *, int);
int	sd_thin_pages(struct sd_softc *, int);
int	sd_vpd_block_limits(struct sd_softc *, int);
int	sd_vpd_thin(struct sd_softc *, int);
int	sd_thin_params(struct sd_softc *, int);
int	sd_get_parms(struct sd_softc *, int);
int	sd_flush(struct sd_softc *, int);
static int sd_flush_cache(struct sd_softc *, int, int);

void	viscpy(u_char *, u_char *, int);

int	sd_ioctl_inquiry(struct sd_softc *, struct dk_inquiry *);
int	sd_ioctl_cache(struct sd_softc *, long, struct dk_cache *);

int	sd_cmd_rw6(struct scsi_generic *, int, u_int64_t, u_int32_t);
int	sd_cmd_rw10(struct scsi_generic *, int, u_int64_t, u_int32_t);
int	sd_cmd_rw12(struct scsi_generic *, int, u_int64_t, u_int32_t);
int	sd_cmd_rw16(struct scsi_generic *, int, u_int64_t, u_int32_t);
static int sd_cmdlen(struct sd_softc *, u_int64_t, u_int32_t);

void	sd_buf_done(struct scsi_xfer *);
static void	sd_buf_done_locked(struct scsi_xfer *);
static void	sd_submit(struct sd_softc *, struct scsi_xfer *);
static int	sd_buf_mpsafe_done(struct buf *);
static void	sd_sync_error(void *);

const struct cfattach sd_ca = {
	sizeof(struct sd_softc), sdmatch, sdattach,
	sddetach, sdactivate
};

struct cfdriver sd_cd = {
	NULL, "sd", DV_DISK, CD_COCOVM
};

const struct scsi_inquiry_pattern sd_patterns[] = {
	{T_DIRECT, T_FIXED,
	 "",         "",                 ""},
	{T_DIRECT, T_REMOV,
	 "",         "",                 ""},
	{T_RDIRECT, T_FIXED,
	 "",         "",                 ""},
	{T_RDIRECT, T_REMOV,
	 "",         "",                 ""},
	{T_OPTICAL, T_FIXED,
	 "",         "",                 ""},
	{T_OPTICAL, T_REMOV,
	 "",         "",                 ""},
};

#define sdlookup(unit) (struct sd_softc *)disk_lookup(&sd_cd, (unit))

#ifdef UPC
/*
 * Each walk keeps its ancestor stack and remaining visit count on the caller's
 * stack. The depth and visit limits bound recursion and time under the kernel
 * lock. Comparing disk units catches cycles through different partitions of the
 * same disk. A unit can appear in separate branches.
 */
struct sd_backing_walk {
	unsigned int suw_unit[8];
	unsigned int suw_depth;
	unsigned int suw_left;
};

static int sd_backing_can_throttle(dev_t, void *);

/* Comparing command callbacks also recognizes copies of an adapter switch. */
static int
sd_adapter_can_throttle(struct scsi_link *link, struct sd_backing_walk *walk)
{
	struct scsibus_softc *bus = link->bus;

	if (bus == NULL || bus->sb_adapter == NULL ||
	    bus->sb_adapter->scsi_cmd == NULL)
		return 0;
#if NVSCSI > 0
	if (bus->sb_adapter->scsi_cmd == vscsi_cmd)
		return 0;
#endif
#if NSOFTRAID > 0
	if (bus->sb_adapter->scsi_cmd == sr_scsi_cmd)
		return sr_chunks_can_throttle(link,
		    sd_backing_can_throttle, walk, &walk->suw_left);
#else
	(void)walk;
#endif
#if NMPATH > 0
	if (bus->sb_adapter->scsi_cmd == mpath_cmd)
		return ISSET(link->pool->flags, SCSI_IOPOOL_ACYCLIC) != 0;
#endif
	return 1;
}

/*
 * The kernel lock protects this non-sleeping walk. Each sd reference spans the
 * recursive walk of its children and is released on return. A non-sd device or
 * an opaque stack can depend on the writer and is ineligible for throttling.
 */
static int
sd_backing_can_throttle(dev_t dev, void *arg)
{
	struct sd_backing_walk *walk = arg;
	struct sd_softc *sc;
	struct bdevsw *bsw;
	unsigned int i, unit = DISKUNIT(dev);
	int eligible;

	KERNEL_ASSERT_LOCKED();

	if (dev == NODEV || (u_int)major(dev) >= nblkdev ||
	    walk->suw_depth == nitems(walk->suw_unit) ||
	    walk->suw_left == 0)
		return 0;
	bsw = bdevsw_lookup(dev);
	if (bsw == NULL || bsw->d_strategy != sdstrategy)
		return 0;
	for (i = 0; i < walk->suw_depth; i++)
		if (walk->suw_unit[i] == unit)
			return 0;
	walk->suw_left--;
	sc = sdlookup(unit);
	if (sc == NULL)
		return 0;
	walk->suw_unit[walk->suw_depth++] = unit;
	eligible = !ISSET(SD_FLAGS(sc), SDF_DYING) && sc->sc_link != NULL &&
	    sd_adapter_can_throttle(sc->sc_link, walk);
	walk->suw_depth--;
	device_unref(&sc->sc_dev);
	return eligible;
}

/*
 * The device reference and kernel lock keep the link and lane array valid while
 * their openings are counted.
 */
static u_int
sd_bio_openings(struct vnode *vp)
{
	struct sd_softc *sc;
	struct scsi_link *link;
	struct bdevsw *bsw;
	u_int n = 0, i;

	KERNEL_ASSERT_LOCKED();

	bsw = bdevsw_lookup(vp->v_rdev);
	if (bsw == NULL || bsw->d_strategy != sdstrategy)
		return 0;
	sc = sdlookup(DISKUNIT(vp->v_rdev));
	if (sc == NULL)
		return 0;
	link = sc->sc_link;
	if (!ISSET(SD_FLAGS(sc), SDF_DYING) && link != NULL &&
	    link->pool != NULL) {
		if (sc->sc_lanes_ready && ISSET(link->pool->flags,
		    SCSI_IOPOOL_LEAF | SCSI_IOPOOL_ACYCLIC)) {
			for (i = 0; i < link->io_nlanes; i++)
				n += MIN(link->io_lanes[i].openings, 65535U);
		} else if (ISSET(link->pool->flags,
		    SCSI_IOPOOL_LEAF | SCSI_IOPOOL_WB_OPENINGS))
			n = BIO_WB_SHARED | READ_ONCE(link->openings);
	}
	device_unref(&sc->sc_dev);
	return n;
}

/*
 * The kernel lock protects the device lookup and capability check. Shared
 * page-transfer reserves require an explicit SCSI_IOPOOL_LEAF capability. The
 * execution class and DMA capabilities alone cannot rule out completion that
 * needs filesystem or user I/O. Opaque or reconfigurable devices cannot inherit
 * a child's leaf capability.
 */
static u_int
sd_bio_caps(struct vnode *vp)
{
	struct sd_softc *sc;
	struct scsi_link *link;
	const struct scsi_adapter *adapter;
	struct bdevsw *bsw;
	dev_t dev = vp->v_rdev;
	u_int caps = 0;

	KERNEL_ASSERT_LOCKED();

	if (dev == NODEV || (u_int)major(dev) >= nblkdev)
		return 0;
	bsw = bdevsw_lookup(dev);
	if (bsw == NULL || bsw->d_strategy != sdstrategy)
		return 0;
	sc = sdlookup(DISKUNIT(dev));
	if (sc == NULL)
		return 0;
	link = sc->sc_link;
	if (ISSET(SD_FLAGS(sc), SDF_DYING) || link == NULL ||
	    link->pool == NULL || link->bus == NULL ||
	    link->bus->sb_adapter == NULL)
		goto out;
	if (ISSET(link->pool->flags, SCSI_IOPOOL_UNMAPPED))
		caps |= BIO_CAP_UNMAPPED;
	adapter = link->bus->sb_adapter;
	if (adapter->scsi_cmd == NULL)
		goto out;
	if (ISSET(link->pool->flags, SCSI_IOPOOL_LEAF))
		caps |= BIO_CAP_DIRECT;
	if (ISSET(link->pool->flags, SCSI_IOPOOL_ACYCLIC))
		caps |= BIO_CAP_ACYCLIC;
out:
	device_unref(&sc->sc_dev);
	return caps;
}

/* Each wait for dirty pages checks the current backing devices. */
static int
sd_bio_throttle(struct vnode *vp)
{
	struct sd_backing_walk walk = { .suw_left = 256 };

	return sd_backing_can_throttle(vp->v_rdev, &walk);
}

#endif /* UPC: provider classification */

/*
 * Locks used to protect struct members in struct sd_lane:
 *	l	atomic on LP64, sl_bufq.bufq_mtx on ILP32
 *	m	sl_xsh.ioh.pool->mtx
 */
struct sd_lane {
	struct bufq sl_bufq;
	struct scsi_xshandler sl_xsh;
	/* Counts attempts to submit a transfer. */
	uint64_t sl_dispatched;	/* [l] */
	uint64_t sl_requeued;	/* [m] retries that keep their opening */
};

/*
 * Queue credits end at device completion. Provider references can outlive
 * those credits while filesystem completion waits and do not count here.
 */
static int
sd_bio_iopending(struct vnode *vp)
{
	struct sd_softc *sc;
	u_int i;
	int pending;

	KERNEL_ASSERT_LOCKED();

	sc = sdlookup(DISKUNIT(vp->v_rdev));
	if (sc == NULL)
		return 0;
	pending = bufq_iopending(&sc->sc_bufq);
	pending |= scsi_link_iopending(sc->sc_link);
	if (sc->sc_lanes_ready) {
		for (i = 0; i < sc->sc_link->io_nlanes; i++)
			pending |= bufq_iopending(&sc->sc_lanes[i].sl_bufq);
	}
	device_unref(&sc->sc_dev);
	return pending;
}

static void sd_lanes_init(struct sd_softc *);
static void sd_lanes_barrier(struct sd_softc *);
static void sd_lanes_destroy(struct sd_softc *);
static int sd_lane_kick_hold(void *);
static void sd_lane_kick_run(void *);

#define SD_PROVIDER_MPSAFE		0x01
#define SD_PROVIDER_UNMAPPED		0x02
#define SD_PROVIDER_NOVOLATILECACHE	0x04

/*
 * An MP-safe transfer handler permits unlocked I/O. Without UPC, the pool must
 * also support mapped buffer I/O.
 */
static u_int
sd_provider_capabilities(struct sd_softc *sc)
{
	u_int caps = 0;

#if defined(SD_MP_ENABLED) && !defined(SCSIDEBUG)
#ifndef UPC
	if (!ISSET(sc->sc_link->pool->flags, SCSI_IOPOOL_MAPPED_BIO))
		return (0);
#endif
	if (scsi_xsh_mpsafe(&sc->sc_xsh)) {
		caps = SD_PROVIDER_MPSAFE;
		if (ISSET(sc->sc_link->pool->flags, SCSI_IOPOOL_UNMAPPED))
			caps |= SD_PROVIDER_UNMAPPED;
		if (ISSET(sc->sc_link->pool->flags, SCSI_IOPOOL_NOVOLATILECACHE))
			caps |= SD_PROVIDER_NOVOLATILECACHE;
	}
#else
	(void)sc;
#endif
	return caps;
}

/*
 * Locks used to protect struct members in struct sd_sync_waiter:
 *	s	sp_sync_mtx of the provider being flushed
 */
struct sd_sync_waiter {
	TAILQ_ENTRY(sd_sync_waiter) sw_entry;	/* [s] */
	int sw_done;				/* [s] */
	int sw_error;				/* [s] */
};
TAILQ_HEAD(sd_sync_queue, sd_sync_waiter);

/*
 * An FFS mount retains a device reference and the geometry used by its
 * requests. The disk lock serializes geometry changes with creation of these
 * contexts. A label change or queue teardown blocks new requests and waits for
 * outstanding requests. The blocker spans the drain. DYING makes closure
 * permanent. A request using the retained geometry needs neither a disklabel
 * lookup nor another device reference.
 */
/*
 * Locks used to protect struct members in struct sd_provider:
 *	I	immutable after initialization
 *	a	atomic access
 *	p	sp_sc->sc_provider_mtx
 *	s	sp_sync_mtx
 */
struct sd_provider {
	struct bio_provider sp_bio;		/* [I] buffer-cache provider */
	LIST_ENTRY(sd_provider) sp_entry;	/* [p] */
	struct sd_softc *sp_sc;			/* [I] */
	u_int64_t sp_offset;			/* [I] */
	u_int64_t sp_size;			/* [I] */
	u_int sp_secsize;			/* [I] */
	u_int sp_cmdlen;			/* [I] */
	/* [I] adapter capabilities fixed for this context */
	u_int sp_caps;
	/* [a] closed bit and active request count */
	u_int sp_state;
	struct mutex sp_sync_mtx;
	struct sd_sync_queue sp_sync_waiters;	/* [s] */
	/* [s] flush in progress for detached waiters */
	int sp_sync_active;
};
#define SD_PROVIDER_CLOSED	(1U << 31)
#define SD_PROVIDER_ACTIVE	(SD_PROVIDER_CLOSED - 1)
/*
 * The disk lock serializes geometry changes. sc_provider_mtx protects the
 * provider list, drain blockers and sleep setup. Drop it before callbacks,
 * queue drains or sleeping. The blocker remains set until the drain finishes.
 */
static void
sd_provider_init(struct sd_softc *sc)
{

	mtx_init(&sc->sc_provider_mtx, IPL_BIO);
	LIST_INIT(&sc->sc_providers);
	sc->sc_provider_blockers = 0;
	sc->sc_provider_waiters = 0;
}

static void
sd_provider_close(struct sd_softc *sc)
{
	struct sd_provider *provider;

	KERNEL_ASSERT_LOCKED();

	mtx_enter(&sc->sc_provider_mtx);
	KASSERT(sc->sc_provider_blockers != UINT_MAX);
	sc->sc_provider_blockers++;
	LIST_FOREACH(provider, &sc->sc_providers, sp_entry)
		atomic_setbits_int(&provider->sp_state, SD_PROVIDER_CLOSED);
	mtx_leave(&sc->sc_provider_mtx);
}

static void
sd_provider_join(struct sd_softc *sc)
{
	struct sd_provider *provider;

	KERNEL_ASSERT_LOCKED();

	mtx_enter(&sc->sc_provider_mtx);
	KASSERT(sc->sc_provider_blockers != 0);
	for (;;) {
		LIST_FOREACH(provider, &sc->sc_providers, sp_entry)
			if (READ_ONCE(provider->sp_state) &
			    SD_PROVIDER_ACTIVE)
				break;
		if (provider == NULL)
			break;
		sc->sc_provider_waiters++;
		msleep_nsec(sc, &sc->sc_provider_mtx, PRIBIO, "sddrain", INFSLP);
		sc->sc_provider_waiters--;
	}

	/* Observe completion before accessing the request's results. */
	membar_sync();
	sc->sc_provider_blockers--;
	mtx_leave(&sc->sc_provider_mtx);
}

static void
sd_provider_invalidate(struct sd_softc *sc)
{

	sd_provider_close(sc);
	sd_provider_join(sc);
}

static void
sd_provider_revoke(struct sd_softc *sc)
{
	struct sd_provider *provider;

	KERNEL_ASSERT_LOCKED();
	KASSERT(ISSET(SD_FLAGS(sc), SDF_DYING));

	/* DYING prevents new contexts immediately, without waiting. */
	mtx_enter(&sc->sc_provider_mtx);
	LIST_FOREACH(provider, &sc->sc_providers, sp_entry)
		atomic_setbits_int(&provider->sp_state, SD_PROVIDER_CLOSED);
	mtx_leave(&sc->sc_provider_mtx);
}

/*
 * Deactivation can run in interrupt context or before the adapter cancels
 * commands. It prevents new I/O and removes queued handlers. Detach waits for
 * outstanding requests, queue insertions and provider references.
 */
static void
sd_deactivate(struct sd_softc *sc)
{
	u_int i;

	KERNEL_ASSERT_LOCKED();

	if (ISSET(SD_FLAGS(sc), SDF_DYING))
		return;
	SD_SETFLAGS(sc, SDF_DYING);
	bufq_admission_close(&sc->sc_wb);
	sd_provider_revoke(sc);

	/* Closing the parent here prevents new requests during detach. */
	mtx_enter(&sc->sc_link->pool->mtx);
	atomic_setbits_int(&sc->sc_link->state, SDEV_S_DYING);
	mtx_leave(&sc->sc_link->pool->mtx);
	scsi_link_lanes_close(sc->sc_link);

	/* Producers stop before queued handlers are removed. */
	bufq_close(&sc->sc_bufq);
	for (i = 0; i < sc->sc_link->io_nlanes; i++)
		bufq_close(&sc->sc_lanes[i].sl_bufq);
	for (i = 0; i < sc->sc_link->io_nlanes; i++)
		scsi_xsh_close(&sc->sc_lanes[i].sl_xsh);
	scsi_xsh_close(&sc->sc_xsh);
}

/*
 * Detach can sleep here after the parent has had a chance to cancel requests.
 */
static void
sd_shutdown(struct sd_softc *sc)
{
	u_int i;

	KERNEL_ASSERT_LOCKED();

	sd_deactivate(sc);

	/* Balance each drain blocker even when drains overlap. */
	sd_provider_close(sc);
	for (i = 0; i < sc->sc_link->io_nlanes; i++)
		scsi_xsh_shutdown(&sc->sc_lanes[i].sl_xsh);
	scsi_xsh_shutdown(&sc->sc_xsh);

	/* In-flight queue insertions can hold device references. */
	bufq_shutdown(&sc->sc_bufq);
	for (i = 0; i < sc->sc_link->io_nlanes; i++)
		bufq_shutdown(&sc->sc_lanes[i].sl_bufq);

	/*
	 * A required flush can hold a provider reference while scsi_xs_get()
	 * waits for an opening. A dying link cannot dispatch to wake that
	 * waiter. Cancelling it allows the reference drain to finish. The
	 * parent may shut down the empty link again.
	 */
	scsi_link_shutdown(sc->sc_link);

	/*
	 * Producers must stop before outstanding filesystem requests can drain.
	 */
	sd_provider_join(sc);
}

static struct bio_provider *
sd_bio_get(struct vnode *vp)
{
	struct sd_provider *provider = sd_provider_get(vp);

	return (provider == NULL ? NULL : &provider->sp_bio);
}

static int
sd_bio_enter(void *cookie, struct buf *bp)
{
	return (sd_provider_enter(cookie, bp));
}

static void
sd_bio_leave(void *cookie)
{
	sd_provider_leave(cookie);
}

static void
sd_bio_release(void *cookie)
{
	sd_provider_put(cookie);
}

static int
sd_bio_ready(void *cookie)
{
	return (sd_provider_ready(cookie));
}

static int
sd_bio_sync(void *cookie)
{
	return (sd_provider_sync(cookie));
}

static const struct bio_provider_ops sd_bio_provider_ops = {
	.bpo_enter = sd_bio_enter,
	.bpo_leave = sd_bio_leave,
	.bpo_submit = sdstrategy,
	.bpo_release = sd_bio_release,
	.bpo_ready = sd_bio_ready,
	.bpo_sync = sd_bio_sync
};

struct sd_provider *
sd_provider_get(struct vnode *vp)
{
	struct sd_provider *provider;
	struct sd_softc *sc;
	struct disklabel *lp;
	struct partition *part;
	struct bdevsw *bsw;
	struct specinfo *spec;
	u_int caps, v_id;
	dev_t dev;

	KERNEL_ASSERT_LOCKED();

	if (vp == NULL || vp->v_type != VBLK || vp->v_specinfo == NULL ||
	    vp->v_op == NULL || vp->v_op->vop_strategy != spec_strategy)
		return NULL;
	spec = vp->v_specinfo;
	v_id = vp->v_id;
	dev = vp->v_rdev;
	bsw = bdevsw_lookup(dev);
	if (bsw == NULL || bsw->d_strategy != sdstrategy)
		return NULL;
	sc = sdlookup(DISKUNIT(dev));
	if (sc == NULL)
		return NULL;

	/* A reference alone does not serialize geometry or queue teardown. */
	if (disk_lock(&sc->sc_dk) != 0) {
		device_unref(&sc->sc_dev);
		return NULL;
	}

	/*
	 * disk_lock() can sleep. The vnode must still name the same block
	 * device and use the same strategy routine after the lock is acquired.
	 */
	if (vp->v_type != VBLK || vp->v_id != v_id || vp->v_specinfo != spec ||
	    vp->v_rdev != dev || vp->v_op == NULL ||
	    vp->v_op->vop_strategy != spec_strategy)
		goto out;

	/* A device reference does not keep its link/pool alive after DYING. */
	if (ISSET(SD_FLAGS(sc), SDF_DYING))
		goto out;
	caps = sd_provider_capabilities(sc);
	if (!ISSET(caps, SD_PROVIDER_MPSAFE) ||
	    (sc->sc_link->flags & (SDEV_MEDIA_LOADED | SDEV_REMOVABLE |
	    SDEV_ATAPI | SDEV_UMASS)) != SDEV_MEDIA_LOADED)
		goto out;
	lp = sc->sc_dk.dk_label;
	part = &lp->d_partitions[DISKPART(dev)];
	if (lp->d_secpercyl == 0 || lp->d_secsize < DEV_BSIZE ||
	    lp->d_secsize > PAGE_SIZE || (lp->d_secsize & (lp->d_secsize - 1)) ||
	    DL_GETPSIZE(part) == 0 ||
	    DL_GETPOFFSET(part) > UINT64_MAX - DL_GETPSIZE(part))
		goto out;

	/*
	 * On a nonblocking failure, drop all references and use the locked
	 * path.
	 */
	provider = malloc(sizeof(*provider), M_DEVBUF, M_NOWAIT | M_ZERO);
	if (provider == NULL)
		goto out;
	provider->sp_bio.bp_ops = &sd_bio_provider_ops;
	provider->sp_bio.bp_cookie = provider;
	provider->sp_bio.bp_devvp = vp;
	provider->sp_bio.bp_dev = dev;
	provider->sp_bio.bp_id = vp->v_id;
	provider->sp_bio.bp_caps =
	    ISSET(sc->sc_link->pool->flags, SCSI_IOPOOL_LEAF) ?
	    BIO_CAP_DIRECT :
	    ISSET(sc->sc_link->pool->flags, SCSI_IOPOOL_ACYCLIC) ?
	    BIO_CAP_ACYCLIC : 0;
#ifdef UPC
	provider->sp_bio.bp_caps |= BIO_CAP_PAGEIO;
#endif
	if (ISSET(caps, SD_PROVIDER_UNMAPPED))
		provider->sp_bio.bp_caps |= BIO_CAP_UNMAPPED;
	provider->sp_sc = sc;
	provider->sp_offset = DL_GETPOFFSET(part);
	provider->sp_size = DL_GETPSIZE(part);
	provider->sp_secsize = lp->d_secsize;

	/* Bounded requests cannot exceed a 10-byte CDB's transfer count. */
	provider->sp_cmdlen = sd_cmdlen(sc,
	    provider->sp_offset + provider->sp_size - 1, MAXPHYS / DEV_BSIZE);
	provider->sp_caps = caps;
	mtx_init(&provider->sp_sync_mtx, IPL_BIO);
	TAILQ_INIT(&provider->sp_sync_waiters);
	mtx_enter(&sc->sc_provider_mtx);
	if (sc->sc_provider_blockers != 0) {
		mtx_leave(&sc->sc_provider_mtx);
		free(provider, M_DEVBUF, sizeof(*provider));
		goto out;
	}
	LIST_INSERT_HEAD(&sc->sc_providers, provider, sp_entry);
	mtx_leave(&sc->sc_provider_mtx);
	disk_unlock(&sc->sc_dk);
	return provider;
out:
	disk_unlock(&sc->sc_dk);
	device_unref(&sc->sc_dev);
	return NULL;
}

void
sd_provider_put(struct sd_provider *provider)
{
	struct sd_softc *sc = provider->sp_sc;

	KERNEL_ASSERT_LOCKED();

	mtx_enter(&sc->sc_provider_mtx);
	atomic_setbits_int(&provider->sp_state, SD_PROVIDER_CLOSED);
	while (READ_ONCE(provider->sp_state) & SD_PROVIDER_ACTIVE) {
		sc->sc_provider_waiters++;
		msleep_nsec(sc, &sc->sc_provider_mtx, PRIBIO, "sdput", INFSLP);
		sc->sc_provider_waiters--;
	}
	membar_sync();
	LIST_REMOVE(provider, sp_entry);
	mtx_leave(&sc->sc_provider_mtx);
	device_unref(&sc->sc_dev);
	free(provider, M_DEVBUF, sizeof(*provider));
}

int
sd_provider_ready(struct sd_provider *provider)
{
	/*
	 * This check is a hint. Submission tests the closed bit again
	 * atomically.
	 */
	return !(READ_ONCE(provider->sp_state) & SD_PROVIDER_CLOSED);
}

static int
sd_provider_take(struct sd_provider *provider)
{
	u_int state;

	for (;;) {
		state = READ_ONCE(provider->sp_state);
		if (state & SD_PROVIDER_CLOSED)
			return EAGAIN;
		if ((state & SD_PROVIDER_ACTIVE) == SD_PROVIDER_ACTIVE)
			return EAGAIN;
		if (atomic_cas_uint(&provider->sp_state, state, state + 1) == state)
			break;
	}
	membar_enter_after_atomic();
	return 0;
}

int
sd_provider_enter(struct sd_provider *provider, struct buf *bp)
{
	u_int64_t sector, count;
	u_int scale = provider->sp_secsize / DEV_BSIZE;
	int error;

	/* The caller must already hold the context. */
	/* The entire request must fit within the saved geometry. */
	if (bp->b_dev != provider->sp_bio.bp_dev || bp->b_blkno < 0 ||
	    bp->b_bcount <= 0 || bp->b_bcount > MAXPHYS ||
	    bp->b_blkno % scale != 0 ||
	    bp->b_bcount % provider->sp_secsize != 0)
		return EINVAL;
	sector = bp->b_blkno / scale;
	count = bp->b_bcount / provider->sp_secsize;
	if (sector >= provider->sp_size || count > provider->sp_size - sector)
		return EINVAL;
	if ((error = sd_provider_take(provider)) != 0)
		return error;
	bp->b_rawblkno = provider->sp_offset + sector;
	bp->b_rawnblks = count;
	bp->b_rawcmdlen = provider->sp_cmdlen;
	return 0;
}

void
sd_provider_leave(struct sd_provider *provider)
{
	struct sd_softc *sc;
	u_int state;

	/*
	 * The last reference to a closed context is dropped under the drain
	 * mutex. Other reference drops are lockless. Once the count reaches
	 * zero and the mutex is released, put can free the context and drop its
	 * final device reference.
	 */
	membar_exit_before_atomic();
	for (;;) {
		state = READ_ONCE(provider->sp_state);
		KASSERT((state & SD_PROVIDER_ACTIVE) != 0);
		if (state == (SD_PROVIDER_CLOSED | 1))
			break;
		if (atomic_cas_uint(&provider->sp_state, state, state - 1) == state)
			return;
	}
	sc = provider->sp_sc;
	mtx_enter(&sc->sc_provider_mtx);
	KASSERT(READ_ONCE(provider->sp_state) == (SD_PROVIDER_CLOSED | 1));
	membar_producer();
	WRITE_ONCE(provider->sp_state, SD_PROVIDER_CLOSED);
	if (sc->sc_provider_waiters != 0)
		wakeup(sc);
	mtx_leave(&sc->sc_provider_mtx);

	/*
	 * The last reference may have been the only thing keeping both the
	 * context and the device valid.
	 */
}

/*
 * Each caller finishes its writes before requesting a device flush. One flush
 * covers the waiters already on the queue. Later waiters need another flush
 * because their writes may have completed after the device processed the first
 * one. Each waiter keeps its result and a provider reference. Teardown waits
 * for those references. Allocation, command submission and waits for other
 * batches run without sp_sync_mtx. Polled and legacy flushes bypass the queue.
 * A required flush ignores SDF_DIRTY and reports unsupported commands.
 */
int
sd_provider_sync(struct sd_provider *provider)
{
	struct sd_softc *sc = provider->sp_sc;
	struct sd_sync_waiter waiter = { 0 }, *member;
	struct sd_sync_queue cohort;
	int error;

	KERNEL_ASSERT_LOCKED();

	if (sd_provider_take(provider) != 0)
		return ENXIO;

	/*
	 * Only a device known to have no volatile write cache can skip this
	 * flush. An unknown capability or a disabled cache still requires the
	 * command. SDF_DIRTY remains available for close, ioctl and shutdown.
	 */
	if (ISSET(provider->sp_caps, SD_PROVIDER_NOVOLATILECACHE)) {
		sd_provider_leave(provider);
		return 0;
	}
	TAILQ_INIT(&cohort);
	mtx_enter(&provider->sp_sync_mtx);
	TAILQ_INSERT_TAIL(&provider->sp_sync_waiters, &waiter, sw_entry);
	while (!waiter.sw_done) {
		if (provider->sp_sync_active) {
			msleep_nsec(provider, &provider->sp_sync_mtx, PRIBIO,
			    "sdsync", INFSLP);
			continue;
		}
		provider->sp_sync_active = 1;
		TAILQ_CONCAT(&cohort, &provider->sp_sync_waiters, sw_entry);
		mtx_leave(&provider->sp_sync_mtx);

		error = sd_flush_cache(sc, 0, 1);

		mtx_enter(&provider->sp_sync_mtx);
		while ((member = TAILQ_FIRST(&cohort)) != NULL) {
			TAILQ_REMOVE(&cohort, member, sw_entry);
			member->sw_error = error;
			member->sw_done = 1;
		}
		provider->sp_sync_active = 0;
		wakeup(provider);
	}
	error = waiter.sw_error;
	mtx_leave(&provider->sp_sync_mtx);
	sd_provider_leave(provider);
	return error;
}

static void
sd_lanes_init(struct sd_softc *sc)
{
	struct scsi_link *link = sc->sc_link;
	struct sd_lane *lane;
	u_int i;

	KERNEL_ASSERT_LOCKED();

	if (scsi_link_lanes_init(link) != 0)
		return;
	lane = mallocarray(link->io_nlanes, sizeof(*lane), M_DEVBUF,
	    (cold ? M_NOWAIT : M_WAITOK) | M_ZERO | M_CANFAIL);
	if (lane == NULL) {
		scsi_link_lanes_free(link);
		return;
	}
	for (i = 0; i < link->io_nlanes; i++) {
		if (bufq_init(&lane[i].sl_bufq, BUFQ_LANE) != 0)
			goto fail;
		bufq_pageio_depth(&lane[i].sl_bufq, link->io_lanes[i].openings);
	}

	/* Make lanes available after constructing all optional queues. */
	for (i = 0; i < link->io_nlanes; i++) {
		bufq_legacy_share(&lane[i].sl_bufq, &sc->sc_bufq);
		link->io_lanes[i].io_cookie = &lane[i];
		scsi_xsh_set_mpsafe(&lane[i].sl_xsh, &link->io_lanes[i], sdstart);
	}
	bufq_legacy_share(&sc->sc_bufq, &sc->sc_bufq);
	sc->sc_lanes = lane;
	if (ISSET(link->pool->flags, SCSI_IOPOOL_MAPPED_BIO)) {
		bufq_admission_init(&sc->sc_wb);
		for (i = 0; i < link->io_nlanes; i++)
			bufq_admission_attach(&lane[i].sl_bufq, &sc->sc_wb,
			    sd_lane_kick_hold, sd_lane_kick_run, &lane[i]);
	}
	sc->sc_lanes_ready = 1;
	return;
fail:
	while (i != 0)
		bufq_destroy(&lane[--i].sl_bufq);
	free(lane, M_DEVBUF, link->io_nlanes * sizeof(*lane));
	scsi_link_lanes_free(link);
}

static void
sd_lanes_barrier(struct sd_softc *sc)
{
	u_int i;

	for (i = 0; i < sc->sc_link->io_nlanes; i++) {
		scsi_xsh_barrier(&sc->sc_lanes[i].sl_xsh);
		bufq_drain(&sc->sc_lanes[i].sl_bufq);
	}
}

static void
sd_lanes_destroy(struct sd_softc *sc)
{
	u_int i;

	/*
	 * scsi_link_shutdown() has drained commands, runners and callbacks.
	 */
	sc->sc_lanes_ready = 0;
	for (i = 0; i < sc->sc_link->io_nlanes; i++) {
		KASSERT(sc->sc_link->io_lanes[i].pending == 0);
		bufq_destroy(&sc->sc_lanes[i].sl_bufq);
		sc->sc_link->io_lanes[i].io_cookie = NULL;
	}
	bufq_admission_destroy(&sc->sc_wb);
	free(sc->sc_lanes, M_DEVBUF,
	    sc->sc_link->io_nlanes * sizeof(*sc->sc_lanes));
	sc->sc_lanes = NULL;
}

static int
sd_lane_kick_hold(void *cookie)
{
	struct sd_lane *lane = cookie;

	return scsi_xsh_enter(&lane->sl_xsh);
}

/*
 * The callback consumes the queue reference and runs without the queue or
 * domain lock.
 */
static void
sd_lane_kick_run(void *cookie)
{
	struct sd_lane *lane = cookie;

	if (bufq_runnable(&lane->sl_bufq))
		(void)scsi_xsh_add(&lane->sl_xsh);
	scsi_xsh_leave(&lane->sl_xsh);
}

int
sdmatch(struct device *parent, void *match, void *aux)
{
	struct scsi_attach_args		*sa = aux;
	struct scsi_inquiry_data	*inq = &sa->sa_sc_link->inqdata;
	int				 priority;

	(void)scsi_inqmatch(inq, sd_patterns, nitems(sd_patterns),
	    sizeof(sd_patterns[0]), &priority);

	return priority;
}

/*
 * The routine called by the low level scsi routine when it discovers
 * a device suitable for this driver.
 */
void
sdattach(struct device *parent, struct device *self, void *aux)
{
	struct dk_cache			 dkc;
	struct sd_softc			*sc = (struct sd_softc *)self;
	struct scsi_attach_args		*sa = aux;
	struct disk_parms		*dp = &sc->params;
	struct scsi_link		*link = sa->sa_sc_link;
	int				 error, sd_autoconf;
	int				 sortby = BUFQ_DEFAULT;

	SC_DEBUG(link, SDEV_DB2, ("sdattach:\n"));

	sd_autoconf = scsi_autoconf | SCSI_SILENT |
	    SCSI_IGNORE_ILLEGAL_REQUEST | SCSI_IGNORE_MEDIA_CHANGE;

	/*
	 * Store information needed to contact our base driver.
	 */
	sc->sc_link = link;
	sd_provider_init(sc);
	link->interpret_sense = sd_interpret_sense;
	link->device_softc = sc;

	if (ISSET(link->flags, SDEV_ATAPI) && ISSET(link->flags,
	    SDEV_REMOVABLE))
		SET(link->quirks, SDEV_NOSYNCCACHE);

	/*
	 * Use the subdriver to request information regarding the drive. We
	 * cannot use interrupts yet, so the request must specify this.
	 */
	printf("\n");

#if defined(SD_MP_ENABLED) && !defined(SCSIDEBUG)
	if ((link->pool->flags & (SCSI_IOPOOL_MPSAFE |
	    SCSI_IOPOOL_MPSAFE_SUBMIT)) ==
	    (SCSI_IOPOOL_MPSAFE | SCSI_IOPOOL_MPSAFE_SUBMIT)
#ifndef UPC
	    && ISSET(link->pool->flags, SCSI_IOPOOL_MAPPED_BIO)
#endif
	    )
		scsi_xsh_set_mpsafe(&sc->sc_xsh, link, sdstart);
	else
#endif
		scsi_xsh_set(&sc->sc_xsh, link, sdstart);

	/* Spin up non-UMASS devices ready or not. */
	if (!ISSET(link->flags, SDEV_UMASS))
		scsi_start(link, SSS_START, sd_autoconf);

	/*
	 * Some devices (e.g. BlackBerry Pearl) won't admit they have
	 * media loaded unless its been locked in.
	 */
	if (ISSET(link->flags, SDEV_REMOVABLE))
		scsi_prevent(link, PR_PREVENT, sd_autoconf);

	/* Check that it is still responding and ok. */
	error = scsi_test_unit_ready(sc->sc_link, TEST_READY_RETRIES * 3,
	    sd_autoconf);
	if (error == 0)
		error = sd_get_parms(sc, sd_autoconf);

	if (ISSET(link->flags, SDEV_REMOVABLE))
		scsi_prevent(link, PR_ALLOW, sd_autoconf);

	if (error == 0) {
		printf("%s: %lluMB, %u bytes/sector, %llu sectors",
		    sc->sc_dev.dv_xname,
		    dp->disksize / (1048576 / dp->secsize), dp->secsize,
		    dp->disksize);
		if (ISSET(SD_FLAGS(sc), SDF_THIN)) {
			sortby = BUFQ_FIFO;
			printf(", thin");
		}
		if (ISSET(link->flags, SDEV_READONLY))
			printf(", readonly");
		printf("\n");
	}

	/*
	 * Initialize disk structures.
	 */
	sc->sc_dk.dk_name = sc->sc_dev.dv_xname;
	bufq_init(&sc->sc_bufq, sortby);
	if (scsi_xsh_mpsafe(&sc->sc_xsh))
		sd_lanes_init(sc);

	/*
	 * Enable write cache by default.
	 */
	memset(&dkc, 0, sizeof(dkc));
	if (sd_ioctl_cache(sc, DIOCGCACHE, &dkc) == 0 && dkc.wrcache == 0) {
		dkc.wrcache = 1;
		sd_ioctl_cache(sc, DIOCSCACHE, &dkc);
	}

	/* Attach disk. */
#if defined(SD_MP_ENABLED)
	if (scsi_xsh_mpsafe(&sc->sc_xsh))
		(void)disk_stats_mpsafe(&sc->sc_dk);
#endif
	disk_attach(&sc->sc_dev, &sc->sc_dk);
}

int
sdactivate(struct device *self, int act)
{
	struct scsi_link		*link;
	struct sd_softc			*sc = (struct sd_softc *)self;

	if (ISSET(SD_FLAGS(sc), SDF_DYING))
		return act == DVACT_DEACTIVATE ? 0 : ENXIO;
	link = sc->sc_link;

	switch (act) {
	case DVACT_SUSPEND:
		/*
		 * We flush the cache, since we our next step before
		 * DVACT_POWERDOWN might be a hibernate operation.
		 */
		if (ISSET(SD_FLAGS(sc), SDF_DIRTY))
			sd_flush(sc, SCSI_AUTOCONF);
		break;
	case DVACT_POWERDOWN:
		/*
		 * Stop the disk.  Stopping the disk should flush the
		 * cache, but we are paranoid so we flush the cache
		 * first.  We're cold at this point, so we poll for
		 * completion.
		 */
		if (ISSET(SD_FLAGS(sc), SDF_DIRTY))
			sd_flush(sc, SCSI_AUTOCONF);
		if (ISSET(boothowto, RB_POWERDOWN))
			scsi_start(link, SSS_STOP,
			    SCSI_IGNORE_ILLEGAL_REQUEST |
			    SCSI_IGNORE_NOT_READY | SCSI_AUTOCONF);
		break;
	case DVACT_RESUME:
		scsi_start(link, SSS_START,
		    SCSI_IGNORE_ILLEGAL_REQUEST | SCSI_AUTOCONF);
		break;
	case DVACT_DEACTIVATE:
		sd_deactivate(sc);
		break;
	}
	return 0;
}

int
sddetach(struct device *self, int flags)
{
	struct sd_softc *sc = (struct sd_softc *)self;

	/* Drain queues and tear down the disk under the kernel lock. */
	KERNEL_LOCK();
	sd_shutdown(sc);

	disk_gone(sdopen, self->dv_unit);

	/*
	 * Cancellation and vnode revocation precede the wait for geometry
	 * changes and last close. New disk-lock callers see DYING. Revoke and
	 * disk_detach callbacks run without the disk lock.
	 */
	disk_lock_nointr(&sc->sc_dk);
	disk_unlock(&sc->sc_dk);

	/* Detach disk. */
	sd_lanes_destroy(sc);
	bufq_destroy(&sc->sc_bufq);
	disk_detach(&sc->sc_dk);
	KERNEL_UNLOCK();

	return 0;
}

/*
 * Open the device. Make sure the partition info is as up-to-date as can be.
 */
int
sdopen(dev_t dev, int flag, int fmt, struct proc *p)
{
	struct scsi_link		*link;
	struct sd_softc			*sc;
	int				 error = 0, part, rawopen, unit;

	unit = DISKUNIT(dev);
	part = DISKPART(dev);

	rawopen = (part == RAW_PART) && (fmt == S_IFCHR);

	sc = sdlookup(unit);
	if (sc == NULL)
		return ENXIO;
	if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
		device_unref(&sc->sc_dev);
		return ENXIO;
	}
	link = sc->sc_link;

	SC_DEBUG(link, SDEV_DB1,
	    ("sdopen: dev=0x%x (unit %d (of %d), partition %d)\n", dev, unit,
	    sd_cd.cd_ndevs, part));

	if (ISSET(flag, FWRITE) && ISSET(link->flags, SDEV_READONLY)) {
		device_unref(&sc->sc_dev);
		return EACCES;
	}
	if ((error = disk_lock(&sc->sc_dk)) != 0) {
		device_unref(&sc->sc_dev);
		return error;
	}
	if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
		error = ENXIO;
		goto die;
	}

	if (sc->sc_dk.dk_openmask != 0) {
		/*
		 * If any partition is open, but the disk has been invalidated,
		 * disallow further opens of non-raw partition.
		 */
		if (!ISSET(link->flags, SDEV_MEDIA_LOADED)) {
			if (rawopen)
				goto out;
			error = EIO;
			goto bad;
		}
	} else {
		/* Spin up non-UMASS devices ready or not. */
		if (!ISSET(link->flags, SDEV_UMASS))
			scsi_start(link, SSS_START, (rawopen ? SCSI_SILENT :
			    0) | SCSI_IGNORE_ILLEGAL_REQUEST |
			    SCSI_IGNORE_MEDIA_CHANGE);

		/*
		 * Use sd_interpret_sense() for sense errors.
		 *
		 * But only after spinning the disk up! Just in case a broken
		 * device returns "Initialization command required." and causes
		 * a loop of scsi_start() calls.
		 */
		if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
			error = ENXIO;
			goto die;
		}
		SET(link->flags, SDEV_OPEN);

		/*
		 * Try to prevent the unloading of a removable device while
		 * it's open. But allow the open to proceed if the device can't
		 * be locked in.
		 */
		if (ISSET(link->flags, SDEV_REMOVABLE)) {
			scsi_prevent(link, PR_PREVENT, SCSI_SILENT |
			    SCSI_IGNORE_ILLEGAL_REQUEST |
			    SCSI_IGNORE_MEDIA_CHANGE);
		}

		/* Check that it is still responding and ok. */
		if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
			error = ENXIO;
			goto die;
		}
		error = scsi_test_unit_ready(link,
		    TEST_READY_RETRIES, SCSI_SILENT |
		    SCSI_IGNORE_ILLEGAL_REQUEST | SCSI_IGNORE_MEDIA_CHANGE);
		if (error) {
			if (rawopen) {
				error = 0;
				goto out;
			} else
				goto bad;
		}

		/* Load the physical device parameters. */
		if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
			error = ENXIO;
			goto die;
		}
		SET(link->flags, SDEV_MEDIA_LOADED);
		if (sd_get_parms(sc, (rawopen ? SCSI_SILENT : 0)) == -1) {
			if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
				error = ENXIO;
				goto die;
			}
			CLR(link->flags, SDEV_MEDIA_LOADED);
			error = ENXIO;
			goto bad;
		}
		SC_DEBUG(link, SDEV_DB3, ("Params loaded\n"));

		/* Load the partition info if not already loaded. */
		error = sdgetdisklabel(dev, sc, sc->sc_dk.dk_label, 0);
		if (error == EIO || error == ENXIO)
			goto bad;
		SC_DEBUG(link, SDEV_DB3, ("Disklabel loaded\n"));
	}

out:
	if ((error = disk_openpart(&sc->sc_dk, part, fmt, 1)) != 0)
		goto bad;

	SC_DEBUG(link, SDEV_DB3, ("open complete\n"));

	/* It's OK to fall through because dk_openmask is now non-zero. */
bad:
	if (sc->sc_dk.dk_openmask == 0) {
		if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
			error = ENXIO;
			goto die;
		}
		if (ISSET(link->flags, SDEV_REMOVABLE))
			scsi_prevent(link, PR_ALLOW, SCSI_SILENT |
			    SCSI_IGNORE_ILLEGAL_REQUEST |
			    SCSI_IGNORE_MEDIA_CHANGE);
		if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
			error = ENXIO;
			goto die;
		}
		CLR(link->flags, SDEV_OPEN | SDEV_MEDIA_LOADED);
	}

die:
	disk_unlock(&sc->sc_dk);
	device_unref(&sc->sc_dev);
	return error;
}

/*
 * Close the device. Only called if we are the last occurrence of an open
 * device.  Convenient now but usually a pain.
 */
int
sdclose(dev_t dev, int flag, int fmt, struct proc *p)
{
	struct scsi_link		*link;
	struct sd_softc			*sc;
	int				 part = DISKPART(dev);
	int				 error = 0;

	sc = sdlookup(DISKUNIT(dev));
	if (sc == NULL)
		return ENXIO;
	if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
		device_unref(&sc->sc_dev);
		return ENXIO;
	}
	link = sc->sc_link;

	disk_lock_nointr(&sc->sc_dk);
	if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
		error = ENXIO;
		goto die;
	}

	disk_closepart(&sc->sc_dk, part, fmt);

	if (sc->sc_dk.dk_openmask == 0)
		sd_provider_invalidate(sc);
	if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
		error = ENXIO;
		goto die;
	}
	if (sc->sc_dk.dk_openmask == 0 && scsi_xsh_mpsafe(&sc->sc_xsh)) {
		/*
		 * The flush waits for both submission and its subsequent
		 * dirty-flag update.
		 */
		CLR(link->flags, SDEV_MEDIA_LOADED);
		sd_lanes_barrier(sc);
		scsi_xsh_barrier(&sc->sc_xsh);
		bufq_drain(&sc->sc_bufq);
	}
	if ((ISSET(flag, FWRITE) || sc->sc_dk.dk_openmask == 0) &&
	    ISSET(SD_FLAGS(sc), SDF_DIRTY))
		sd_flush(sc, 0);

	if (sc->sc_dk.dk_openmask == 0) {
		if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
			error = ENXIO;
			goto die;
		}
		if (ISSET(link->flags, SDEV_REMOVABLE))
			scsi_prevent(link, PR_ALLOW,
			    SCSI_IGNORE_ILLEGAL_REQUEST |
			    SCSI_IGNORE_NOT_READY | SCSI_SILENT);
		if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
			error = ENXIO;
			goto die;
		}
		CLR(link->flags, SDEV_OPEN | SDEV_MEDIA_LOADED);

		if (ISSET(link->flags, SDEV_EJECTING)) {
			scsi_start(link, SSS_STOP|SSS_LOEJ, 0);
			if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
				error = ENXIO;
				goto die;
			}
			CLR(link->flags, SDEV_EJECTING);
		}

		scsi_xsh_del(&sc->sc_xsh);
	}

die:
	disk_unlock(&sc->sc_dk);
	device_unref(&sc->sc_dev);
	return error;
}

static struct sd_lane *
sd_buf_lane(struct sd_softc *sc, struct buf *bp)
{
	struct scsi_link *link = sc->sc_link;
#ifdef UPC
	u_int stripe;

	/* Distribute a worker's sequential writes over the SSD's I/O queues. */
	if (link->io_nlanes > 1 &&
	    ISSET(link->pool->flags, SCSI_IOPOOL_NONROTATIONAL) &&
	    (bp->b_flags & (B_READ | B_BACKGROUND)) == B_BACKGROUND &&
	    bio_pageio_mpsafe(bp) && bp->b_pgprovider != NULL) {
		stripe = (u_int)((uint64_t)bp->b_blkno /
		    btodb(MIN(MAXPHYS, MAXBSIZE)));
		return &sc->sc_lanes[stripe % link->io_nlanes];
	}
#endif
	return scsi_link_lane(link)->io_cookie;
}

/*
 * The request records its queue before insertion. Filesystem completion needs
 * the queue after the device returns its credit. The queue reference lasts
 * through the handler kick.
 */
static int
sd_enqueue(struct sd_softc *sc, struct buf *bp)
{
	struct bufq *bq;
	struct scsi_xshandler *xsh;
	struct sd_lane *lane;
	int admitted, error;

	lane = sd_buf_lane(sc, bp);
	bq = lane != NULL ? &lane->sl_bufq : &sc->sc_bufq;
	xsh = lane != NULL ? &lane->sl_xsh : &sc->sc_xsh;

	/*
	 * Queue selection requires a live request and device. The queue
	 * reference spans the kick.
	 */
	if (!scsi_xsh_enter(xsh))
		return ENXIO;
	admitted = bio_provider_mpsafe(bp);
#ifdef UPC
	admitted |= bio_pageio_mpsafe(bp) && bp->b_pgprovider != NULL;
#endif
	bio_provider_queue(bp, bq);
	error = admitted ? bufq_queue_admitted(bq, bp) :
	    bufq_queue_checked(bq, bp);
	if (error == 0 && bufq_runnable(bq))
		(void)scsi_xsh_add(xsh);

	/*
	 * Cancellation or synchronous completion can already have freed bp.
	 */
	scsi_xsh_leave(xsh);

	/*
	 * Do not follow sc, link, queue, handler or buffer after the last hold.
	 */
	return error;
}

/*
 * A provider request keeps its geometry and reference until filesystem
 * completion. Other requests queue after a device lookup and disklabel check
 * under the kernel lock and hold a device reference.
 */
void
sdstrategy(struct buf *bp)
{
	struct scsi_link		*link;
	struct sd_softc			*sc;
	struct sd_provider	*provider;
	struct disklabel		*lp;
	struct partition		*part;
	int				 s;

	/*
	 * The cookie identifies a provider held for this request. MP page I/O
	 * completion alone does not hold a provider reference.
	 */
	if (bio_provider_mpsafe(bp))
		provider = bio_provider_cookie(bp);
#ifdef UPC
	else if (bio_pageio_mpsafe(bp) && bp->b_pgprovider != NULL)
		provider = bp->b_pgprovider->bp_cookie;
#endif
	else
		provider = NULL;
	if (provider != NULL) {
		sc = provider->sp_sc;
		if (sd_enqueue(sc, bp) == 0)
			return;
		s = splbio();
		if (bio_provider_mpsafe(bp))
			bio_provider_done(bp, ENXIO, bp->b_bcount);
		else {
			bp->b_error = ENXIO;
			bp->b_resid = bp->b_bcount;
			SET(bp->b_flags, B_ERROR);
			bio_pageio_done(bp);
		}
		splx(s);
		/*
		 * The provider holds the device reference for this request.
		 */
		return;
	}
	KERNEL_ASSERT_LOCKED();
	sc = sdlookup(DISKUNIT(bp->b_dev));
	if (sc == NULL) {
		bp->b_error = ENXIO;
		goto bad;
	}
	if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
		bp->b_error = ENXIO;
		goto bad;
	}
	link = sc->sc_link;
#ifdef UPC
	/*
	 * A buffer with a page array can have NULL b_data. This check and
	 * the one in sdstart keep it from reaching an adapter that
	 * requires a mapped data pointer.
	 */
	if (ISSET(bp->b_flags, B_PAGEIO) && bp->b_pgpages != NULL &&
	    !ISSET(link->pool->flags, SCSI_IOPOOL_UNMAPPED)) {
		bp->b_error = EOPNOTSUPP;
		goto bad;
	}
#endif

	SC_DEBUG(link, SDEV_DB2, ("sdstrategy: %ld bytes @ blk %lld\n",
	    bp->b_bcount, (long long)bp->b_blkno));
	/*
	 * If the device has been made invalid, error out.
	 */
	if (!ISSET(link->flags, SDEV_MEDIA_LOADED)) {
		if (ISSET(link->flags, SDEV_OPEN))
			bp->b_error = EIO;
		else
			bp->b_error = ENODEV;
		goto bad;
	}

	/* Validate the request. */
	if (bounds_check_with_label(bp, sc->sc_dk.dk_label) == -1)
		goto done;

#ifndef SCSIDEBUG
	if (ISSET(link->pool->flags, SCSI_IOPOOL_MPSAFE))
		(void)bio_sync_arm(bp);
#endif

	if (scsi_xsh_mpsafe(&sc->sc_xsh) && bio_pageio_mpsafe(bp)) {
		/*
		 * Validate, translate and select the CDB under the kernel
		 * lock.
		 */
		lp = sc->sc_dk.dk_label;
		part = &lp->d_partitions[DISKPART(bp->b_dev)];
		bp->b_rawblkno = DL_GETPOFFSET(part) +
		    DL_BLKTOSEC(lp, bp->b_blkno);
		bp->b_rawnblks = howmany(bp->b_bcount, lp->d_secsize);
		bp->b_rawcmdlen = sd_cmdlen(sc, bp->b_rawblkno,
		    bp->b_rawnblks);
	}
	/* Place it in the queue of disk activities for this disk. */
	if (sd_enqueue(sc, bp) != 0) {
		bp->b_error = ENXIO;
		goto bad;
	}
	/* No header access after dispatch, which may complete inline. */
	device_unref(&sc->sc_dev);
	return;

bad:
	SET(bp->b_flags, B_ERROR);
	bp->b_resid = bp->b_bcount;
done:
	s = splbio();
	biodone(bp);
	splx(s);
	if (sc != NULL)
		device_unref(&sc->sc_dev);
}

int
sd_cmd_rw6(struct scsi_generic *generic, int read, u_int64_t secno,
    u_int32_t nsecs)
{
	struct scsi_rw *cmd = (struct scsi_rw *)generic;

	cmd->opcode = read ? READ_COMMAND : WRITE_COMMAND;
	_lto3b(secno, cmd->addr);
	cmd->length = nsecs;

	return sizeof(*cmd);
}

int
sd_cmd_rw10(struct scsi_generic *generic, int read, u_int64_t secno,
    u_int32_t nsecs)
{
	struct scsi_rw_10 *cmd = (struct scsi_rw_10 *)generic;

	cmd->opcode = read ? READ_10 : WRITE_10;
	_lto4b(secno, cmd->addr);
	_lto2b(nsecs, cmd->length);

	return sizeof(*cmd);
}

int
sd_cmd_rw12(struct scsi_generic *generic, int read, u_int64_t secno,
    u_int32_t nsecs)
{
	struct scsi_rw_12 *cmd = (struct scsi_rw_12 *)generic;

	cmd->opcode = read ? READ_12 : WRITE_12;
	_lto4b(secno, cmd->addr);
	_lto4b(nsecs, cmd->length);

	return sizeof(*cmd);
}

int
sd_cmd_rw16(struct scsi_generic *generic, int read, u_int64_t secno,
    u_int32_t nsecs)
{
	struct scsi_rw_16 *cmd = (struct scsi_rw_16 *)generic;

	cmd->opcode = read ? READ_16 : WRITE_16;
	_lto8b(secno, cmd->addr);
	_lto4b(nsecs, cmd->length);

	return sizeof(*cmd);
}

/* The kernel lock protects the current geometry and mutable device flags. */
static int
sd_cmdlen(struct sd_softc *sc, u_int64_t secno, u_int32_t nsecs)
{
	struct scsi_link *link = sc->sc_link;

	KERNEL_ASSERT_LOCKED();

	if (!ISSET(link->flags, SDEV_ATAPI | SDEV_UMASS) &&
	    SID_ANSII_REV(&link->inqdata) < SCSI_REV_2 &&
	    (secno & 0x1fffff) == secno && (nsecs & 0xff) == nsecs)
		return 6;
	if (sc->params.disksize > UINT32_MAX)
		return 16;
	if (nsecs <= UINT16_MAX)
		return 10;
	return 12;
}

static void
sd_submit(struct sd_softc *sc, struct scsi_xfer *xs)
{
	int dirty = scsi_xsh_mpsafe(&sc->sc_xsh) &&
	    ISSET(xs->flags, SCSI_DATA_OUT);

	if (xs->io_link != NULL && xs->io_link->io_cookie != NULL) {
		struct sd_lane *lane = xs->io_link->io_cookie;
#ifdef __LP64__
		CTASSERT(sizeof(lane->sl_dispatched) == sizeof(unsigned long));
		atomic_inc_long((volatile unsigned long *)&lane->sl_dispatched);
#else
		mtx_enter(&lane->sl_bufq.bufq_mtx);
		lane->sl_dispatched++;
		mtx_leave(&lane->sl_bufq.bufq_mtx);
#endif
	}
	if (dirty && !ISSET(SD_FLAGS(sc), SDF_DIRTY))
		SD_SETFLAGS(sc, SDF_DIRTY);

	/* No bp/xs access is permitted after a possibly inline completion. */
	if (xs->bp != NULL)
		WRITE_ONCE(xs->bp->b_io_submit, 1);
	scsi_xs_exec(xs);

	/*
	 * Includes queueing a retry. xs and bp can already have been reused.
	 */
	if (dirty && !ISSET(SD_FLAGS(sc), SDF_DIRTY))
		SD_SETFLAGS(sc, SDF_DIRTY);
}

static u_int16_t
sd_link_flags(struct scsi_link *link)
{
	/*
	 * Writers hold the kernel lock. The unlocked read uses the native width
	 * of the aligned 16-bit field.
	 */
	volatile const u_int16_t *flags = &link->flags;

	return *flags;
}

/*
 * sdstart looks to see if there is a buf waiting for the device
 * and that the device is not already busy. If both are true,
 * It dequeues the buf and creates a scsi command to perform the
 * transfer in the buf. The transfer request will call scsi_done
 * on completion, which will in turn call this routine again
 * so that the next queued transfer is performed.
 * The bufs are queued by the strategy routine (sdstrategy)
 *
 * This routine is also called after other non-queued requests
 * have been made of the scsi driver, to ensure that the queue
 * continues to be drained.
 */
void
sdstart(struct scsi_xfer *xs)
{
	struct scsi_link		*link = xs->sc_link;
	struct sd_softc			*sc = link->device_softc;
	struct buf			*bp;
	struct partition		*p;
	u_int64_t			 secno;
	u_int32_t			 nsecs;
	int				 read, cmdlen;
	int s;

	struct sd_lane *lane = xs->cookie;
	struct bufq *bq = lane != NULL ? &lane->sl_bufq : &sc->sc_bufq;
	struct scsi_xshandler *xsh = lane != NULL ? &lane->sl_xsh : &sc->sc_xsh;
	int mp = scsi_xsh_mpsafe(xsh), locked = 0;

	if (!mp)
		KERNEL_ASSERT_LOCKED();
	if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
		scsi_xs_put(xs);
		goto out;
	}
	if (!ISSET(sd_link_flags(link), SDEV_MEDIA_LOADED)) {
		if (mp && !locked) {
			KERNEL_LOCK();
			locked = 1;
		}
		if (!ISSET(link->flags, SDEV_MEDIA_LOADED)) {
			bufq_drain(bq);
			scsi_xs_put(xs);
			goto out;
		}
		if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
			scsi_xs_put(xs);
			goto out;
		}
	}

	bp = bufq_dequeue_ready(bq);
	if (bp == NULL) {
		scsi_xs_put(xs);
		goto out;
	}
	if (mp && (ISSET(xs->flags, SCSI_POLL) ||
	    !(bio_pageio_mpsafe(bp) || bio_provider_mpsafe(bp)))) {
		if (!locked) {
			KERNEL_LOCK();
			locked = 1;
		}
		/*
		 * The device state may have changed while waiting for the
		 * kernel lock.
		 */
		if (ISSET(SD_FLAGS(sc), SDF_DYING) ||
		    !ISSET(link->flags, SDEV_MEDIA_LOADED)) {
			bp->b_error = ENXIO;
			bp->b_resid = bp->b_bcount;
			SET(bp->b_flags, B_ERROR);
			s = splbio();
			biodone(bp);
			splx(s);
			scsi_xs_put(xs);
			goto out;
		}
	}
#ifdef UPC
	if (ISSET(READ_ONCE(bp->b_flags), B_PAGEIO) && bp->b_pgpages != NULL &&
	    !ISSET(link->pool->flags, SCSI_IOPOOL_UNMAPPED)) {
		bp->b_error = EOPNOTSUPP;
		bp->b_resid = bp->b_bcount;
		SET(bp->b_flags, B_ERROR);
		s = splbio();
		bio_pageio_done(bp);
		splx(s);
		scsi_xs_put(xs);
		goto out;
	}
	if (ISSET(READ_ONCE(bp->b_flags), B_PAGEIO)) {
		xs->data_pages = bp->b_pgpages;
		xs->data_npages = bp->b_pgnpages;
		xs->data_offset = bp->b_pgoffset;
	}
#endif
	read = ISSET(READ_ONCE(bp->b_flags), B_READ);

	SET(xs->flags, (read ? SCSI_DATA_IN : SCSI_DATA_OUT));
	xs->timeout = 60000;
	xs->data = bp->b_data;
	xs->datalen = bp->b_bcount;
	xs->done = sd_buf_done;
	xs->cookie = bp;
	xs->bp = bp;
#ifndef SCSIDEBUG
	/*
	 * The completion flags must be set before the adapter sees the
	 * transfer.
	 */
	if (!ISSET(xs->flags, SCSI_POLL) &&
	    ISSET(link->pool->flags, SCSI_IOPOOL_MPSAFE) &&
	    sd_buf_mpsafe_done(bp))
		SET(xs->flags, SCSI_MPSAFE_DONE);
#endif

	if (mp && !locked) {
		KASSERT(ISSET(xs->flags, SCSI_MPSAFE_DONE));
		secno = bp->b_rawblkno;
		nsecs = bp->b_rawnblks;
		cmdlen = bp->b_rawcmdlen;
		SET(xs->flags, SCSI_MPSAFE_SUBMIT);
	} else {
		p = &sc->sc_dk.dk_label->d_partitions[DISKPART(bp->b_dev)];
		secno = DL_GETPOFFSET(p) +
		    DL_BLKTOSEC(sc->sc_dk.dk_label, bp->b_blkno);
		nsecs = howmany(bp->b_bcount, sc->sc_dk.dk_label->d_secsize);
		cmdlen = sd_cmdlen(sc, secno, nsecs);
	}

	if (cmdlen == 6)
		xs->cmdlen = sd_cmd_rw6(&xs->cmd, read, secno, nsecs);
	else if (cmdlen == 16)
		xs->cmdlen = sd_cmd_rw16(&xs->cmd, read, secno, nsecs);
	else if (cmdlen == 10)
		xs->cmdlen = sd_cmd_rw10(&xs->cmd, read, secno, nsecs);
	else {
		KASSERT(cmdlen == 12);
		xs->cmdlen = sd_cmd_rw12(&xs->cmd, read, secno, nsecs);
	}

	disk_busy(&sc->sc_dk);
	if (!read && !mp)
		SD_SETFLAGS(sc, SDF_DIRTY);
	sd_submit(sc, xs);
	/* Move onto the next io. */
	if (bufq_runnable(bq))
		scsi_xsh_add(xsh);
out:
	if (locked)
		KERNEL_UNLOCK();
	return;
}

/* An adapter with MP completion can still require locked submission. */
static int
sd_buf_mpsafe_done(struct buf *bp)
{
	if (bio_provider_mpsafe(bp))
		return 1;
	return bio_pageio_mpsafe(bp) || bio_sync_mpsafe(bp);
}

static void
sd_sync_error(void *cookie)
{
	KERNEL_ASSERT_LOCKED();
	sd_buf_done_locked(cookie);
}

void
sd_buf_done(struct scsi_xfer *xs)
{
	struct sd_softc *sc;
	struct buf *bp;
	int s;

	/*
	 * A flush need not cover a write that completes after its submission.
	 */
	sc = xs->sc_link->device_softc;
	if ((scsi_xsh_mpsafe(&sc->sc_xsh) ||
	    ISSET(xs->flags, SCSI_MPSAFE_DONE)) &&
	    ISSET(xs->flags, SCSI_DATA_OUT) &&
	    !ISSET(SD_FLAGS(sc), SDF_DIRTY))
		SD_SETFLAGS(sc, SDF_DIRTY);

	if (ISSET(xs->flags, SCSI_MPSAFE_DONE)) {
		if (xs->error == XS_NOERROR) {
			bp = xs->cookie;
			KASSERT(sd_buf_mpsafe_done(bp));
			if (bio_provider_mpsafe(bp)) {
				disk_unbusy(&sc->sc_dk, bp->b_bcount - xs->resid,
				    bp->b_blkno, READ_ONCE(bp->b_flags) & B_READ);
				s = splbio();
				bio_provider_done(bp, 0, xs->resid);
				splx(s);
				/*
				 * Filesystem completion retains bp. The SCSI
				 * transfer can return to its pool
				 * independently.
				 */
				scsi_xs_put(xs);
				return;
			}
			if (bio_sync_mpsafe(bp)) {
				disk_unbusy(&sc->sc_dk, bp->b_bcount - xs->resid,
				    bp->b_blkno, READ_ONCE(bp->b_flags) & B_READ);
				s = splbio();
				bio_sync_done(bp, xs->resid);
				splx(s);
				/*
				 * Successful completion can release the credit
				 * immediately. bp may already have been reused.
				 */
				scsi_xs_put(xs);
				return;
			}
			bp->b_error = 0;
			CLR(bp->b_flags, B_ERROR);
			bp->b_resid = xs->resid;
			disk_unbusy(&sc->sc_dk, bp->b_bcount - xs->resid,
			    bp->b_blkno, bp->b_flags & B_READ);
			s = splbio();
			bio_pageio_done(bp);
			splx(s);
			/*
			 * The device can reuse its credit before the filesystem
			 * collects the pages.
			 */
			scsi_xs_put(xs);
			return;
		}

		/*
		 * Interpret sense, retry and update the device under the
		 * kernel lock.
		 */
		bp = xs->cookie;
		if (bio_sync_mpsafe(bp)) {
			s = splbio();
			bio_sync_error(bp, sd_sync_error, xs);
			splx(s);
			/*
			 * The sleeping caller still needs the original transfer
			 * and sense buffer.
			 */
			return;
		}
		KERNEL_LOCK();
		sd_buf_done_locked(xs);
		KERNEL_UNLOCK();
		return;
	}
	sd_buf_done_locked(xs);
}

static void
sd_buf_done_locked(struct scsi_xfer *xs)
{
	struct sd_softc			*sc = xs->sc_link->device_softc;
	struct buf			*bp = xs->cookie;
	int				 error, s;

	KERNEL_ASSERT_LOCKED();

	switch (xs->error) {
	case XS_NOERROR:
		bp->b_error = 0;
		CLR(bp->b_flags, B_ERROR);
		bp->b_resid = xs->resid;
		break;

	case XS_SENSE:
	case XS_SHORTSENSE:
		SC_DEBUG_SENSE(xs);
		error = sd_interpret_sense(xs);
		if (error == 0) {
			bp->b_error = 0;
			CLR(bp->b_flags, B_ERROR);
			bp->b_resid = xs->resid;
			break;
		}
		if (error != ERESTART) {
			bp->b_error = error;
			SET(bp->b_flags, B_ERROR);
			xs->retries = 0;
		}
		goto retry;

	case XS_BUSY:
		if (xs->retries) {
			if (scsi_delay(xs, 1) != ERESTART)
				xs->retries = 0;
		}
		goto retry;

	case XS_TIMEOUT:
retry:
		if (xs->retries--) {
			if (xs->io_link != NULL && xs->io_link->io_cookie != NULL) {
				struct sd_lane *lane = xs->io_link->io_cookie;
				/*
				 * The retry uses the same transfer and queue
				 * credit.
				 */
				mtx_enter(&xs->io_link->pool->mtx);
				lane->sl_requeued++;
				mtx_leave(&xs->io_link->pool->mtx);
			}
			sd_submit(sc, xs);
			return;
		}
		/* FALLTHROUGH */

	default:
		if (bp->b_error == 0)
			bp->b_error = EIO;
		SET(bp->b_flags, B_ERROR);
		bp->b_resid = bp->b_bcount;
		break;
	}

	disk_unbusy(&sc->sc_dk, bp->b_bcount - xs->resid, bp->b_blkno,
	    bp->b_flags & B_READ);

	s = splbio();
	biodone(bp);
	splx(s);
	scsi_xs_put(xs);
}

void
sdminphys(struct buf *bp)
{
	struct scsi_link		*link;
	struct sd_softc			*sc;
	long				 max;

	sc = sdlookup(DISKUNIT(bp->b_dev));
	if (sc == NULL)
		return;  /* XXX - right way to fail this? */
	if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
		device_unref(&sc->sc_dev);
		return;
	}
	link = sc->sc_link;

	/*
	 * If the device is ancient, we want to make sure that
	 * the transfer fits into a 6-byte cdb.
	 *
	 * XXX Note that the SCSI-I spec says that 256-block transfers
	 * are allowed in a 6-byte read/write, and are specified
	 * by setting the "length" to 0.  However, we're conservative
	 * here, allowing only 255-block transfers in case an
	 * ancient device gets confused by length == 0.  A length of 0
	 * in a 10-byte read/write actually means 0 blocks.
	 */
	if (!ISSET(link->flags, SDEV_ATAPI | SDEV_UMASS) &&
	    SID_ANSII_REV(&link->inqdata) < SCSI_REV_2) {
		max = sc->sc_dk.dk_label->d_secsize * 0xff;

		if (bp->b_bcount > max)
			bp->b_bcount = max;
	}

	if (link->bus->sb_adapter->dev_minphys != NULL)
		(*link->bus->sb_adapter->dev_minphys)(bp, link);
	else
		minphys(bp);

	device_unref(&sc->sc_dev);
}

int
sdread(dev_t dev, struct uio *uio, int ioflag)
{
	return physio(sdstrategy, dev, B_READ, sdminphys, uio);
}

int
sdwrite(dev_t dev, struct uio *uio, int ioflag)
{
	return physio(sdstrategy, dev, B_WRITE, sdminphys, uio);
}

/*
 * Perform special action on behalf of the user. Knows about the internals of
 * this device
 */
int
sdioctl(dev_t dev, u_long cmd, caddr_t addr, int flag, struct proc *p)
{
	struct scsi_link		*link;
	struct sd_softc			*sc;
	struct disklabel		*lp;
	int				 error = 0;
	int				 part = DISKPART(dev);

	sc = sdlookup(DISKUNIT(dev));
	if (sc == NULL)
		return ENXIO;
	if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
		device_unref(&sc->sc_dev);
		return ENXIO;
	}
	link = sc->sc_link;

	SC_DEBUG(link, SDEV_DB2, ("sdioctl 0x%lx\n", cmd));

	/*
	 * If the device is not valid, abandon ship.
	 */
	if (!ISSET(link->flags, SDEV_MEDIA_LOADED)) {
		switch (cmd) {
		case DIOCLOCK:
		case DIOCEJECT:
		case SCIOCIDENTIFY:
		case SCIOCCOMMAND:
		case SCIOCDEBUG:
			if (part == RAW_PART)
				break;
		/* FALLTHROUGH */
		default:
			if (!ISSET(link->flags, SDEV_OPEN)) {
				error = ENODEV;
				goto exit;
			} else {
				error = EIO;
				goto exit;
			}
		}
	}

	switch (cmd) {
	case DIOCRLDINFO:
		if ((error = disk_lock(&sc->sc_dk)) != 0)
			goto exit;
		sd_provider_invalidate(sc);
		if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
			error = ENXIO;
			disk_unlock(&sc->sc_dk);
			goto exit;
		}
		lp = malloc(sizeof(*lp), M_TEMP, M_WAITOK);
		error = sdgetdisklabel(dev, sc, lp, 0);
		if (ISSET(SD_FLAGS(sc), SDF_DYING))
			error = ENXIO;
		/*
		 * A missing or invalid on-disk label still supplies defaults.
		 */
		if (error != EIO && error != ENXIO) {
			memcpy(sc->sc_dk.dk_label, lp, sizeof(*lp));
			error = 0;
		}
		free(lp, M_TEMP, sizeof(*lp));
		disk_unlock(&sc->sc_dk);
		goto exit;

	case DIOCGPDINFO:
		if ((error = disk_lock(&sc->sc_dk)) != 0)
			goto exit;
		if (ISSET(SD_FLAGS(sc), SDF_DYING))
			error = ENXIO;
		else
			error = sdgetdisklabel(dev, sc, (struct disklabel *)addr, 1);
		disk_unlock(&sc->sc_dk);
		goto exit;

	case DIOCGDINFO:
		*(struct disklabel *)addr = *(sc->sc_dk.dk_label);
		goto exit;

	case DIOCGPART:
		((struct partinfo *)addr)->disklab = sc->sc_dk.dk_label;
		((struct partinfo *)addr)->part =
		    &sc->sc_dk.dk_label->d_partitions[DISKPART(dev)];
		goto exit;

	case DIOCWDINFO:
	case DIOCSDINFO:
		if (!ISSET(flag, FWRITE)) {
			error = EBADF;
			goto exit;
		}

		if ((error = disk_lock(&sc->sc_dk)) != 0)
			goto exit;

		sd_provider_invalidate(sc);
		if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
			error = ENXIO;
			disk_unlock(&sc->sc_dk);
			goto exit;
		}
		error = setdisklabel(sc->sc_dk.dk_label,
		    (struct disklabel *)addr, sc->sc_dk.dk_openmask);
		if (error == 0) {
			if (cmd == DIOCWDINFO)
				error = writedisklabel(DISKLABELDEV(dev),
				    sdstrategy, sc->sc_dk.dk_label);
		}

		disk_unlock(&sc->sc_dk);
		goto exit;

	case DIOCLOCK:
		error = scsi_prevent(link,
		    (*(int *)addr) ? PR_PREVENT : PR_ALLOW, 0);
		goto exit;

	case MTIOCTOP:
		if (((struct mtop *)addr)->mt_op != MTOFFL) {
			error = EIO;
			goto exit;
		}
		/* FALLTHROUGH */
	case DIOCEJECT:
		if (!ISSET(link->flags, SDEV_REMOVABLE)) {
			error = ENOTTY;
			goto exit;
		}
		SET(link->flags, SDEV_EJECTING);
		goto exit;

	case DIOCINQ:
		error = scsi_do_ioctl(link, cmd, addr, flag);
		if (error == ENOTTY)
			error = sd_ioctl_inquiry(sc,
			    (struct dk_inquiry *)addr);
		goto exit;

	case DIOCSCACHE:
		if (!ISSET(flag, FWRITE)) {
			error = EBADF;
			goto exit;
		}
		/* FALLTHROUGH */
	case DIOCGCACHE:
		error = sd_ioctl_cache(sc, cmd, (struct dk_cache *)addr);
		goto exit;

	case DIOCCACHESYNC:
		if (!ISSET(flag, FWRITE)) {
			error = EBADF;
			goto exit;
		}
		if (ISSET(SD_FLAGS(sc), SDF_DIRTY) || *(int *)addr != 0)
			error = sd_flush(sc, 0);
		goto exit;

	default:
		if (part != RAW_PART) {
			error = ENOTTY;
			goto exit;
		}
		error = scsi_do_ioctl(link, cmd, addr, flag);
	}

 exit:
	device_unref(&sc->sc_dev);
	return error;
}

int
sd_ioctl_inquiry(struct sd_softc *sc, struct dk_inquiry *di)
{
	struct scsi_link		*link;
	struct scsi_vpd_serial		*vpd;

	vpd = dma_alloc(sizeof(*vpd), PR_WAITOK | PR_ZERO);

	if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
		dma_free(vpd, sizeof(*vpd));
		return ENXIO;
	}
	link = sc->sc_link;

	bzero(di, sizeof(struct dk_inquiry));
	scsi_strvis(di->vendor, link->inqdata.vendor,
	    sizeof(link->inqdata.vendor));
	scsi_strvis(di->product, link->inqdata.product,
	    sizeof(link->inqdata.product));
	scsi_strvis(di->revision, link->inqdata.revision,
	    sizeof(link->inqdata.revision));

	/* the serial vpd page is optional */
	if (scsi_inquire_vpd(link, vpd, sizeof(*vpd), SI_PG_SERIAL, 0) == 0)
		scsi_strvis(di->serial, vpd->serial, sizeof(vpd->serial));
	else
		strlcpy(di->serial, "(unknown)", sizeof(vpd->serial));

	dma_free(vpd, sizeof(*vpd));
	return 0;
}

int
sd_ioctl_cache(struct sd_softc *sc, long cmd, struct dk_cache *dkc)
{
	struct scsi_link		*link;
	union scsi_mode_sense_buf	*buf;
	struct page_caching_mode	*mode = NULL;
	u_int				 wrcache, rdcache;
	int				 big, rv;

	if (ISSET(SD_FLAGS(sc), SDF_DYING))
		return ENXIO;
	link = sc->sc_link;

	if (ISSET(link->flags, SDEV_UMASS))
		return EOPNOTSUPP;

	/* See if the adapter has special handling. */
	rv = scsi_do_ioctl(link, cmd, (caddr_t)dkc, 0);
	if (rv != ENOTTY)
		return rv;

	buf = dma_alloc(sizeof(*buf), PR_WAITOK);
	if (buf == NULL)
		return ENOMEM;

	if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
		rv = ENXIO;
		goto done;
	}
	rv = scsi_do_mode_sense(link, PAGE_CACHING_MODE, buf, (void **)&mode,
	    sizeof(*mode) - 4, scsi_autoconf | SCSI_SILENT, &big);
	if (rv == 0 && mode == NULL)
		rv = EIO;
	if (rv != 0)
		goto done;

	wrcache = (ISSET(mode->flags, PG_CACHE_FL_WCE) ? 1 : 0);
	rdcache = (ISSET(mode->flags, PG_CACHE_FL_RCD) ? 0 : 1);

	switch (cmd) {
	case DIOCGCACHE:
		dkc->wrcache = wrcache;
		dkc->rdcache = rdcache;
		break;

	case DIOCSCACHE:
		if (dkc->wrcache == wrcache && dkc->rdcache == rdcache)
			break;

		if (dkc->wrcache)
			SET(mode->flags, PG_CACHE_FL_WCE);
		else
			CLR(mode->flags, PG_CACHE_FL_WCE);

		if (dkc->rdcache)
			CLR(mode->flags, PG_CACHE_FL_RCD);
		else
			SET(mode->flags, PG_CACHE_FL_RCD);

		if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
			rv = ENXIO;
			goto done;
		}
		if (big) {
			rv = scsi_mode_select_big(link, SMS_PF,
			    &buf->hdr_big, scsi_autoconf | SCSI_SILENT, 20000);
		} else {
			rv = scsi_mode_select(link, SMS_PF,
			    &buf->hdr, scsi_autoconf | SCSI_SILENT, 20000);
		}
		break;
	}

done:
	dma_free(buf, sizeof(*buf));
	return rv;
}

/*
 * Load the label information on the named device.
 */
int
sdgetdisklabel(dev_t dev, struct sd_softc *sc, struct disklabel *lp,
    int spoofonly)
{
	char				 packname[sizeof(lp->d_packname) + 1];
	char				 product[17], vendor[9];
	struct scsi_link		*link;
	size_t				 len;

	if (ISSET(SD_FLAGS(sc), SDF_DYING))
		return ENXIO;
	link = sc->sc_link;

	if (lp == sc->sc_dk.dk_label)
		sd_provider_invalidate(sc);
	if (ISSET(SD_FLAGS(sc), SDF_DYING))
		return ENXIO;
	bzero(lp, sizeof(struct disklabel));

	lp->d_secsize = sc->params.secsize;
	lp->d_ntracks = sc->params.heads;
	lp->d_nsectors = sc->params.sectors;
	lp->d_ncylinders = sc->params.cyls;
	lp->d_secpercyl = lp->d_ntracks * lp->d_nsectors;
	if (lp->d_secpercyl == 0) {
		lp->d_secpercyl = 100;
		/* As long as it's not 0 - readdisklabel divides by it. */
	}

	if (ISSET(link->flags, SDEV_UFI)) {
		lp->d_type = DTYPE_FLOPPY;
		strncpy(lp->d_typename, "USB floppy disk",
		    sizeof(lp->d_typename));
	} else {
		lp->d_type = DTYPE_SCSI;
		if ((link->inqdata.device & SID_TYPE) == T_OPTICAL)
			strncpy(lp->d_typename, "SCSI optical",
			    sizeof(lp->d_typename));
		else
			strncpy(lp->d_typename, "SCSI disk",
			    sizeof(lp->d_typename));
	}

	/*
	 * Try to fit '<vendor> <product>' into d_packname. If that doesn't fit
	 * then leave out '<vendor> ' and use only as much of '<product>' as
	 * does fit.
	 */
	viscpy(vendor, link->inqdata.vendor, 8);
	viscpy(product, link->inqdata.product, 16);
	len = snprintf(packname, sizeof(packname), "%s %s", vendor, product);
	if (len > sizeof(lp->d_packname)) {
		strlcpy(packname, product, sizeof(packname));
		len = strlen(packname);
	}
	/*
	 * It is safe to use len as the count of characters to copy because
	 * packname is sizeof(lp->d_packname)+1, the string in packname is
	 * always null terminated and len does not count the terminating null.
	 * d_packname is not a null terminated string.
	 */
	memcpy(lp->d_packname, packname, len);

	DL_SETDSIZE(lp, sc->params.disksize);
	lp->d_version = 1;

	lp->d_magic = DISKMAGIC;
	lp->d_magic2 = DISKMAGIC;
	lp->d_checksum = dkcksum(lp);

	/*
	 * Call the generic disklabel extraction routine.
	 */
	return readdisklabel(DISKLABELDEV(dev), sdstrategy, lp, spoofonly);
}

/*
 * Check Errors.
 */
int
sd_interpret_sense(struct scsi_xfer *xs)
{
	struct scsi_sense_data		*sense = &xs->sense;
	struct scsi_link		*link = xs->sc_link;
	int				 retval;
	u_int8_t			 serr = sense->error_code & SSD_ERRCODE;

	/*
	 * Let the generic code handle everything except a few categories of
	 * LUN not ready errors on open devices.
	 */
	if ((!ISSET(link->flags, SDEV_OPEN)) ||
	    (serr != SSD_ERRCODE_CURRENT && serr != SSD_ERRCODE_DEFERRED) ||
	    ((sense->flags & SSD_KEY) != SKEY_NOT_READY) ||
	    (sense->extra_len < 6))
		return scsi_interpret_sense(xs);

	if (ISSET(xs->flags, SCSI_IGNORE_NOT_READY))
		return 0;

	switch (ASC_ASCQ(sense)) {
	case SENSE_NOT_READY_BECOMING_READY:
		SC_DEBUG(link, SDEV_DB1, ("becoming ready.\n"));
		retval = scsi_delay(xs, 5);
		break;

	case SENSE_NOT_READY_INIT_REQUIRED:
		SC_DEBUG(link, SDEV_DB1, ("spinning up\n"));
		retval = scsi_start(link, SSS_START,
		    SCSI_IGNORE_ILLEGAL_REQUEST | SCSI_NOSLEEP);
		if (retval == 0)
			retval = ERESTART;
		else if (retval == ENOMEM)
			/* Can't issue the command. Fall back on a delay. */
			retval = scsi_delay(xs, 5);
		else
			SC_DEBUG(link, SDEV_DB1, ("spin up failed (%#x)\n",
			    retval));
		break;

	default:
		retval = scsi_interpret_sense(xs);
		break;
	}

	return retval;
}

daddr_t
sdsize(dev_t dev)
{
	struct disklabel		*lp;
	struct sd_softc			*sc;
	daddr_t				 size;
	int				 part;
	uint64_t			 omask;

	sc = sdlookup(DISKUNIT(dev));
	if (sc == NULL)
		return -1;
	if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
		size = -1;
		goto exit;
	}

	part = DISKPART(dev);
	omask = sc->sc_dk.dk_openmask & (1ULL << part);

	if (omask == 0 && sdopen(dev, 0, S_IFBLK, NULL) != 0) {
		size = -1;
		goto exit;
	}

	lp = sc->sc_dk.dk_label;
	if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
		size = -1;
		goto exit;
	}
	if (!ISSET(sc->sc_link->flags, SDEV_MEDIA_LOADED))
		size = -1;
	else if (lp->d_partitions[part].p_fstype != FS_SWAP)
		size = -1;
	else
		size = DL_SECTOBLK(lp, DL_GETPSIZE(&lp->d_partitions[part]));
	if (omask == 0 && sdclose(dev, 0, S_IFBLK, NULL) != 0)
		size = -1;

 exit:
	device_unref(&sc->sc_dev);
	return size;
}

#ifdef MPSTORAGE_DUMP_DISK
/* Called after the other CPUs have stopped. */
int
sd_dump_mpsafe(dev_t dev)
{
	struct sd_softc *sc;
	struct scsi_link *link;
	unsigned int unit = DISKUNIT(dev), secsize;

	if (unit >= sd_cd.cd_ndevs || (sc = sd_cd.cd_devs[unit]) == NULL ||
	    sc->sc_dk.dk_label == NULL || (link = sc->sc_link) == NULL ||
	    link->pool == NULL || link->pool->io_dump == NULL ||
	    ISSET(link->pool->flags, SCSI_IOPOOL_NODUMP))
		return 0;
	secsize = sc->sc_dk.dk_label->d_secsize;
	return secsize >= DEV_BSIZE && secsize <= PAGE_SIZE &&
	    powerof2(secsize);
}
#endif

/* #define SD_DUMP_NOT_TRUSTED if you just want to watch. */
static int sddoingadump;

/*
 * Dump all of physical memory into the partition specified, starting
 * at offset 'dumplo' into the partition.
 */
int
sddump(dev_t dev, daddr_t blkno, caddr_t va, size_t size)
{
	struct sd_softc			*sc;
	struct disklabel		*lp;
	struct scsi_xfer		*xs;
	u_int64_t			 nsects;	/* partition sectors */
	u_int64_t			 sectoff;	/* partition offset */
	u_int64_t			 totwrt;	/* sectors left */
	int				 part, rv, unit;
	u_int32_t			 sectorsize;
	u_int32_t			 nwrt;		/* sectors to write */

	/* Check if recursive dump; if so, punt. */
	if (sddoingadump)
		return EFAULT;
	if (blkno < 0)
		return EINVAL;

	/* Mark as active early. */
	sddoingadump = 1;

	unit = DISKUNIT(dev);	/* Decompose unit & partition. */
	part = DISKPART(dev);

	/* Check for acceptable drive number. */
	if (unit >= sd_cd.cd_ndevs || (sc = sd_cd.cd_devs[unit]) == NULL)
		return ENXIO;

	/*
	 * A stopped CPU may hold a driver or pool lock. Refuse before
	 * taking it.
	 */
	if (ISSET(sc->sc_link->pool->flags, SCSI_IOPOOL_NODUMP))
		return EOPNOTSUPP;

	/*
	 * XXX Can't do this check, since the media might have been
	 * XXX marked `invalid' by successful unmounting of all
	 * XXX filesystems.
	 */
#if 0
	/* Make sure it was initialized. */
	if (!ISSET(sc->sc_link->flags, SDEV_MEDIA_LOADED))
		return ENXIO;
#endif /* 0 */

	/* Convert to disk sectors. Request must be a multiple of size. */
	lp = sc->sc_dk.dk_label;
	sectorsize = lp->d_secsize;
	if (sectorsize < DEV_BSIZE || (sectorsize & (sectorsize - 1)) != 0)
		return EINVAL;
	if ((size % sectorsize) != 0)
		return EFAULT;
	if ((blkno % DL_BLKSPERSEC(lp)) != 0)
		return EFAULT;
	totwrt = size / sectorsize;
	blkno = DL_BLKTOSEC(lp, blkno);

	nsects = DL_GETPSIZE(&lp->d_partitions[part]);
	sectoff = DL_GETPOFFSET(&lp->d_partitions[part]);

	/* Check transfer bounds against partition size. */
	if ((u_int64_t)blkno > nsects || totwrt > nsects - blkno ||
	    sectoff > INT64_MAX - (u_int64_t)blkno)
		return EINVAL;

	/* Offset block number to start of partition. */
	blkno += sectoff;

	/* Dedicated backend storage avoids every runtime pool/queue mutex. */
	if (sc->sc_link->pool->io_dump != NULL) {
		rv = sc->sc_link->pool->io_dump(sc->sc_link, blkno, va, size,
		    sectorsize);
		sddoingadump = 0;
		return (rv);
	}
	while (totwrt > 0) {
		if (totwrt > UINT32_MAX)
			nwrt = UINT32_MAX;
		else
			nwrt = totwrt;

#ifndef	SD_DUMP_NOT_TRUSTED
		xs = scsi_xs_get(sc->sc_link,
		    SCSI_NOSLEEP | SCSI_DATA_OUT | SCSI_DUMP);
		if (xs == NULL)
			return ENOMEM;

		xs->timeout = 10000;
		xs->data = va;
		xs->datalen = nwrt * sectorsize;

		xs->cmdlen = sd_cmd_rw10(&xs->cmd, 0, blkno, nwrt); /* XXX */

		rv = scsi_xs_sync(xs);
		scsi_xs_put(xs);
		if (rv != 0)
			return ENXIO;
#else	/* SD_DUMP_NOT_TRUSTED */
		/* Let's just talk about this first. */
		printf("sd%d: dump addr 0x%x, blk %lld\n", unit, va,
		    (long long)blkno);
		delay(500 * 1000);	/* 1/2 a second */
#endif	/* ~SD_DUMP_NOT_TRUSTED */

		/* Update block count. */
		totwrt -= nwrt;
		blkno += nwrt;
		va += sectorsize * nwrt;
	}

	sddoingadump = 0;

	return 0;
}

/*
 * Copy up to len chars from src to dst, ignoring non-printables.
 * Must be room for len+1 chars in dst so we can write the NUL.
 * Does not assume src is NUL-terminated.
 */
void
viscpy(u_char *dst, u_char *src, int len)
{
	while (len > 0 && *src != '\0') {
		if (*src < 0x20 || *src >= 0x80) {
			src++;
			continue;
		}
		*dst++ = *src++;
		len--;
	}
	*dst = '\0';
}

int
sd_read_cap_10(struct sd_softc *sc, int flags)
{
	struct scsi_read_cap_data	*rdcap;
	int				 rv;

	rdcap = dma_alloc(sizeof(*rdcap), (ISSET(flags, SCSI_NOSLEEP) ?
	    PR_NOWAIT : PR_WAITOK) | PR_ZERO);
	if (rdcap == NULL)
		return -1;

	if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
		rv = -1;
		goto done;
	}

	rv = scsi_read_cap_10(sc->sc_link, rdcap, flags);
	if (rv == 0) {
		if (_4btol(rdcap->addr) == 0) {
			rv = -1;
			goto done;
		}
		sc->params.disksize = _4btol(rdcap->addr) + 1ll;
		sc->params.secsize = _4btol(rdcap->length);
		SD_CLRFLAGS(sc, SDF_THIN);
	}

done:
	dma_free(rdcap, sizeof(*rdcap));
	return rv;
}

int
sd_read_cap_16(struct sd_softc *sc, int flags)
{
	struct scsi_read_cap_data_16	*rdcap;
	int				 rv;

	rdcap = dma_alloc(sizeof(*rdcap), (ISSET(flags, SCSI_NOSLEEP) ?
	    PR_NOWAIT : PR_WAITOK) | PR_ZERO);
	if (rdcap == NULL)
		return -1;

	if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
		rv = -1;
		goto done;
	}

	rv = scsi_read_cap_16(sc->sc_link, rdcap, flags);
	if (rv == 0) {
		if (_8btol(rdcap->addr) == 0) {
			rv = -1;
			goto done;
		}
		sc->params.disksize = _8btol(rdcap->addr) + 1ll;
		sc->params.secsize = _4btol(rdcap->length);
		if (ISSET(_2btol(rdcap->lowest_aligned), READ_CAP_16_TPE))
			SD_SETFLAGS(sc, SDF_THIN);
		else
			SD_CLRFLAGS(sc, SDF_THIN);
	}

done:
	dma_free(rdcap, sizeof(*rdcap));
	return rv;
}

int
sd_read_cap(struct sd_softc *sc, int flags)
{
	int rv;

	CLR(flags, SCSI_IGNORE_ILLEGAL_REQUEST);

	/*
	 * post-SPC2 (i.e. post-SCSI-3) devices can start with 16 byte
	 * read capacity commands. Older devices start with the 10 byte
	 * version and move up to the 16 byte version if the device
	 * says it has more sectors than can be reported via the 10 byte
	 * read capacity.
	 */
	if (SID_ANSII_REV(&sc->sc_link->inqdata) > SCSI_REV_SPC2) {
		rv = sd_read_cap_16(sc, flags);
		if (rv != 0)
			rv = sd_read_cap_10(sc, flags);
	} else {
		rv = sd_read_cap_10(sc, flags);
		if (rv == 0 && sc->params.disksize == 0x100000000ll)
			rv = sd_read_cap_16(sc, flags);
	}

	return rv;
}

int
sd_thin_pages(struct sd_softc *sc, int flags)
{
	struct scsi_vpd_hdr		*pg;
	u_int8_t			*pages;
	size_t				 len = 0;
	int				 i, rv, score = 0;

	pg = dma_alloc(sizeof(*pg), (ISSET(flags, SCSI_NOSLEEP) ?
	    PR_NOWAIT : PR_WAITOK) | PR_ZERO);
	if (pg == NULL)
		return ENOMEM;

	if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
		rv = ENXIO;
		goto done;
	}
	rv = scsi_inquire_vpd(sc->sc_link, pg, sizeof(*pg),
	    SI_PG_SUPPORTED, flags);
	if (rv != 0)
		goto done;

	len = _2btol(pg->page_length);

	dma_free(pg, sizeof(*pg));
	pg = dma_alloc(sizeof(*pg) + len, (ISSET(flags, SCSI_NOSLEEP) ?
	    PR_NOWAIT : PR_WAITOK) | PR_ZERO);
	if (pg == NULL)
		return ENOMEM;

	if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
		rv = ENXIO;
		goto done;
	}
	rv = scsi_inquire_vpd(sc->sc_link, pg, sizeof(*pg) + len,
	    SI_PG_SUPPORTED, flags);
	if (rv != 0)
		goto done;

	pages = (u_int8_t *)(pg + 1);
	if (pages[0] != SI_PG_SUPPORTED) {
		rv = EIO;
		goto done;
	}

	for (i = 1; i < len; i++) {
		switch (pages[i]) {
		case SI_PG_DISK_LIMITS:
		case SI_PG_DISK_THIN:
			score++;
			break;
		}
	}

	if (score < 2)
		rv = EOPNOTSUPP;

done:
	dma_free(pg, sizeof(*pg) + len);
	return rv;
}

int
sd_vpd_block_limits(struct sd_softc *sc, int flags)
{
	struct scsi_vpd_disk_limits	*pg;
	int				 rv;

	pg = dma_alloc(sizeof(*pg), (ISSET(flags, SCSI_NOSLEEP) ?
	    PR_NOWAIT : PR_WAITOK) | PR_ZERO);
	if (pg == NULL)
		return ENOMEM;

	if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
		rv = ENXIO;
		goto done;
	}
	rv = scsi_inquire_vpd(sc->sc_link, pg, sizeof(*pg),
	    SI_PG_DISK_LIMITS, flags);
	if (rv != 0)
		goto done;

	if (_2btol(pg->hdr.page_length) == SI_PG_DISK_LIMITS_LEN_THIN) {
		sc->params.unmap_sectors = _4btol(pg->max_unmap_lba_count);
		sc->params.unmap_descs = _4btol(pg->max_unmap_desc_count);
	} else
		rv = EOPNOTSUPP;

done:
	dma_free(pg, sizeof(*pg));
	return rv;
}

int
sd_vpd_thin(struct sd_softc *sc, int flags)
{
	struct scsi_vpd_disk_thin	*pg;
	int				 rv;

	pg = dma_alloc(sizeof(*pg), (ISSET(flags, SCSI_NOSLEEP) ?
	    PR_NOWAIT : PR_WAITOK) | PR_ZERO);
	if (pg == NULL)
		return ENOMEM;

	if (ISSET(SD_FLAGS(sc), SDF_DYING)) {
		rv = ENXIO;
		goto done;
	}
	rv = scsi_inquire_vpd(sc->sc_link, pg, sizeof(*pg),
	    SI_PG_DISK_THIN, flags);
	if (rv != 0)
		goto done;

#ifdef notyet
	if (ISSET(pg->flags, VPD_DISK_THIN_TPU))
		sc->sc_delete = sd_unmap;
	else if (ISSET(pg->flags, VPD_DISK_THIN_TPWS)) {
		sc->sc_delete = sd_write_same_16;
		sc->params.unmap_descs = 1; /* WRITE SAME 16 only does one */
	} else
		rv = EOPNOTSUPP;
#endif /* notyet */

done:
	dma_free(pg, sizeof(*pg));
	return rv;
}

int
sd_thin_params(struct sd_softc *sc, int flags)
{
	int rv;

	rv = sd_thin_pages(sc, flags);
	if (rv != 0)
		return rv;

	rv = sd_vpd_block_limits(sc, flags);
	if (rv != 0)
		return rv;

	rv = sd_vpd_thin(sc, flags);
	if (rv != 0)
		return rv;

	return 0;
}

/*
 * Fill out the disk parameter structure. Return 0 if the structure is correctly
 * filled in, otherwise return -1.
 *
 * The caller is responsible for clearing the SDEV_MEDIA_LOADED flag if the
 * structure cannot be completed.
 */
int
sd_get_parms(struct sd_softc *sc, int flags)
{
	struct disk_parms		 dp;
	struct scsi_link		*link = sc->sc_link;
	union scsi_mode_sense_buf	*buf = NULL;
	struct page_rigid_geometry	*rigid = NULL;
	struct page_flex_geometry	*flex = NULL;
	struct page_reduced_geometry	*reduced = NULL;
	u_char				*page0 = NULL;
	int				 big, err = 0;

	/*
	 * During attach there is no active context. Later refreshes hold the
	 * disk lock.
	 */
	sd_provider_invalidate(sc);
	if (ISSET(SD_FLAGS(sc), SDF_DYING))
		return -1;
	if (sd_read_cap(sc, flags) != 0)
		return -1;
	if (ISSET(SD_FLAGS(sc), SDF_DYING))
		return -1;
	if (ISSET(SD_FLAGS(sc), SDF_THIN) && sd_thin_params(sc, flags) != 0) {
		/* we don't know the unmap limits, so we can't use this shizz */
		SD_CLRFLAGS(sc, SDF_THIN);
	}

	/*
	 * Work on a copy of the values initialized by sd_read_cap() and
	 * sd_thin_params().
	 */
	if (ISSET(SD_FLAGS(sc), SDF_DYING))
		return -1;
	dp = sc->params;

	buf = dma_alloc(sizeof(*buf), PR_NOWAIT);
	if (buf == NULL)
		goto validate;

	if (ISSET(SD_FLAGS(sc), SDF_DYING))
		goto die;

	/*
	 * Ask for page 0 (vendor specific) mode sense data to find
	 * READONLY info. The only thing USB devices will ask for.
	 *
	 * page0 == NULL is a valid situation.
	 */
	err = scsi_do_mode_sense(link, 0, buf, (void **)&page0, 1,
	    flags | SCSI_SILENT, &big);
	if (ISSET(SD_FLAGS(sc), SDF_DYING))
		goto die;
	if (err == 0) {
		if (big && buf->hdr_big.dev_spec & SMH_DSP_WRITE_PROT)
			SET(link->flags, SDEV_READONLY);
		else if (!big && buf->hdr.dev_spec & SMH_DSP_WRITE_PROT)
			SET(link->flags, SDEV_READONLY);
		else
			CLR(link->flags, SDEV_READONLY);
	}

	/*
	 * Many UMASS devices choke when asked about their geometry. Most
	 * don't have a meaningful geometry anyway, so just fake it if
	 * sd_read_cap() worked.
	 */
	if (ISSET(link->flags, SDEV_UMASS) && dp.disksize > 0)
		goto validate;

	switch (link->inqdata.device & SID_TYPE) {
	case T_OPTICAL:
		/* No more information needed or available. */
		break;

	case T_RDIRECT:
		/* T_RDIRECT supports only PAGE_REDUCED_GEOMETRY (6). */
		err = scsi_do_mode_sense(link, PAGE_REDUCED_GEOMETRY, buf,
		    (void **)&reduced, sizeof(*reduced), flags | SCSI_SILENT,
		    &big);
		if (ISSET(SD_FLAGS(sc), SDF_DYING))
			goto die;
		if (err == 0) {
			scsi_parse_blkdesc(link, buf, big, NULL, NULL,
			    &dp.secsize);
			if (reduced != NULL) {
				if (dp.disksize == 0)
					dp.disksize = _5btol(reduced->sectors);
				if (dp.secsize == 0)
					dp.secsize = _2btol(reduced->bytes_s);
			}
		}
		break;

	default:
		/*
		 * NOTE: Some devices leave off the last four bytes of
		 * PAGE_RIGID_GEOMETRY and PAGE_FLEX_GEOMETRY mode sense pages.
		 * The only information in those four bytes is RPM information
		 * so accept the page. The extra bytes will be zero and RPM will
		 * end up with the default value of 3600.
		 */
		err = 0;
		if (!ISSET(link->flags, SDEV_ATAPI) ||
		    !ISSET(link->flags, SDEV_REMOVABLE))
			err = scsi_do_mode_sense(link, PAGE_RIGID_GEOMETRY, buf,
			    (void **)&rigid, sizeof(*rigid) - 4,
			    flags | SCSI_SILENT, &big);
		if (ISSET(SD_FLAGS(sc), SDF_DYING))
			goto die;
		if (err == 0) {
			scsi_parse_blkdesc(link, buf, big, NULL, NULL,
			    &dp.secsize);
			if (rigid != NULL) {
				dp.heads = rigid->nheads;
				dp.cyls = _3btol(rigid->ncyl);
				if (dp.heads * dp.cyls > 0)
					dp.sectors = dp.disksize / (dp.heads *
					    dp.cyls);
			}
		} else {
			if (ISSET(SD_FLAGS(sc), SDF_DYING))
				goto die;
			err = scsi_do_mode_sense(link, PAGE_FLEX_GEOMETRY, buf,
			    (void **)&flex, sizeof(*flex) - 4,
			    flags | SCSI_SILENT, &big);
			if (ISSET(SD_FLAGS(sc), SDF_DYING))
				goto die;
			if (err == 0) {
				scsi_parse_blkdesc(link, buf, big, NULL, NULL,
				    &dp.secsize);
				if (flex != NULL) {
					dp.sectors = flex->ph_sec_tr;
					dp.heads = flex->nheads;
					dp.cyls = _2btol(flex->ncyl);
					if (dp.secsize == 0)
						dp.secsize =
						    _2btol(flex->bytes_s);
					if (dp.disksize == 0)
						dp.disksize =
						    (u_int64_t)dp.cyls *
						    dp.heads * dp.sectors;
				}
			}
		}
		break;
	}

validate:
	if (ISSET(SD_FLAGS(sc), SDF_DYING))
		goto die;
	if (buf) {
		dma_free(buf, sizeof(*buf));
		buf = NULL;
	}

	if (dp.disksize == 0)
		return -1;

	/*
	 * Restrict secsize values to powers of two between 512 and 64k.
	 */
	switch (dp.secsize) {
	case 0:
		dp.secsize = DEV_BSIZE;
		break;
	case 0x200:	/* == 512, == DEV_BSIZE on all architectures. */
	case 0x400:
	case 0x800:
	case 0x1000:
	case 0x2000:
	case 0x4000:
	case 0x8000:
	case 0x10000:
		break;
	default:
		SC_DEBUG(sc->sc_link, SDEV_DB1,
		    ("sd_get_parms: bad secsize: %#x\n", dp.secsize));
		return -1;
	}

	/*
	 * XXX THINK ABOUT THIS!!  Using values such that sectors * heads *
	 * cyls is <= disk_size can lead to wasted space. We need a more
	 * careful calculation/validation to make everything work out
	 * optimally.
	 */
	if (dp.disksize > 0xffffffff && (dp.heads * dp.sectors) < 0xffff) {
		dp.heads = 511;
		dp.sectors = 255;
		dp.cyls = 0;
	}

	/*
	 * Use standard geometry values for anything we still don't
	 * know.
	 */
	if (dp.heads == 0)
		dp.heads = 255;
	if (dp.sectors == 0)
		dp.sectors = 63;
	if (dp.cyls == 0) {
		dp.cyls = dp.disksize / (dp.heads * dp.sectors);
		if (dp.cyls == 0) {
			/* Put everything into one cylinder. */
			dp.heads = dp.cyls = 1;
			dp.sectors = dp.disksize;
		}
	}

#ifdef SCSIDEBUG
	if (dp.disksize != (u_int64_t)dp.cyls * dp.heads * dp.sectors) {
		sc_print_addr(sc->sc_link);
		printf("disksize (%llu) != cyls (%u) * heads (%u) * "
		    "sectors/track (%u) (%llu)\n", dp.disksize, dp.cyls,
		    dp.heads, dp.sectors,
		    (u_int64_t)dp.cyls * dp.heads * dp.sectors);
	}
#endif /* SCSIDEBUG */

	sc->params = dp;
	return 0;

die:
	if (buf != NULL)
		dma_free(buf, sizeof(*buf));
	return -1;
}

int
sd_flush(struct sd_softc *sc, int flags)
{
	return sd_flush_cache(sc, flags, 0);
}

static int
sd_flush_cache(struct sd_softc *sc, int flags, int required)
{
	struct scsi_link		*link;
	struct scsi_xfer		*xs;
	struct scsi_synchronize_cache	*cmd;
	int				 error;

	if (ISSET(SD_FLAGS(sc), SDF_DYING))
		return ENXIO;
	link = sc->sc_link;

	if (ISSET(link->quirks, SDEV_NOSYNCCACHE))
		return required ? EOPNOTSUPP : 0;

	/*
	 * SYNCHRONIZE CACHE with address and length zero covers the entire
	 * disk. Legacy callers tolerate an unsupported command. A filesystem
	 * flush must report the failure.
	 */

	xs = scsi_xs_get(link, flags |
	    (required ? 0 : SCSI_IGNORE_ILLEGAL_REQUEST));
	if (xs == NULL) {
		SC_DEBUG(link, SDEV_DB1, ("cache sync failed to get xs\n"));
		return EIO;
	}

	cmd = (struct scsi_synchronize_cache *)&xs->cmd;
	cmd->opcode = SYNCHRONIZE_CACHE;

	xs->cmdlen = sizeof(*cmd);
	xs->timeout = 100000;

	/*
	 * The flag is cleared after command allocation and before the flush. A
	 * later MP write sets it again.
	 */
	if (ISSET(link->pool->flags, SCSI_IOPOOL_MPSAFE))
		SD_CLRFLAGS(sc, SDF_DIRTY);
	error = scsi_xs_sync(xs);

	scsi_xs_put(xs);

	if (error) {
		if (ISSET(link->pool->flags, SCSI_IOPOOL_MPSAFE))
			SD_SETFLAGS(sc, SDF_DIRTY);
		SC_DEBUG(link, SDEV_DB1, ("cache sync failed\n"));
	} else {
		if (!ISSET(link->pool->flags, SCSI_IOPOOL_MPSAFE))
			SD_CLRFLAGS(sc, SDF_DIRTY);
	}

	return error;
}
