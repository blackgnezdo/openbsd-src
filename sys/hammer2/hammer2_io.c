/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 2022-2023 Tomohiro Kusumi <tkusumi@netbsd.org>
 * Copyright (c) 2013-2023 The DragonFly Project.  All rights reserved.
 *
 * This code is derived from software contributed to The DragonFly Project
 * by Matthew Dillon <dillon@dragonflybsd.org>
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 * 3. Neither the name of The DragonFly Project nor the names of its
 *    contributors may be used to endorse or promote products derived
 *    from this software without specific, prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE
 * COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT
 * OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include "hammer2.h"

#define HAMMER2_DOP_READ	1
#define HAMMER2_DOP_NEW		2
#define HAMMER2_DOP_NEWNZ	3
#define HAMMER2_DOP_READQ	4

/*
 * A device block can be larger than the allocations used by individual
 * chains. Taking the entire block exclusively for the duration of each
 * chain lock could deadlock a thread that needs two chains in the same
 * block. Share the block and let each chain lock protect its own bytes.
 */
static void hammer2_io_hash_cleanup(hammer2_dev_t *, int);
static int hammer2_io_submit(hammer2_io_t *);

void
hammer2_io_hash_init(hammer2_dev_t *hmp)
{
	hammer2_io_hash_t *hash;
	int i;

	mtx_init(&hmp->alloc_mtx, IPL_NONE);
	mtx_init(&hmp->dedup_mtx, IPL_NONE);
	hmp->wsync = hammer2_wsync_alloc();
	for (i = 0; i < HAMMER2_IOHASH_SIZE; ++i) {
		hash = &hmp->iohash[i];
		hammer2_spin_init(&hash->spin, "h2dev_io");
	}
}

void
hammer2_io_hash_destroy(hammer2_dev_t *hmp)
{
	hammer2_io_hash_t *hash;
	int i;

	for (i = 0; i < HAMMER2_IOHASH_SIZE; ++i) {
		hash = &hmp->iohash[i];
		hammer2_spin_destroy(&hash->spin);
	}
	hammer2_wsync_drop(hmp->wsync);
	hmp->wsync = NULL;
}

static inline hammer2_io_hash_t *
hammer2_io_hash(hammer2_dev_t *hmp, hammer2_off_t pbase)
{
	return (&hmp->iohash[(pbase >> HAMMER2_PBUFRADIX) & HAMMER2_IOHASH_MASK]);
}

/* The caller holds diolk so the chain cannot drop its DIO reference. */
void
hammer2_io_ref(hammer2_io_t *dio)
{
	hammer2_io_hash_t *hash = hammer2_io_hash(dio->hmp, dio->pbase);

	hammer2_spin_ex(&hash->spin);
	KASSERT(dio->refs != 0 && dio->refs != UINT_MAX);
	dio->refs++;
	hammer2_spin_unex(&hash->spin);
}

/*
 * Return the locked DIO corresponding to the data offset and radix.
 * If createit is clear, return NULL when the block is absent.
 *
 * Take a reference to prevent destruction before dropping the bucket
 * lock and waiting for the DIO lock. Other blocks in the bucket remain
 * accessible during a disk transfer.
 */
