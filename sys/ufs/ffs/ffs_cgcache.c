/*
 * Copyright (c) 2002 Networks Associates Technology, Inc.
 * All rights reserved.
 *
 * This software was developed for the FreeBSD Project by Marshall
 * Kirk McKusick and Network Associates Laboratories, the Security
 * Research Division of Network Associates, Inc. under DARPA/SPAWAR
 * contract N66001-01-C-8035 ("CBOSS"), as part of the DARPA CHATS
 * research program.
 *
 * Copyright (c) 1982, 1986, 1989, 1993
 *	The Regents of the University of California.  All rights reserved.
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
 *
 *	@(#)ffs_alloc.c	8.11 (Berkeley) 10/27/94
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

/* VM backing for FFS cylinder groups. */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/mutex.h>
#include <sys/percpu.h>
#include <sys/rwlock.h>
#include <sys/task.h>
#include <sys/timeout.h>
#include <sys/vnode.h>
#ifdef MULTIPROCESSOR
#include <sys/mplock.h>
#endif
#include <ufs/ufs/quota.h>
#include <ufs/ufs/inode.h>
#include <ufs/ufs/ufsmount.h>
#include <ufs/ffs/fs.h>
#include <ufs/ffs/ffs_cgcache.h>
#include <uvm/uvm_extern.h>

#include <ufs/ffs/ffs_cgvar.h>

#define FFS_CG_IMAGE_MAX (32U * 1024 * 1024)
#define FFS_CG_WAVE 16

static size_t ffs_cg_budget_used;

static size_t
ffs_cg_budget_limit(void)
{
	uint64_t memory = (uint64_t)uvmexp.npages * PAGE_SIZE / 64;

	return MIN(memory, (uint64_t)VM_KERNEL_SPACE_SIZE / 256);
}

int
ffs_cg_budget_take(size_t bytes)
{
	size_t limit = ffs_cg_budget_limit();

	KERNEL_ASSERT_LOCKED();
	KASSERT((bytes & PAGE_MASK) == 0);
	KASSERT(ffs_cg_budget_used <= limit);

	if (bytes > limit - ffs_cg_budget_used)
		return 0;
	ffs_cg_budget_used += bytes;
	return 1;
}

void
ffs_cg_budget_put(size_t bytes)
{
	KERNEL_ASSERT_LOCKED();
	KASSERT((bytes & PAGE_MASK) == 0 && bytes <= ffs_cg_budget_used);
	ffs_cg_budget_used -= bytes;
}

static void ffs_cg_tick(void *);
static void ffs_cg_worker(void *);
static int ffs_cg_write(struct ffs_cgcache *, u_int);

void
ffs_cg_backing_init(struct ffs_cgcache *cc)
{
	struct ufsmount *ump = cc->cc_ump;
	size_t worker, limit;

	mtx_init(&cc->cc_gate_mtx, IPL_BIO);

	/*
	 * The mount prepares optional backing when it creates the table.
	 * Mounts without an eligible provider use busy disk buffers.
	 */
	if (!bio_provider_pageio(ump->um_mountp->mnt_io_provider))
		return;
	limit = ffs_cg_budget_limit();
	cc->cc_image_limit = MIN(FFS_CG_IMAGE_MAX, limit - limit / 3);
	worker = round_page(USPACE) + PAGE_SIZE;
	if (!ffs_cg_budget_take(worker))
		return;

	/* Storage recovery must not depend on the queue running this writer. */
	cc->cc_taskq = taskq_create("ffscg", 1, IPL_BIO, TASKQ_REQUIRED);
	if (cc->cc_taskq == NULL) {
		ffs_cg_budget_put(worker);
		return;
	}
	cc->cc_worker_bytes = worker;
	task_set(&cc->cc_task, ffs_cg_worker, cc);
	timeout_set(&cc->cc_timeout, ffs_cg_tick, cc);

	/* Enable VM backing after the first writeback pass starts. */
	timeout_add_sec(&cc->cc_timeout, 1);
}

void
ffs_cgcache_stop(struct ufsmount *ump)
{
	struct ffs_cgcache *cc = ump->um_cgcache;

	KERNEL_ASSERT_LOCKED();

	if (cc == NULL)
		return;
	mtx_enter(&cc->cc_gate_mtx);
	WRITE_ONCE(cc->cc_dead, 1);
	mtx_leave(&cc->cc_gate_mtx);
	if (cc->cc_taskq == NULL)
		return;
	timeout_del_barrier(&cc->cc_timeout);
	task_del(cc->cc_taskq, &cc->cc_task);
	taskq_destroy(cc->cc_taskq);
	cc->cc_taskq = NULL;
}

