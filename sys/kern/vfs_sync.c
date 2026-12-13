/*       $OpenBSD: vfs_sync.c,v 1.73 2024/10/18 05:52:32 miod Exp $  */

/*
 *  Portions of this code are:
 *
 * Copyright (c) 1989, 1993
 *	The Regents of the University of California.  All rights reserved.
 * (c) UNIX System Laboratories, Inc.
 * All or some portions of this file are derived from material licensed
 * to the University of California by American Telephone and Telegraph
 * Co. or Unix System Laboratories, Inc. and are reproduced herein with
 * the permission of UNIX System Laboratories, Inc.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the University nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * Syncer daemon
 */

#include <sys/queue.h>
#include <sys/param.h>
#include <sys/atomic.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/time.h>
#include <sys/sysctl.h>
#ifdef UPC
#include <uvm/uvm_object.h>
#include <uvm/uvm_vnode.h>
#endif

#define SYNCER_MASK (SYNCER_SLOTS - 1)
int syncdelay = 30;
static struct syncer_wheel syncer_orphans;
static unsigned int syncer_mounts;

struct proc *syncerproc;
int syncer_chan;

/*
 * It is useful to delay writes of file data and filesystem metadata
 * for tens of seconds so that quickly created and deleted files need
 * not waste disk bandwidth being created and removed. Schedule directory
 * buffers and buffers on mounted block devices sooner than file data.
 *
 * The syncer processes the work queues in round-robin order, normally
 * advancing one slot each second. Put work that needs attention soon
 * in the next slot. A delay of fifteen seconds places the vnode fifteen
 * slots beyond that one.
 */

/* A mount holds its wheel through the last mount reference. */
void
vn_syncer_wheel_init(struct syncer_wheel *wheel)
{
	u_int i;

	mtx_init(&wheel->sw_mtx, IPL_BIO);
	wheel->sw_next = 0;
	for (i = 0; i < SYNCER_SLOTS; i++)
		LIST_INIT(&wheel->sw_slot[i]);
}

void
vn_initialize_syncerd(void)
{
	vn_syncer_wheel_init(&syncer_orphans);
}

void
vn_syncer_mount_fini(struct mount *mp)
{
#ifdef DIAGNOSTIC
	u_int i;

	for (i = 0; i < SYNCER_SLOTS; i++)
		KASSERT(LIST_EMPTY(&mp->mnt_wheel.sw_slot[i]));
#endif
}

/* The buffer-list mutex keeps v_mount stable during the queue operation. */
static struct syncer_wheel *
vn_syncer_wheel(struct vnode *vp)
{
	MUTEX_ASSERT_LOCKED(&vp->v_buf_mtx);
	return (vp->v_mount != NULL ? &vp->v_mount->mnt_wheel : &syncer_orphans);
}

/*
 * Add an item to the syncer work queue.
 */
static void
vn_syncer_add_to_worklist_locked(struct syncer_wheel *wheel, struct vnode *vp,
    int delay)
{
	int slot;

	MUTEX_ASSERT_LOCKED(&wheel->sw_mtx);

	if (delay > SYNCER_SLOTS - 2)
		delay = SYNCER_SLOTS - 2;
	slot = (wheel->sw_next + delay) & SYNCER_MASK;
	if (READ_ONCE(vp->v_bioflag) & VBIOONSYNCLIST)
		LIST_REMOVE(vp, v_synclist);
	else
		atomic_setbits_int(&vp->v_bioflag, VBIOONSYNCLIST);
	LIST_INSERT_HEAD(&wheel->sw_slot[slot], vp, v_synclist);
}

void
vn_syncer_add_to_worklist(struct vnode *vp, int delay)
{
	struct syncer_wheel *wheel;

	mtx_enter(&vp->v_buf_mtx);
	wheel = vn_syncer_wheel(vp);
	mtx_enter(&wheel->sw_mtx);
	vn_syncer_add_to_worklist_locked(wheel, vp, delay);
	mtx_leave(&wheel->sw_mtx);
	mtx_leave(&vp->v_buf_mtx);
}