static hammer2_io_t *
hammer2_io_alloc(hammer2_dev_t *hmp, hammer2_off_t data_off, uint8_t btype,
    int createit)
{
	hammer2_volume_t *vol;
	hammer2_io_hash_t *hash;
	hammer2_io_t *dio, *newdio = NULL;
	hammer2_off_t lbase, pbase, pmask;
	int lsize, psize;

	psize = HAMMER2_PBUFSIZE;
	pmask = ~(hammer2_off_t)(psize - 1);
	/* The radix is on-disk data: reject it before using it as a shift count. */
	if ((int)(data_off & HAMMER2_OFF_MASK_RADIX) > HAMMER2_PBUFRADIX)
		hpanic("illegal radix: %016llx", (long long)data_off);
	if ((int)(data_off & HAMMER2_OFF_MASK_RADIX))
		lsize = 1 << (int)(data_off & HAMMER2_OFF_MASK_RADIX);
	else
		lsize = 0;
	lbase = data_off & ~HAMMER2_OFF_MASK_RADIX;
	pbase = lbase & pmask;

	if (pbase == 0 || ((lbase + lsize - 1) & pmask) != pbase)
		hpanic("illegal base: %016llx %016llx+%08x / %016llx",
		    (long long)pbase, (long long)lbase, lsize,
		    (long long)pmask);

	hash = hammer2_io_hash(hmp, pbase);
again:
	/* Another thread may have entered this block while we allocated it. */
	hammer2_spin_ex(&hash->spin);
	for (dio = hash->base; dio != NULL; dio = dio->next) {
		if (dio->pbase == pbase)
			break;
	}
	if (dio == NULL && newdio != NULL) {
		dio = newdio;
		newdio = NULL;
		dio->next = hash->base;
		hash->base = dio;
		atomic_add_int(&hammer2_count_dio_allocated, 1);
	} else if (dio == NULL) {
		hammer2_spin_unex(&hash->spin);
		if (!createit)
			return (NULL);
		vol = hammer2_get_volume(hmp, pbase);
		newdio = hmalloc(sizeof(*newdio), M_HAMMER2, M_WAITOK | M_ZERO);
		newdio->hmp = hmp;
		newdio->dev = vol->dev;
		newdio->dbase = vol->offset;
		KKASSERT((newdio->dbase & HAMMER2_FREEMAP_LEVEL1_MASK) == 0);
		newdio->pbase = pbase;
		newdio->psize = psize;
		newdio->btype = btype;
		hammer2_mtx_init(&newdio->lock, "h2io");
		rw_init(&newdio->page_lock, "h2pages");
		goto again;
	} else if (dio->refs == 0)
		atomic_add_int(&hmp->iofree_count, -1);
	KASSERT(dio->refs != UINT_MAX);
	dio->refs++;
	hammer2_spin_unex(&hash->spin);
	if (newdio != NULL) {
		hammer2_mtx_destroy(&newdio->lock);
		hfree(newdio, M_HAMMER2, sizeof(*newdio));
	}
	hammer2_mtx_ex(&dio->lock);
	return (dio);
}

static void
hammer2_io_free_pages(hammer2_io_t *dio, int discard)
{
	int held;

	if (dio->backing == NULL)
		return;
	KASSERT(dio->data == NULL);
	held = vfs_kernel_enter();
	rw_enter_write(&dio->page_lock);
	uvm_pc_backing_free(dio->backing, discard);
	dio->backing = NULL;
	rw_exit_write(&dio->page_lock);
	if (held)
		KERNEL_UNLOCK();
}

static int
hammer2_io_alloc_pages(hammer2_io_t *dio)
{
	int held;

	held = vfs_kernel_enter();
	rw_enter_write(&dio->page_lock);
	dio->backing = uvm_pc_backing_alloc_wait(dio->psize, &dio->page_lock);
	if (dio->backing != NULL) {
		dio->data = uvm_pc_backing_hold(dio->backing);
		KASSERT(dio->data != NULL);
	}
	rw_exit_write(&dio->page_lock);
	if (held)
		KERNEL_UNLOCK();
	return (dio->backing == NULL ? ENOMEM : 0);
}

static int
hammer2_io_transfer(hammer2_io_t *dio, int write)
{
	struct hammer2_devvp *dev = dio->dev;
	daddr_t blkno;

	blkno = (dio->pbase - dio->dbase) / DEV_BSIZE;
	return (uvm_pc_backing_io(dio->backing, dev->devvp, blkno, write,
	    dev->provider, dev->maxio));
}

/*
 * An idle block can lose pages to reclaim. Fetch a complete block on
 * a miss unless the caller will replace every byte.
 */
static int
hammer2_io_load(hammer2_io_t *dio, int overwrite)
{
	hammer2_dev_t *hmp = dio->hmp;
	int error;

	if (dio->backing != NULL) {
		rw_enter_write(&dio->page_lock);
		dio->data = uvm_pc_backing_hold(dio->backing);
		rw_exit_write(&dio->page_lock);
		if (dio->data != NULL)
			return (0);
		KASSERT(!dio->failed);
		hammer2_io_free_pages(dio, 0);
	}
	error = hammer2_io_alloc_pages(dio);
	if (error && hammer2_mtx_ex_try(&hmp->iohash_lock) == 0) {
		/* Recycle idle mappings before giving up on a new one. */
		hammer2_io_hash_cleanup(hmp, 0);
		hammer2_mtx_unlock(&hmp->iohash_lock);
		error = hammer2_io_alloc_pages(dio);
	}
	if (error || overwrite)
		return (error);

	error = hammer2_io_transfer(dio, 0);
	if (error) {
		rw_enter_write(&dio->page_lock);
		dio->data = NULL;
		uvm_pc_backing_drop(dio->backing, 0);
		rw_exit_write(&dio->page_lock);
		hammer2_io_free_pages(dio, 0);
	} else
		hammer2_inc_iostat(&hmp->iostat_read, dio->btype, dio->psize);
	return (error);
}

