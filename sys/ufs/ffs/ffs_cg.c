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
 * Copyright (c) 1989, 1991, 1993, 1994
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
 *	@(#)ffs_vfsops.c	8.14 (Berkeley) 11/28/94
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

/* Cylinder-group locking and optional VM backing for FFS metadata. */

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

/*
 * Every mount allocates a cylinder-group lock table after validating the
 * geometry, even if the optional image and worker budget is exhausted.
 * On mounts without a backing worker, a busy buffer protects each bitmap.
 */
/*
 * Increment and decrement the current CPU's balance. A thread can migrate
 * between the two, so sum the balances modulo 2^64. Close every CPU before
 * counting outstanding operations. The live count is less than 2^64.
 *
 * When the counters are closed, take the kernel lock, cc_admission, then the
 * CPU mutex. Drop all mutexes before acquiring the kernel lock. A closer can
 * sleep while nested cleanup finishes. Vnode and mount references keep the
 * table valid through the last decrement. Drain workers and I/O before
 * freeing it.
 */
static void
ffs_cgcache_gate(struct ffs_cgcache *cc, int closed)
{
	struct ffs_cgcache_cpu *cp;
	struct cpumem_iter cmi;

	MUTEX_ASSERT_LOCKED(&cc->cc_admission);

	CPUMEM_FOREACH(cp, &cmi, cc->cc_cpus) {
		mtx_enter(&cp->ccc_mtx);
		cp->ccc_closed = closed;
		mtx_leave(&cp->ccc_mtx);
	}
}

static uint64_t
ffs_cgcache_count(struct ffs_cgcache *cc)
{
	struct ffs_cgcache_cpu *cp;
	struct cpumem_iter cmi;
	uint64_t refs = 0;

	MUTEX_ASSERT_LOCKED(&cc->cc_admission);

	CPUMEM_FOREACH(cp, &cmi, cc->cc_cpus) {
		mtx_enter(&cp->ccc_mtx);
		KASSERT(cp->ccc_closed);
		refs += cp->ccc_refs;
		mtx_leave(&cp->ccc_mtx);
	}
	return refs;
}

/*
 * Each bucket is stable while the caller can use this cache. Its mutex
 * supplies IPL_HIGH. Holds and releases may select different CPUs.
 */
static int
ffs_cgcache_tryhold(struct ffs_cgcache *cc)
{
	struct ffs_cgcache_cpu *cp;
	struct cpumem *cpus = cc->cc_cpus;
	int entered;

	cp = cpumem_enter(cpus);
	mtx_enter(&cp->ccc_mtx);
	entered = !cp->ccc_closed;
	if (entered)
		cp->ccc_refs++;
	mtx_leave(&cp->ccc_mtx);
	cpumem_leave(cpus, cp);
	return entered;
}

void
ffs_cgcache_hold(struct ufsmount *ump)
{
	struct ffs_cgcache *cc = ump->um_cgcache;
	struct ffs_cgcache_cpu *cp;
	struct cpumem *cpus;
	int held;

	KASSERT(cc != NULL);

	cpus = cc->cc_cpus;
	if (ffs_cgcache_tryhold(cc))
		return;
	held = vfs_kernel_enter();
	mtx_enter(&cc->cc_admission);
	cp = cpumem_enter(cpus);
	mtx_enter(&cp->ccc_mtx);
	cp->ccc_refs++;
	mtx_leave(&cp->ccc_mtx);
	cpumem_leave(cpus, cp);
	mtx_leave(&cc->cc_admission);
	if (held)
		KERNEL_UNLOCK();
}

void
ffs_cgcache_release(struct ufsmount *ump)
{
	struct ffs_cgcache *cc = ump->um_cgcache;
	struct ffs_cgcache_cpu *cp;
	struct cpumem *cpus = cc->cc_cpus;

	cp = cpumem_enter(cpus);
	mtx_enter(&cp->ccc_mtx);
	if (!cp->ccc_closed) {
		cp->ccc_refs--;
		mtx_leave(&cp->ccc_mtx);
		cpumem_leave(cpus, cp);
		return;
	}
	mtx_leave(&cp->ccc_mtx);
	cpumem_leave(cpus, cp);

	/* cc_admission protects the final decrement and wakeup. */
	mtx_enter(&cc->cc_admission);
	cp = cpumem_enter(cpus);
	mtx_enter(&cp->ccc_mtx);
	cp->ccc_refs--;
	mtx_leave(&cp->ccc_mtx);
	cpumem_leave(cpus, cp);
	wakeup(cc);
	mtx_leave(&cc->cc_admission);
}

void
ffs_cg_begin(struct ffs_cgcache *cc)
{
	ffs_cgcache_hold(cc->cc_ump);
}

void
ffs_cg_end(struct ffs_cgcache *cc)
{
	ffs_cgcache_release(cc->cc_ump);
}

/*
 * The operation reference keeps allocation geometry valid during the search.
 * Keep the inode locked and the indirect buffer busy. Preserve the
 * caller's kernel lock. Contended sleep locks release it in mi_switch().
 */
void
ffs_cg_policy_enter(struct inode *ip)
{
	KASSERT(rrw_status(&ip->i_lock) == RW_WRITE);
	MUTEX_ASSERT_UNLOCKED(&ip->i_mtx);
	ffs_cg_begin(ip->i_ump->um_cgcache);
}

void
ffs_cg_policy_leave(struct inode *ip)
{
	ffs_cg_end(ip->i_ump->um_cgcache);
}

/*
 * Take one recursive kernel-lock level for legacy buffer I/O. Each caller
 * must pair this with one ffs_cg_io_leave, including after an I/O error.
 * Leave releases only that level and preserves inherited nesting.
 */
void
ffs_cg_io_enter(struct ffs_cgref *ref)
{
	KASSERT(ref->cr_cache != NULL && ref->cr_entry != NULL);
	KASSERT(rw_write_held(&ref->cr_entry->ce_lock));
	MUTEX_ASSERT_UNLOCKED(&ref->cr_cache->cc_summary);
	MUTEX_ASSERT_UNLOCKED(&ref->cr_cache->cc_state);

	if (ref->cr_inode != NULL)
		MUTEX_ASSERT_UNLOCKED(&ref->cr_inode->i_mtx);

	KERNEL_LOCK();
}

void
ffs_cg_io_leave(struct ffs_cgref *ref)
{
	KASSERT(rw_write_held(&ref->cr_entry->ce_lock));
	MUTEX_ASSERT_UNLOCKED(&ref->cr_cache->cc_summary);
	MUTEX_ASSERT_UNLOCKED(&ref->cr_cache->cc_state);

	if (ref->cr_inode != NULL)
		MUTEX_ASSERT_UNLOCKED(&ref->cr_inode->i_mtx);
	KERNEL_ASSERT_LOCKED();

	KERNEL_UNLOCK();
}

void
ffs_cg_summary_enter(struct ufsmount *ump)
{
	if (ump->um_cgcache != NULL)
		mtx_enter(&ump->um_cgcache->cc_summary);
}

void
ffs_cg_summary_leave(struct ufsmount *ump)
{
	if (ump->um_cgcache != NULL)
		mtx_leave(&ump->um_cgcache->cc_summary);
}

void
ffs_cg_state_enter(struct ufsmount *ump)
{
	if (ump->um_cgcache != NULL)
		mtx_enter(&ump->um_cgcache->cc_state);
}

void
ffs_cg_state_leave(struct ufsmount *ump)
{
	if (ump->um_cgcache != NULL)
		mtx_leave(&ump->um_cgcache->cc_state);
}

/* Superblock setup can run before the cylinder-group table exists. */
uint64_t
ffs_cg_generation(struct ufsmount *ump)
{
	if (ump->um_cgcache == NULL)
		return 0;
	MUTEX_ASSERT_LOCKED(&ump->um_cgcache->cc_state);
	return ump->um_cgcache->cc_generation;
}

static void
ffs_cg_changed(struct ffs_cgcache *cc)
{
	mtx_enter(&cc->cc_state);
	KASSERT(cc->cc_generation != UINT64_MAX);
	cc->cc_generation++;
	cc->cc_ump->um_fs->fs_fmod = 1;
	mtx_leave(&cc->cc_state);
}

int
ffs_cgcache_init(struct ufsmount *ump)
{
	struct ffs_cgcache *cc;
	struct ffs_cgcache_cpu *cp;
	struct cpumem_iter cmi;
	struct fs *fs = ump->um_fs;
	size_t maxgroups;
	u_int i;

	KERNEL_ASSERT_LOCKED();
	KASSERT(ump->um_cgcache == NULL);

	maxgroups = (SIZE_MAX - PAGE_MASK - round_page(sizeof(*cc))) /
	    sizeof(struct ffs_cgentry);
	if (fs->fs_ncg == 0 || fs->fs_cgsize <= 0 ||
	    fs->fs_cgsize > MAXBSIZE || (uint64_t)fs->fs_ncg > maxgroups)
		return EINVAL;

	/*
	 * A wait for the mount's table allocation holds no cylinder-group
	 * lock.
	 */
	cc = malloc(sizeof(*cc), M_UFSMNT, M_WAITOK | M_ZERO);
	if (cc == NULL)
		return ENOMEM;
	cc->cc_entries = mallocarray(fs->fs_ncg,
	    sizeof(*cc->cc_entries), M_UFSMNT, M_WAITOK | M_ZERO);
	if (cc->cc_entries == NULL) {
		free(cc, M_UFSMNT, sizeof(*cc));
		return ENOMEM;
	}
	cc->cc_ump = ump;
	mtx_init(&cc->cc_summary, IPL_NONE);
	mtx_init(&cc->cc_state, IPL_NONE);
	mtx_init(&cc->cc_admission, IPL_NONE);
	cc->cc_cpus = cpumem_malloc(sizeof(*cp), M_UFSMNT);
	CPUMEM_FOREACH(cp, &cmi, cc->cc_cpus)
		mtx_init(&cp->ccc_mtx, IPL_HIGH);
	for (i = 0; i < fs->fs_ncg; i++) {
		rw_init(&cc->cc_entries[i].ce_lock, "ffscg");
#ifdef UPC
		rw_init(&cc->cc_entries[i].ce_write, "ffscgwrite");
#endif
	}
	ump->um_cgcache = cc;
#ifdef UPC
	ffs_cg_backing_init(cc);
#endif
	return 0;
}

void
ffs_cgcache_block(struct mount *mp)
{
	struct ffs_cgcache *cc = VFSTOUFS(mp)->um_cgcache;
	struct ffs_cgcache_cpu *cp;
	struct cpumem_iter cmi;

	KERNEL_ASSERT_LOCKED();

	if (cc == NULL)
		return;
	mtx_enter(&cc->cc_admission);
	KASSERT(cc->cc_blocks != UINT_MAX);
	if (cc->cc_blocks++ == 0)
		ffs_cgcache_gate(cc, 1);
	while (ffs_cgcache_count(cc) != 0)
		msleep_nsec(cc, &cc->cc_admission, PRIBIO,
		    "ffscgjoin", INFSLP);

	/* The count stays zero while cc_admission is held. */
	CPUMEM_FOREACH(cp, &cmi, cc->cc_cpus) {
		mtx_enter(&cp->ccc_mtx);
		cp->ccc_refs = 0;
		mtx_leave(&cp->ccc_mtx);
	}
	mtx_leave(&cc->cc_admission);
}

void
ffs_cgcache_unblock(struct mount *mp)
{
	struct ffs_cgcache *cc = VFSTOUFS(mp)->um_cgcache;

	KERNEL_ASSERT_LOCKED();

	if (cc == NULL)
		return;
	mtx_enter(&cc->cc_admission);
	KASSERT(cc->cc_blocks != 0);
	if (--cc->cc_blocks == 0)
		ffs_cgcache_gate(cc, 0);
	mtx_leave(&cc->cc_admission);
}

/* The final caller has joined all vnodes and physical snapshot I/O. */
void
ffs_cgcache_destroy(struct ufsmount *ump, int discard)
{
	struct ffs_cgcache *cc = ump->um_cgcache;
	struct ffs_cgentry *ce;
	u_int i;
#ifdef UPC
	u_int lost = 0;
#endif

	KERNEL_ASSERT_LOCKED();
	if (cc == NULL)
		return;

	ffs_cgcache_stop(ump);
	mtx_enter(&cc->cc_admission);

	/*
	 * A failed mount also blocks new operations before counting the
	 * remaining references.
	 */
	ffs_cgcache_gate(cc, 1);
	KASSERT(ffs_cgcache_count(cc) == 0);
	mtx_leave(&cc->cc_admission);

	for (i = 0; i < ump->um_fs->fs_ncg; i++) {
		ce = &cc->cc_entries[i];
		rw_enter_write(&ce->ce_lock);
#ifdef UPC
		if (ce->ce_dirty != 0) {
			KASSERT(discard);
			lost++;
		}
		ffs_cg_storage_drop(cc, ce, discard);
#endif
		rw_exit_write(&ce->ce_lock);
	}
#ifdef UPC
	if (lost != 0)
		printf("%s: revoked device: discarding %u dirty cylinder groups "
		    "after worker drain (write failures %llu)\n",
		    ump->um_fs->fs_fsmnt, lost,
		    (unsigned long long)cc->cc_errors);
	KASSERT(cc->cc_bytes == 0);
	ffs_cg_budget_put(cc->cc_worker_bytes);
#endif

	free(cc->cc_entries, M_UFSMNT,
	    ump->um_fs->fs_ncg * sizeof(*cc->cc_entries));
	cpumem_free(cc->cc_cpus, M_UFSMNT, sizeof(struct ffs_cgcache_cpu));
	ump->um_cgcache = NULL;
	free(cc, M_UFSMNT, sizeof(*cc));
}

/*
 * Success returns one exclusively locked cylinder group. Both success
 * and failure preserve the caller's kernel-lock state.
 */
static int
ffs_cg_acquire(struct ufsmount *ump, u_int cg, struct vnode *owner,
    int badmagic, int create, struct ffs_cgref *ref)
{
	struct ffs_cgcache *cc = ump->um_cgcache;
	struct fs *fs = ump->um_fs;
	struct buf *bp;
	int error;
#ifdef UPC
	struct ffs_cgentry *ce;
	size_t bytes = 0;
	struct uvm_pc_backing *storage = NULL;
#endif

	memset(ref, 0, sizeof(*ref));
	KASSERT(cc != NULL);
	if (cg >= fs->fs_ncg)
		return badmagic;

	ref->cr_cache = cc;
	ref->cr_inode = owner == NULL ? NULL : VTOI(owner);
	ffs_cg_begin(cc);
#ifdef UPC
	/*
	 * A mount without a backing worker uses the busy disk buffer for
	 * every access to this bitmap. Reading it may lock a backing vnode.
	 */
	if (cc->cc_worker_bytes == 0)
		goto read;
	ref->cr_entry = ce = &cc->cc_entries[cg];
	rw_enter_write(&ce->ce_lock);
	if (ce->ce_backing != NULL &&
	    uvm_pc_backing_valid(ce->ce_backing)) {
		if (!uvm_pc_backing_get(ce->ce_backing, 0, fs->fs_cgsize,
		    &ref->cr_view))
			panic("ffs_cg_get: incomplete resident backing");
		ref->cr_cg = ref->cr_view.uv_data;
		return 0;
	}

	if (ce->ce_backing != NULL) {
		if (ce->ce_dirty)
			panic("ffs_cg_get: incomplete dirty backing");
		ffs_cg_io_enter(ref);
		error = ffs_cg_refill(cc, ce, cg, owner, badmagic);
		ffs_cg_io_leave(ref);
		if (error != 0)
			goto fail;
		if (ce->ce_backing == NULL)
			goto read;
		if (!uvm_pc_backing_get(ce->ce_backing, 0, fs->fs_cgsize,
		    &ref->cr_view))
			panic("ffs_cg_get: incomplete refilled backing");
		ref->cr_cg = ref->cr_view.uv_data;
		return 0;
	}

	bytes = uvm_pc_backing_charge(fs->fs_cgsize);

	/*
	 * The allocation for the private copy includes its optional storage
	 * charge.
	 */
	if (create && READ_ONCE(cc->cc_started) && !READ_ONCE(cc->cc_dead) &&
	    bytes <= cc->cc_image_limit) {
		ffs_cg_io_enter(ref);
		if (cc->cc_started && !READ_ONCE(cc->cc_dead) &&
		    cc->cc_bytes <= cc->cc_image_limit - bytes &&
		    ffs_cg_budget_take(bytes)) {
			storage = uvm_pc_backing_alloc(fs->fs_cgsize, &ce->ce_lock);
			if (storage != NULL)
				cc->cc_bytes += bytes;
			else
				ffs_cg_budget_put(bytes);
		}
		ffs_cg_io_leave(ref);
	}

read:
#endif
	error = bread(ump->um_devvp,
	    fsbtodb(fs, cgtod(fs, cg)), fs->fs_cgsize, &bp);
	if (bp->b_resid != 0) {
		if (error == 0)
			error = EIO;
		if (!(bp->b_flags & B_DELWRI))
			bp->b_flags |= B_INVAL;
	}
	if (error == 0 && !cg_chkmagic((struct cg *)bp->b_data))
		error = badmagic;
	if (error != 0) {
		brelse(bp);
		goto fail;
	}
#ifdef UPC
	if (storage != NULL) {
		ffs_cg_io_enter(ref);
		uvm_pc_backing_import(storage, bp->b_data,
		    (bp->b_flags & B_DELWRI) != 0);
		ffs_cg_io_leave(ref);
		ce->ce_backing = storage;
		/*
		 * BUSY joined old I/O. Transfer any unsent delayed authority.
		 */
		if (bp->b_flags & B_DELWRI) {
			KASSERT(ce->ce_gen != UINT64_MAX);
			ce->ce_gen++;
			WRITE_ONCE(*(u_int *)&ce->ce_dirty, 1);
			ffs_cg_changed(cc);
		}
		bp->b_flags |= B_INVAL;
		brelse(bp);
		if (!uvm_pc_backing_get(storage, 0, fs->fs_cgsize, &ref->cr_view))
			panic("ffs_cg_get: incomplete imported backing");
		ref->cr_cg = ref->cr_view.uv_data;
		return 0;
	}
#endif

	ref->cr_bp = bp;
	ref->cr_cg = (struct cg *)bp->b_data;
	return 0;

fail:
#ifdef UPC
	if (storage != NULL) {
		ffs_cg_io_enter(ref);
		cc->cc_bytes -= bytes;
		ffs_cg_budget_put(bytes);
		uvm_pc_backing_free(storage, 0);
		ffs_cg_io_leave(ref);
	}
#endif
	if (ref->cr_entry != NULL)
		rw_exit_write(&ref->cr_entry->ce_lock);
	ffs_cg_end(cc);
	memset(ref, 0, sizeof(*ref));
	return error;
}

static void
ffs_cg_release(struct ffs_cgref *ref, int dirty)
{
	struct ffs_cgcache *cc = ref->cr_cache;
	struct ffs_cgentry *ce = ref->cr_entry;

	KASSERT(ce == NULL || rw_write_held(&ce->ce_lock));

	if (dirty)
		ffs_cg_changed(cc);
#ifdef UPC
	if (ref->cr_view.uv_backing != NULL) {
		KASSERT(ref->cr_view.uv_backing == ce->ce_backing);
		KASSERT(ref->cr_bp == NULL);
		if (dirty) {
			KASSERT(ce->ce_gen != UINT64_MAX);
			ce->ce_gen++;
			WRITE_ONCE(*(u_int *)&ce->ce_dirty, 1);
		}
		uvm_pc_backing_put(&ref->cr_view, dirty);
	} else
#endif
	{
		KASSERT(ref->cr_bp != NULL);
		if (dirty)
			bdwrite(ref->cr_bp);
		else
			brelse(ref->cr_bp);
	}

	if (ce != NULL)
		rw_exit_write(&ce->ce_lock);
	ffs_cg_end(cc);
	memset(ref, 0, sizeof(*ref));
}

int
ffs_cg_get(struct inode *ip, u_int cg, struct ffs_cgref *ref)
{
	MUTEX_ASSERT_UNLOCKED(&ip->i_mtx);
	return ffs_cg_acquire(ip->i_ump, cg, ITOV(ip), EIO, 1, ref);
}

void
ffs_cg_put(struct inode *ip, struct ffs_cgref *ref, int dirty)
{
	KASSERT(ip->i_ump->um_cgcache == ref->cr_cache);
	MUTEX_ASSERT_UNLOCKED(&ip->i_mtx);
	ffs_cg_release(ref, dirty);
}

int
ffs_cg_inited(struct ufsmount *ump, u_int cg, u_int32_t *inited)
{
	struct ffs_cgref ref;
	int error;

	error = ffs_cg_acquire(ump, cg, NULL, ESTALE, 0, &ref);
	if (error != 0)
		return error;
	*inited = ref.cr_cg->cg_initediblk;
	ffs_cg_release(&ref, 0);
	return 0;
}