static void
vn_syncer_remove_from_worklist_locked(struct syncer_wheel *wheel,
    struct vnode *vp)
{
	MUTEX_ASSERT_LOCKED(&wheel->sw_mtx);

	if (READ_ONCE(vp->v_bioflag) & VBIOONSYNCLIST) {
		LIST_REMOVE(vp, v_synclist);
		atomic_clearbits_int(&vp->v_bioflag, VBIOONSYNCLIST);
	}
}

/*
 * Changing mounts puts a scheduled vnode in the next slot on the new wheel.
 * This can bring its deadline forward.
 */
void
vn_syncer_setmount(struct vnode *vp, struct mount *mp)
{
	struct syncer_wheel *wheel;
	int listed;

	mtx_enter(&vp->v_buf_mtx);
	listed = READ_ONCE(vp->v_bioflag) & VBIOONSYNCLIST;
	if (listed) {
		wheel = vn_syncer_wheel(vp);
		mtx_enter(&wheel->sw_mtx);
		vn_syncer_remove_from_worklist_locked(wheel, vp);
		mtx_leave(&wheel->sw_mtx);
	}
	vnode_interlock_enter(vp);
	vp->v_mount = mp;
	mtx_leave(&vp->v_interlock);
	if (listed) {
		wheel = vn_syncer_wheel(vp);
		mtx_enter(&wheel->sw_mtx);
		vn_syncer_add_to_worklist_locked(wheel, vp, 0);
		mtx_leave(&wheel->sw_mtx);
	}
	mtx_leave(&vp->v_buf_mtx);
}

/*
 * The buffer-list mutex protects list membership and the LOGICAL dirty count.
 * A vnode with dirty pages stays on the wheel after its last buffer becomes
 * clean. Do not take object or filesystem locks under these mutexes.
 */
int
vn_syncer_has_dirty_locked(struct vnode *vp)
{
	MUTEX_ASSERT_LOCKED(&vp->v_buf_mtx);
#ifdef UPC
	return (vp->v_numdirty != 0 || (vnode_uvm(vp) != NULL &&
	    (vp->v_syncer_dirty != 0 || vp->v_syncer_retained != 0)));
#else
	return (vp->v_numdirty != 0);
#endif
}

int
vn_syncer_has_dirty(struct vnode *vp)
{
	int dirty;

	mtx_enter(&vp->v_buf_mtx);
	dirty = vn_syncer_has_dirty_locked(vp);
	mtx_leave(&vp->v_buf_mtx);
	return (dirty);
}

/*
 * v_buf_mtx serializes changes in dirty state. A vnode already on the wheel
 * keeps its slot.
 */
void
vn_syncer_add_if_absent(struct vnode *vp, int delay)
{
	struct syncer_wheel *wheel;

	MUTEX_ASSERT_LOCKED(&vp->v_buf_mtx);

	if (READ_ONCE(vp->v_bioflag) & VBIOONSYNCLIST)
		return;

	wheel = vn_syncer_wheel(vp);
	mtx_enter(&wheel->sw_mtx);
	if ((READ_ONCE(vp->v_bioflag) & VBIOONSYNCLIST) == 0)
		vn_syncer_add_to_worklist_locked(wheel, vp, delay);
	mtx_leave(&wheel->sw_mtx);
}

void
vn_syncer_remove_if_clean(struct vnode *vp)
{
	struct syncer_wheel *wheel;

	MUTEX_ASSERT_LOCKED(&vp->v_buf_mtx);

	if ((READ_ONCE(vp->v_bioflag) & VBIOONSYNCLIST) == 0 ||
	    vn_syncer_has_dirty_locked(vp))
		return;

	wheel = vn_syncer_wheel(vp);
	mtx_enter(&wheel->sw_mtx);
	vn_syncer_remove_from_worklist_locked(wheel, vp);
	mtx_leave(&wheel->sw_mtx);
}