/* Count a shared block once on the device and once for each file write. */
static void
hammer2_io_begin_locked(hammer2_io_t *dio)
{
	hammer2_mtx_assert_ex(&dio->lock);
	KASSERT(dio->data != NULL);
	if (dio->writers++ == 0) {
		KASSERT(dio->wrefs == NULL);
		dio->wrefs = hammer2_wsync_getref(dio->hmp->wsync);
	}
}

/*
 * Acquire the requested DIO. READQ requires an existing DIO, but its
 * pages may have to be read back in. NEW clears just the allocation.
 * NEWNZ leaves those bytes for the caller to overwrite.
 */
static hammer2_io_t *
hammer2_io_get(hammer2_dev_t *hmp, int btype, hammer2_off_t lbase, int lsize,
    int op)
{
	hammer2_io_t *dio;
	int create;

	KKASSERT((1 << (int)(lbase & HAMMER2_OFF_MASK_RADIX)) == lsize);
	dio = hammer2_io_alloc(hmp, lbase, btype, op != HAMMER2_DOP_READQ);
	if (dio == NULL)
		return (NULL);
	create = op == HAMMER2_DOP_NEW || op == HAMMER2_DOP_NEWNZ;
	if (dio->data == NULL && dio->error == 0)
		dio->error = hammer2_io_load(dio, create && lsize == dio->psize);
	if (dio->error == 0) {
		if (create)
			hammer2_io_begin_locked(dio);
		else if (dio->failed && dio->writers == 0)
			(void)hammer2_io_submit(dio);
		if (op == HAMMER2_DOP_NEW)
			memset(hammer2_io_data(dio, lbase), 0, lsize);
	}
	hammer2_mtx_unlock(&dio->lock);
	return (dio);
}

/*
 * Only the last writer submits the block. Readers may keep their
 * mapping through completion. Leave failed writes wired for retry.
 */
static int
hammer2_io_submit(hammer2_io_t *dio)
{
	hammer2_wref_t *wref;
	int error;

	hammer2_mtx_assert_ex(&dio->lock);
	KASSERT(dio->writers == 0 && (dio->wrefs != NULL || dio->failed));
	error = hammer2_io_transfer(dio, 1);
	hammer2_inc_iostat(&dio->hmp->iostat_write, dio->btype, dio->psize);
	dio->failed = error != 0;
	while ((wref = dio->wrefs) != NULL) {
		dio->wrefs = wref->next;
		hammer2_wref_complete(wref, error);
	}
	return (error);
}

void
hammer2_io_begin_write(hammer2_io_t *dio)
{
	hammer2_mtx_ex(&dio->lock);
	hammer2_io_begin_locked(dio);
	hammer2_mtx_unlock(&dio->lock);
}

int
hammer2_io_end_write(hammer2_io_t *dio, hammer2_wref_t **wrefp)
{
	int error = 0;

	hammer2_mtx_ex(&dio->lock);
	KASSERT(dio->writers > 0 && dio->wrefs != NULL);
	if (wrefp != NULL && *wrefp != NULL) {
		(*wrefp)->next = dio->wrefs;
		dio->wrefs = *wrefp;
		*wrefp = NULL;
	}
	if (--dio->writers == 0)
		error = hammer2_io_submit(dio);
	hammer2_mtx_unlock(&dio->lock);
	return (error);
}

int
hammer2_io_write(hammer2_io_t **diop, hammer2_wref_t **wrefp)
{
	int error;

	error = hammer2_io_end_write(*diop, wrefp);
	hammer2_io_putblk(diop);
	return (error);
}

/*
 * Release our reference to *diop. On the last reference, drop the hold
 * on the pages before making the DIO available for hash cleanup. Keep
 * the idle DIO in the hash for reuse unless too many have accumulated.
 */