/* Called with the kernel lock and ce_lock held for writing. */
void
ffs_cg_storage_drop(struct ffs_cgcache *cc, struct ffs_cgentry *ce,
    int discard)
{
	size_t bytes;

	KERNEL_ASSERT_LOCKED();
	KASSERT(rw_write_held(&ce->ce_lock));

	if (ce->ce_backing == NULL)
		return;
	bytes = uvm_pc_backing_charge(cc->cc_ump->um_fs->fs_cgsize);
	uvm_pc_backing_free(ce->ce_backing, discard);
	ce->ce_backing = NULL;
	KASSERT(cc->cc_bytes >= bytes);
	cc->cc_bytes -= bytes;
	ffs_cg_budget_put(bytes);
}
struct ffs_cgfill {
	struct ufsmount *cf_ump;
	struct vnode *cf_vp;
	u_int cf_cg;
	int cf_error;
	int cf_badmagic;
};

/* Only missing runs require reads. Pages already resident stay in place. */
static int
ffs_cg_read_missing(void *cookie, size_t offset, void *data, size_t len)
{
	struct ffs_cgfill *fill = cookie;
	struct fs *fs = fill->cf_ump->um_fs;
	struct buf *bp;
	int error;

	KASSERT((offset & (DEV_BSIZE - 1)) == 0 && len != 0 &&
	    len <= fs->fs_cgsize && offset <= fs->fs_cgsize - len);

	error = bread(fill->cf_ump->um_devvp,
	    fsbtodb(fs, cgtod(fs, fill->cf_cg)) + btodb(offset), len, &bp);
	if (error == 0 && (bp->b_resid != 0 || (bp->b_flags & B_DELWRI)))
		error = EIO;
	if (error == 0 && offset == 0 && !cg_chkmagic((struct cg *)bp->b_data))
		error = fill->cf_badmagic;
	if (error == 0)
		memcpy(data, bp->b_data, len);
	if (!(bp->b_flags & B_DELWRI))
		bp->b_flags |= B_INVAL;
	brelse(bp);
	fill->cf_error = error;
	return error;
}

int
ffs_cg_refill(struct ffs_cgcache *cc, struct ffs_cgentry *ce, u_int cg,
    struct vnode *vp, int badmagic)
{
	struct ffs_cgfill fill;
	int error;

	KERNEL_ASSERT_LOCKED();
	KASSERT(rw_write_held(&ce->ce_lock) && ce->ce_backing != NULL);
	KASSERT(!ce->ce_dirty && ce->ce_error == 0 && ce->ce_gen == ce->ce_done);

	fill.cf_ump = cc->cc_ump;
	fill.cf_vp = vp;
	fill.cf_cg = cg;
	fill.cf_error = 0;
	fill.cf_badmagic = badmagic;
	error = uvm_pc_backing_refill(ce->ce_backing, ffs_cg_read_missing, &fill);
	if (error == ENOMEM && fill.cf_error == 0) {
		/*
		 * Optional VM failure drops backing only if it is clean
		 * and idle.
		 */
		ffs_cg_storage_drop(cc, ce, 0);
		return 0;
	}
	return error;
}

static void
ffs_cg_tick(void *arg)
{
	struct ffs_cgcache *cc = arg;

	mtx_enter(&cc->cc_gate_mtx);
	if (!READ_ONCE(cc->cc_dead)) {
		task_add(cc->cc_taskq, &cc->cc_task);
		timeout_add_sec(&cc->cc_timeout, 1);
	}
	mtx_leave(&cc->cc_gate_mtx);
}

static void
ffs_cg_worker(void *arg)
{
	struct ffs_cgcache *cc = arg;
	u_int i, n = cc->cc_ump->um_fs->fs_ncg, done = 0;

	KERNEL_ASSERT_LOCKED();

	if (READ_ONCE(cc->cc_dead))
		return;
	WRITE_ONCE(cc->cc_started, 1);
	for (i = 0; i < n && done < FFS_CG_WAVE; i++) {
		u_int cg = cc->cc_cursor++ % n;

		if (!READ_ONCE(*(const u_int *)&cc->cc_entries[cg].ce_dirty))
			continue;
		(void)ffs_cg_write(cc, cg);
		done++;
	}
}