#ifdef UPC
/*
 * Call under the object lock when the LOGICAL dirty count changes between
 * zero and nonzero. Take v_buf_mtx before the syncer wheel mutex. Keep the
 * charge during queued or running I/O and after an error, including for wired
 * pages. The bit tracks the dirty count itself.
 */
void
vn_syncer_dirty_pages(struct vnode *vp, int dirty)
{
	KASSERT(dirty == 0 || dirty == 1);

	mtx_enter(&vp->v_buf_mtx);
	KASSERT(vp->v_syncer_dirty != (unsigned int)dirty);
	vp->v_syncer_dirty = dirty;
	if (dirty)
		vn_syncer_add_if_absent(vp, syncdelay);
	else
		vn_syncer_remove_if_clean(vp);
	mtx_leave(&vp->v_buf_mtx);
}

/*
 * The filesystem calls when its copied-output count changes between zero and
 * nonzero. Its callback lock precedes v_buf_mtx and must not acquire the object
 * lock. Dirty pages and retained output each keep the vnode on the syncer
 * wheel.
 */
void
vn_syncer_retained_output(struct vnode *vp, int dirty)
{
	KASSERT(dirty == 0 || dirty == 1);

	mtx_enter(&vp->v_buf_mtx);
	KASSERT(vp->v_syncer_retained != (unsigned int)dirty);
	WRITE_ONCE(vp->v_syncer_retained, dirty);
	if (dirty)
		vn_syncer_add_if_absent(vp, syncdelay);
	else
		vn_syncer_remove_if_clean(vp);
	mtx_leave(&vp->v_buf_mtx);
}
#endif

/*
 * Take the buffer-list mutex before the wheel mutex. Drop both before calling
 * the filesystem.
 */
static void
vn_syncer_requeue(struct syncer_wheel *wheel, struct vnode *vp,
    struct synclist *slp)
{
#ifdef DIAGNOSTIC
	int failed = 0;
#endif

	mtx_enter(&vp->v_buf_mtx);
	mtx_enter(&wheel->sw_mtx);
	if (LIST_FIRST(slp) == vp) {
#ifdef DIAGNOSTIC
		failed = !vn_syncer_has_dirty_locked(vp) && vp->v_type != VBLK;
#endif
		vn_syncer_add_to_worklist_locked(wheel, vp, syncdelay);
	}
	mtx_leave(&wheel->sw_mtx);
	mtx_leave(&vp->v_buf_mtx);
#ifdef DIAGNOSTIC
	if (failed) {
		KERNEL_LOCK();
		vprint("fsync failed", vp);
		panic("%s: fsync failed", __func__);
	}
#endif
}

/*
 * System filesystem synchronizer daemon.
 */
static void
syncer_run_wheel(struct syncer_wheel *wheel)
{
	struct proc *p = curproc;
	struct synclist *slp;
	struct vnode *vp;
	struct vget_state state;
	int error, locked;

	mtx_enter(&wheel->sw_mtx);
	slp = &wheel->sw_slot[wheel->sw_next];
	wheel->sw_next = (wheel->sw_next + 1) & SYNCER_MASK;
	mtx_leave(&wheel->sw_mtx);

	/* Refusals retry on the next pass. */
	for (;;) {
		locked = 0;
select:
		mtx_enter(&wheel->sw_mtx);
		vp = LIST_FIRST(slp);
		error = 0;
		if (vp != NULL) {
			vnode_interlock_enter(vp);

			error = vget_prepare_retained(vp,
			    LK_EXCLUSIVE | LK_NOWAIT | LK_RECURSEFAIL,
			    &state);
			mtx_leave(&vp->v_interlock);
			if (error != 0 && (locked || error != EAGAIN))
				vn_syncer_add_to_worklist_locked(wheel, vp, 0);
		}
		mtx_leave(&wheel->sw_mtx);
		if (error == EAGAIN && !locked) {
			/*
			 * A zero-reference or unsupported head has no vnode
			 * pin. The locked path takes the kernel lock and looks
			 * up the head again without using the earlier pointer.
			 */
			KERNEL_LOCK();
			locked = 1;
			goto select;
		}
		if (vp == NULL) {
			if (locked) {

				KERNEL_UNLOCK();
			}
			break;
		}
		if (error != 0) {

			if (locked)
				KERNEL_UNLOCK();
			continue;
		}
		if (vget_finish_retained(vp, &state) != 0) {

			/*
			 * On failure the caller still holds the reference and
			 * preparation pin.
			 */
			mtx_enter(&wheel->sw_mtx);
			if (LIST_FIRST(slp) == vp)
				vn_syncer_add_to_worklist_locked(wheel, vp, 0);
			mtx_leave(&wheel->sw_mtx);
			vget_abort(vp, &state);
		} else {
			if (locked && state.vg_retained) {
				KERNEL_UNLOCK();
				locked = 0;
			}

			(void)VOP_FSYNC_PREPARED(vp, p->p_ucred, p, &state);
			/* Requeue precedes the complete unlock/release tail. */
			vn_syncer_requeue(wheel, vp, slp);
			vput_retained(vp, &state);
		}
		if (locked)
			KERNEL_UNLOCK();
		/* No further vnode access after the last release. */
		sched_pause(yield);
	}
}