void
hammer2_io_putblk(hammer2_io_t **diop)
{
	hammer2_io_t *dio = *diop;
	hammer2_dev_t *hmp = dio->hmp;
	hammer2_io_hash_t *hash = hammer2_io_hash(hmp, dio->pbase);
	int idle, limit;

	*diop = NULL;
	hammer2_mtx_ex(&dio->lock);
	hammer2_spin_ex(&hash->spin);
	KASSERT(dio->refs > 0);
	if (dio->refs == 1) {
		/* New lookups wait for the DIO lock before using the block. */
		hammer2_spin_unex(&hash->spin);
		KASSERT(dio->writers == 0 && dio->wrefs == NULL);
		if (dio->data != NULL) {
			rw_enter_write(&dio->page_lock);
			dio->data = NULL;
			uvm_pc_backing_drop(dio->backing, dio->failed);
			rw_exit_write(&dio->page_lock);
		}
		dio->error = 0;
		hammer2_spin_ex(&hash->spin);
	}
	idle = --dio->refs == 0;
	if (idle)
		atomic_add_int(&hmp->iofree_count, 1);
	hammer2_mtx_unlock(&dio->lock);
	hammer2_spin_unex(&hash->spin);
	if (!idle)
		return;

	limit = READ_ONCE(hammer2_dio_limit);
	if (limit < 16)
		limit = 16;
	if (limit > 1024 * 1024)
		limit = 1024 * 1024;
	if (READ_ONCE(hmp->iofree_count) > limit &&
	    hammer2_mtx_ex_try(&hmp->iohash_lock) == 0) {
		hammer2_io_hash_cleanup(hmp, limit);
		hammer2_mtx_unlock(&hmp->iohash_lock);
	}
}

char *
hammer2_io_data(hammer2_io_t *dio, hammer2_off_t lbase)
{
	hammer2_off_t off;

	off = (lbase & ~HAMMER2_OFF_MASK_RADIX) - dio->pbase;
	KASSERT(dio->data != NULL && off < dio->psize);
	return (dio->data + off);
}

int
hammer2_io_new(hammer2_dev_t *hmp, int btype, hammer2_off_t lbase, int lsize,
    hammer2_io_t **diop)
{
	*diop = hammer2_io_get(hmp, btype, lbase, lsize, HAMMER2_DOP_NEW);
	return ((*diop)->error);
}

int
hammer2_io_newnz(hammer2_dev_t *hmp, int btype, hammer2_off_t lbase, int lsize,
    hammer2_io_t **diop)
{
	*diop = hammer2_io_get(hmp, btype, lbase, lsize, HAMMER2_DOP_NEWNZ);
	return ((*diop)->error);
}

int
hammer2_io_read(hammer2_dev_t *hmp, int btype, hammer2_off_t lbase, int lsize,
    hammer2_io_t **diop)
{
	*diop = hammer2_io_get(hmp, btype, lbase, lsize, HAMMER2_DOP_READ);
	return ((*diop)->error);
}

hammer2_io_t *
hammer2_io_getquick(hammer2_dev_t *hmp, off_t lbase, int lsize)
{
	return (hammer2_io_get(hmp, 0, lbase, lsize, HAMMER2_DOP_READQ));
}

static void
hammer2_io_free(hammer2_io_t *dio)
{
	KASSERT(dio->data == NULL && dio->refs == 0 && dio->wrefs == NULL);
	hammer2_io_free_pages(dio, dio->failed);
	hammer2_mtx_destroy(&dio->lock);
	hfree(dio, M_HAMMER2, sizeof(*dio));
	atomic_add_int(&hammer2_count_dio_allocated, -1);
}

/* Remove idle blocks in batches and release their pages outside the bucket. */
static void
hammer2_io_hash_cleanup(hammer2_dev_t *hmp, int limit)
{
	hammer2_io_hash_t *hash;
	hammer2_io_t *dio, **diop, *list = NULL;
	int count, i;

	hammer2_mtx_assert_ex(&hmp->iohash_lock);
	count = READ_ONCE(hmp->iofree_count) - limit;
	if (count <= 0)
		return;
	count = MIN(count + limit / 8, 32);
	for (i = 0; count && i < HAMMER2_IOHASH_SIZE; i++) {
		hash = &hmp->iohash[hmp->io_iterator++ & HAMMER2_IOHASH_MASK];
		hammer2_spin_ex(&hash->spin);
		diop = &hash->base;
		while (count && (dio = *diop) != NULL) {
			if (dio->refs || dio->failed) {
				diop = &dio->next;
				continue;
			}
			*diop = dio->next;
			dio->next = list;
			list = dio;
			--count;
			atomic_add_int(&hmp->iofree_count, -1);
		}
		hammer2_spin_unex(&hash->spin);
	}
	while ((dio = list) != NULL) {
		list = dio->next;
		hammer2_io_free(dio);
	}
}

/*
 * Destroy all DIOs associated with the media. All requests must have
 * left the filesystem before the device is closed.
 */
void
hammer2_io_hash_cleanup_all(hammer2_dev_t *hmp)
{
	hammer2_io_hash_t *hash;
	hammer2_io_t *dio;
	int i;

	hammer2_mtx_assert_ex(&hmp->iohash_lock);
	for (i = 0; i < HAMMER2_IOHASH_SIZE; ++i) {
		hash = &hmp->iohash[i];
		while ((dio = hash->base) != NULL) {
			hash->base = dio->next;
			hammer2_io_free(dio);
			atomic_add_int(&hmp->iofree_count, -1);
		}
	}
}