/* One immutable snapshot at a time (later generations remain dirty). */
static int
ffs_cg_write(struct ffs_cgcache *cc, u_int cg)
{
	struct ufsmount *ump = cc->cc_ump;
	struct fs *fs = ump->um_fs;
	struct ffs_cgentry *ce = &cc->cc_entries[cg];
	struct buf *bp;
	struct uvm_pc_view view;
	uint64_t goal, submitted, errors;
	int error, held;
	static const struct timeval interval = { 60, 0 };

	ffs_cg_begin(cc);
	rw_enter_read(&ce->ce_lock);
	goal = ce->ce_gen;
	rw_exit_read(&ce->ce_lock);
	rw_enter_write(&ce->ce_write);
	rw_enter_read(&ce->ce_lock);
	if (ce->ce_backing == NULL || ce->ce_done >= goal || goal > ce->ce_gen) {
		rw_exit_read(&ce->ce_lock);
		rw_exit_write(&ce->ce_write);
		ffs_cg_end(cc);
		return 0;
	}
	rw_exit_read(&ce->ce_lock);

	/* Drop ce_lock before waiting for the physical buffer. */
	bp = getblk(ump->um_devvp, fsbtodb(fs, cgtod(fs, cg)),
	    fs->fs_cgsize, 0, INFSLP);
	rw_enter_write(&ce->ce_lock);
	if (!uvm_pc_backing_snapshot(ce->ce_backing, 0, fs->fs_cgsize, &view))
		panic("ffs_cg_write: incomplete dirty backing");
	memcpy(bp->b_data, view.uv_data, fs->fs_cgsize);
	uvm_pc_backing_put(&view, 0);
	submitted = ce->ce_gen;
	rw_exit_write(&ce->ce_lock);
	bp->b_flags |= B_NOCACHE;
	error = bwrite(bp);
	rw_enter_write(&ce->ce_lock);
	ce->ce_error = error;
	mtx_enter(&cc->cc_gate_mtx);
	if (error != 0 && cc->cc_errors != UINT64_MAX)
		cc->cc_errors++;
	errors = cc->cc_errors;
	mtx_leave(&cc->cc_gate_mtx);
	if (error == 0) {
		ce->ce_done = submitted;
		if (ce->ce_gen == submitted) {
			uvm_pc_backing_clean(ce->ce_backing);
			WRITE_ONCE(*(u_int *)&ce->ce_dirty, 0);
		}
	}
	rw_exit_write(&ce->ce_lock);
	rw_exit_write(&ce->ce_write);
	ffs_cg_end(cc);

	/* Failed dirty authority survives the narrow diagnostic service. */
	if (error != 0) {
		held = vfs_kernel_enter();
		if (ratecheck(&cc->cc_last_error, &interval))
			printf("%s: cg %u metadata write error %d, retained dirty "
			    "(failures %llu)\n", fs->fs_fsmnt, cg, error,
			    (unsigned long long)errors);
		if (held)
			KERNEL_UNLOCK();
	}
	return error;
}

int
ffs_cgcache_sync(struct ufsmount *ump, int waitfor)
{
	struct ffs_cgcache *cc = ump->um_cgcache;
	u_int i;
	int error, allerror = 0;

	if (cc == NULL)
		return 0;
	ffs_cgcache_hold(ump);
	if (waitfor != MNT_WAIT) {
		if (cc->cc_taskq != NULL)
			task_add(cc->cc_taskq, &cc->cc_task);
		ffs_cgcache_release(ump);
		return 0;
	}
	for (i = 0; i < ump->um_fs->fs_ncg; i++) {
		if (!READ_ONCE(*(const u_int *)&cc->cc_entries[i].ce_dirty))
			continue;
		error = ffs_cg_write(cc, i);
		if (error != 0)
			allerror = error;
	}
	ffs_cgcache_release(ump);
	return allerror;
}

int
ffs_cgcache_reset(struct ufsmount *ump)
{
	struct ffs_cgcache *cc = ump->um_cgcache;
	struct ffs_cgentry *ce;
	u_int i;

	KERNEL_ASSERT_LOCKED();

	if (cc == NULL)
		return 0;
	mtx_enter(&cc->cc_admission);
	KASSERT(cc->cc_blocks != 0);
	mtx_leave(&cc->cc_admission);
	ffs_cg_begin(cc);
	for (i = 0; i < ump->um_fs->fs_ncg; i++) {
		ce = &cc->cc_entries[i];
		rw_enter_write(&ce->ce_write);
		rw_enter_write(&ce->ce_lock);
		if (ce->ce_dirty) {
			rw_exit_write(&ce->ce_lock);
			rw_exit_write(&ce->ce_write);
			ffs_cg_end(cc);
			return EBUSY;
		}
		ffs_cg_storage_drop(cc, ce, 0);
		ce->ce_gen = ce->ce_done = 0;
		ce->ce_error = 0;
		rw_exit_write(&ce->ce_lock);
		rw_exit_write(&ce->ce_write);
	}
	ffs_cg_end(cc);
	return 0;
}