void
syncer_thread(void *arg)
{
	uint64_t elapsed, start;
	struct mount *mp, *next;
	uint64_t lastseq;

	KERNEL_ASSERT_LOCKED();
	KERNEL_UNLOCK();
	for (;;) {
		start = getnsecuptime();
		syncer_run_wheel(&syncer_orphans);
		/* Bound this pass at the tail that existed when it began. */
		mp = vfs_mount_next(NULL, 1);
		if (mp != NULL) {
			lastseq = mp->mnt_seq;
			vfs_mount_rele(mp);
			mp = vfs_mount_next(NULL, 0);
			while (mp != NULL && mp->mnt_seq <= lastseq) {
				syncer_run_wheel(&mp->mnt_wheel);
				next = vfs_mount_next(mp, 0);
				vfs_mount_rele(mp);
				mp = next;
			}
			if (mp != NULL)
				vfs_mount_rele(mp);
		}

		elapsed = getnsecuptime() - start;

		if (elapsed < SEC_TO_NSEC(1))
			tsleep_nsec(&syncer_chan, PPAUSE, "syncer",
			    SEC_TO_NSEC(1) - elapsed);
	}
}

/* Routine to create and manage a filesystem syncer vnode. */
int   sync_fsync(void *);
int   sync_inactive(void *);
int   sync_print(void *);

const struct vops sync_vops = {
	.vop_close	= nullop,
	.vop_fsync	= sync_fsync,
	.vop_inactive	= sync_inactive,
	.vop_reclaim	= nullop,
	.vop_lock	= nullop,
	.vop_unlock	= nullop,
	.vop_islocked	= nullop,
	.vop_print	= sync_print,

	.vop_abortop	= NULL,
	.vop_access	= NULL,
	.vop_advlock	= NULL,
	.vop_bmap	= NULL,
	.vop_bwrite	= NULL,
	.vop_create	= NULL,
	.vop_getattr	= NULL,
	.vop_ioctl	= NULL,
	.vop_link	= NULL,
	.vop_lookup	= NULL,
	.vop_mknod	= NULL,
	.vop_open	= NULL,
	.vop_pathconf	= NULL,
	.vop_read	= NULL,
	.vop_readdir	= NULL,
	.vop_readlink	= NULL,
	.vop_remove	= eopnotsupp,
	.vop_rename	= NULL,
	.vop_revoke	= NULL,
	.vop_mkdir	= NULL,
	.vop_rmdir	= NULL,
	.vop_setattr	= NULL,
	.vop_strategy	= NULL,
	.vop_symlink	= NULL,
	.vop_write	= NULL,
	.vop_kqfilter	= NULL
};

/*
 * The syncer vnode is allocated before the filesystem can change mount state.
 */
int
vfs_get_syncvnode(struct vnode **vpp)
{
	return getnewvnode(VT_VFS, NULL, &sync_vops, vpp);
}