#define HAMMER2_DEDUP_FRAG	(HAMMER2_PBUFSIZE / 64)
#define HAMMER2_DEDUP_FRAGRADIX	(HAMMER2_PBUFRADIX - 6)

uint64_t
hammer2_dedup_mask(hammer2_io_t *dio, hammer2_off_t data_off, u_int bytes)
{
	int bbeg, bits;
	uint64_t mask;

	bbeg = (int)((data_off & ~HAMMER2_OFF_MASK_RADIX) - dio->pbase) >>
	    HAMMER2_DEDUP_FRAGRADIX;
	bits = (int)((bytes + (HAMMER2_DEDUP_FRAG - 1)) >>
	    HAMMER2_DEDUP_FRAGRADIX);

	if (bbeg + bits == 64)
		mask = (uint64_t)-1;
	else
		mask = ((uint64_t)1 << (bbeg + bits)) - 1;
	mask &= ~(((uint64_t)1 << bbeg) - 1);

	return (mask);
}

/*
 * Set the dedup allocation bits in the DIO and clear the valid bits
 * until the data has been written to the block. We do not need the
 * pages for this. Set the bits while holding the freemap chain locked
 * to interlock with bulkfree's clearing of those bits.
 */
void
hammer2_io_dedup_set(hammer2_dev_t *hmp, hammer2_blockref_t *bref)
{
	hammer2_io_t *dio;
	uint64_t mask;
	int lsize;

	dio = hammer2_io_alloc(hmp, bref->data_off, bref->type, 1);
	KKASSERT(dio);

	if ((int)(bref->data_off & HAMMER2_OFF_MASK_RADIX))
		lsize = 1 << (int)(bref->data_off & HAMMER2_OFF_MASK_RADIX);
	else
		lsize = 0;

	mask = hammer2_dedup_mask(dio, bref->data_off, lsize);
	dio->dedup_valid &= ~mask;
	dio->dedup_alloc |= mask;

	hammer2_mtx_unlock(&dio->lock);
	hammer2_io_putblk(&dio);
}

/*
 * Clear the dedup allocation and validation bits when a modified chain
 * is destroyed or when bulkfree stages its space for reuse. No pages
 * are needed for this operation. If the DIO no longer exists it is
 * equivalent to the bits being clear.
 */
void
hammer2_io_dedup_delete(hammer2_dev_t *hmp, uint8_t btype,
    hammer2_off_t data_off, unsigned int bytes)
{
	hammer2_io_t *dio;
	uint64_t mask;

	if ((data_off & ~HAMMER2_OFF_MASK_RADIX) == 0)
		return;
	if (btype != HAMMER2_BREF_TYPE_DATA)
		return;

	dio = hammer2_io_alloc(hmp, data_off, btype, 0);
	if (dio) {

		if (data_off < (hammer2_off_t)dio->pbase ||
		    (data_off & ~HAMMER2_OFF_MASK_RADIX) +
		    (hammer2_off_t)bytes >
		    (hammer2_off_t)dio->pbase + dio->psize)
			hpanic("bad data_off %016llx/%d %016llx",
			    (long long)data_off, bytes, (long long)dio->pbase);

		mask = hammer2_dedup_mask(dio, data_off, bytes);
		dio->dedup_alloc &= ~mask;
		dio->dedup_valid &= ~mask;

		hammer2_mtx_unlock(&dio->lock);
		hammer2_io_putblk(&dio);
	}
}

/*
 * Assert that the dedup allocation bits are clear when bulkfree frees
 * a previously staged range. The DIO does not need to exist.
 */
void
hammer2_io_dedup_assert(hammer2_dev_t *hmp, hammer2_off_t data_off,
    unsigned int bytes)
{
	hammer2_io_t *dio;

	dio = hammer2_io_alloc(hmp, data_off, HAMMER2_BREF_TYPE_DATA, 0);
	if (dio) {

		KASSERTMSG((dio->dedup_alloc &
		    hammer2_dedup_mask(dio, data_off, bytes)) == 0,
		    "%016llx/%d %016llx/%016llx",
		    (long long)data_off, bytes,
		    (long long)hammer2_dedup_mask(dio, data_off, bytes),
		    (long long)dio->dedup_alloc);

		hammer2_mtx_unlock(&dio->lock);
		hammer2_io_putblk(&dio);
	}
}