/* The caller holds mount update or unmount serialization. */
void
vfs_set_syncvnode(struct mount *mp, struct vnode *vp)
{
	u_int delay;

	KERNEL_ASSERT_LOCKED();

	if (mp->mnt_flag & MNT_RDONLY) {
		if (mp->mnt_syncer != NULL)
			vgone(mp->mnt_syncer);
		if (vp != NULL)
			vgone(vp);
		return;
	}
	if (vp == NULL)
		return;

	KASSERT(mp->mnt_syncer == NULL && vp->v_mount == NULL);
	insmntque(vp, mp);
	vwritecount_set(vp, 1);
	vp->v_type = VNON;

	/*
	 * Place the vnode onto the syncer worklist. We attempt to
	 * scatter them about on the list so that they will go off
	 * at evenly distributed times even if all the filesystems
	 * are mounted at once.
	 */
	delay = (atomic_inc_int_nv(&syncer_mounts) * 17) & SYNCER_MASK;
	vn_syncer_add_to_worklist(vp, delay);
	mp->mnt_syncer = vp;
}

/*
 * The syncer vnode stays referenced during the unmount attempt so it can be
 * restored on failure.
 */
struct vnode *
vfs_suspend_syncvnode(struct mount *mp)
{
	struct vnode *vp = mp->mnt_syncer;

	KERNEL_ASSERT_LOCKED();

	if (vp == NULL)
		return NULL;

	mtx_enter(&vp->v_buf_mtx);
	vn_syncer_remove_if_clean(vp);
	KASSERT(!(READ_ONCE(vp->v_bioflag) & VBIOONSYNCLIST));
	mtx_leave(&vp->v_buf_mtx);

	insmntque(vp, NULL);
	mp->mnt_syncer = NULL;
	return vp;
}

/*
 * Do a lazy sync of the filesystem.
 */
int
sync_fsync(void *v)
{
	struct vop_fsync_args *ap = v;
	struct vnode *syncvp = ap->a_vp;
	struct mount *mp = syncvp->v_mount;
	int error;

	/*
	 * We only need to do something if this is a lazy evaluation.
	 */
	if (ap->a_waitfor != MNT_LAZY || mp == NULL)
		return (0);

	/*
	 * Move ourselves to the back of the sync list.
	 */
	vn_syncer_add_to_worklist(syncvp, syncdelay);

	/*
	 * Walk the list of vnodes pushing all that are dirty and
	 * not already on the sync list.
	 */
	error = vfs_busy(mp, VB_READ|VB_NOWAIT);
	if (error == 0) {
		vfs_sync_enter(mp);
		error = VFS_SYNC(mp, MNT_LAZY, 0, ap->a_cred, ap->a_p);
		vfs_sync_leave(mp);
		vfs_unbusy(mp);
	}

	return (error);
}

/*
 * The syncer vnode is no longer needed and is being decommissioned.
 */
int
sync_inactive(void *v)
{
	struct vop_inactive_args *ap = v;

	struct vnode *vp = ap->a_vp;
	struct syncer_wheel *wheel;

	if (vp->v_usecount == 0) {
		VOP_UNLOCK(vp);
		return (0);
	}

	if (vp->v_mount != NULL)
		vp->v_mount->mnt_syncer = NULL;

	mtx_enter(&vp->v_buf_mtx);
	wheel = vn_syncer_wheel(vp);
	mtx_enter(&wheel->sw_mtx);
	vn_syncer_remove_from_worklist_locked(wheel, vp);
	mtx_leave(&wheel->sw_mtx);
	mtx_leave(&vp->v_buf_mtx);

	vwritecount_set(vp, 0);
	vput(vp);

	return (0);
}

/*
 * Print out a syncer vnode.
 */
int
sync_print(void *v)
{
#if defined(DEBUG) || defined(DIAGNOSTIC) || defined(VFSLCKDEBUG)
	printf("syncer vnode\n");
#endif

	return (0);
}
