/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 2022-2023 Tomohiro Kusumi <tkusumi@netbsd.org>
 * Copyright (c) 2011-2022 The DragonFly Project.  All rights reserved.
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
#include "hammer2_lz4.h"
#include "hammer2_xxhash.h"

#include <lib/libz/zlib.h>

static void hammer2_bioq_enter(hammer2_pfs_t *);
static void hammer2_bioq_leave(hammer2_pfs_t *);
static void hammer2_bioq_wait(hammer2_pfs_t *, int);
static void hammer2_dedup_record(hammer2_chain_t *, hammer2_io_t *,
    const char *);
static hammer2_off_t hammer2_dedup_lookup(hammer2_dev_t *, char **, int);

/*
 * Each XOP runs synchronously. Keep the mapping and the inode block
 * lock until the operation has finished using the caller's bytes.
 */
int
hammer2_block_io(struct vnode *vp, off_t base, void *data, int write)
{
	hammer2_inode_t *ip = VTOI(vp);
	hammer2_pfs_t *pmp = ip->pmp;
	hammer2_xop_strategy_t *xop;
	int flags = HAMMER2_XOP_STRATEGY, error;

	KASSERT(vp->v_type == VREG || vp->v_type == VLNK);
	KASSERT(base >= 0 && (base & HAMMER2_PBUFMASK) == 0);
	rw_assert_anylock(&ip->upc_lock);
	if (write) {
		rw_assert_wrlock(&ip->upc_lock);
		if ((uint64_t)base >= ip->meta.size)
			return (EINVAL);
		atomic_set_int(&ip->flags, HAMMER2_INODE_DIRTYDATA);
		hammer2_bioq_enter(pmp);
		hammer2_trans_init(pmp, 0);
		flags |= HAMMER2_XOP_MODIFYING;
	}

	xop = hammer2_xop_alloc(ip, flags);
	xop->lbase = base;
	xop->data = data;
	xop->error = EIO;
	xop->wref = write ? hammer2_wref_alloc(ip) : NULL;
	hammer2_xop_start(&xop->head, write ? &hammer2_strategy_write_desc :
	    &hammer2_strategy_read_desc);
	error = xop->error;
	/* wsync errors are permanent; ENOMEM leaves the data dirty. */
	if (xop->wref != NULL)
		hammer2_wref_complete(xop->wref, error == ENOMEM ? 0 : error);
	hammer2_xop_retire(&xop->head, HAMMER2_XOPMASK_VOP);
	if (write) {
		hammer2_trans_done(pmp, 0);
		hammer2_bioq_leave(pmp);
	}
	return (error);
}

/*
 * The LZ4 stream does not carry its length. HAMMER2 stores it in
 * the first word of the allocation, ahead of the compressed bytes.
 */
static int
hammer2_decompress_lz4(const char *data, unsigned int bytes, char *block)
{
	int compressed, result;

	if (bytes <= sizeof(compressed))
		return (EIO);
	memcpy(&compressed, data, sizeof(compressed));
	if (compressed <= 0 || compressed > bytes - sizeof(compressed))
		return (EIO);

	result = LZ4_decompress_safe(__DECONST(char *, data + sizeof(compressed)),
	    block, compressed, HAMMER2_PBUFSIZE);
	if (result < 0)
		return (EIO);
	memset(block + result, 0, HAMMER2_PBUFSIZE - result);
	return (0);
}

/* Limit inflate to the part of the device block used by this chain. */
static int
hammer2_decompress_zlib(const char *data, unsigned int bytes, char *block)
{
	z_stream stream;
	int result;

	memset(&stream, 0, sizeof(stream));
	if (inflateInit(&stream) != Z_OK)
		return (EIO);
	stream.next_in = __DECONST(char *, data);
	stream.avail_in = bytes;
	stream.next_out = block;
	stream.avail_out = HAMMER2_PBUFSIZE;
	result = inflate(&stream, Z_FINISH);
	if (result == Z_STREAM_END)
		memset(block + HAMMER2_PBUFSIZE - stream.avail_out, 0,
		    stream.avail_out);
	inflateEnd(&stream);
	return (result == Z_STREAM_END ? 0 : EIO);
}

/* Fill the entire logical block, including the unused tail. */
static int
hammer2_read_block(hammer2_chain_t *focus, hammer2_io_t *dio, const char *data,
    char *block)
{
	if (focus->bref.type == HAMMER2_BREF_TYPE_INODE) {
		/* Copy the embedded data from the in-memory inode. */
		memcpy(block, ((const hammer2_inode_data_t *)data)->u.data,
		    HAMMER2_EMBEDDED_BYTES);
		memset(block + HAMMER2_EMBEDDED_BYTES, 0,
		    HAMMER2_PBUFSIZE - HAMMER2_EMBEDDED_BYTES);
		return (0);
	}
	if (focus->bref.type != HAMMER2_BREF_TYPE_DATA ||
	    focus->bytes > HAMMER2_PBUFSIZE)
		return (EIO);

	/*
	 * Record the on-media representation for live deduplication
	 * before decompressing it. We can release the chain when done.
	 * The XOP holds a reference to the DIO while we copy the data.
	 *
	 * Deduplication cannot be safely recorded for blocks without
	 * a check code. They may be overwritten in place.
	 */
	hammer2_dedup_record(focus, dio, data);
	atomic_set_int(&focus->flags, HAMMER2_CHAIN_RELEASE);
	switch (HAMMER2_DEC_COMP(focus->bref.methods)) {
	case HAMMER2_COMP_LZ4:
		return (hammer2_decompress_lz4(data, focus->bytes, block));
	case HAMMER2_COMP_ZLIB:
		return (hammer2_decompress_zlib(data, focus->bytes, block));
	case HAMMER2_COMP_NONE:
		memcpy(block, data, focus->bytes);
		memset(block + focus->bytes, 0, HAMMER2_PBUFSIZE - focus->bytes);
		return (0);
	default:
		return (EIO);
	}
}

/*
 * Do a synchronous lookup of the chain and its data. A missing
 * chain represents a hole and reads as zeros.
 */
void
hammer2_xop_strategy_read(hammer2_xop_t *arg, void *scratch, int clindex)
{
	hammer2_xop_strategy_t *xop = &arg->xop_strategy;
	hammer2_chain_t *chain, *parent;
	hammer2_key_t lbase = xop->lbase, key_dummy;
	const char *data;
	int error;

	parent = hammer2_inode_chain(xop->head.ip1, clindex,
	    HAMMER2_RESOLVE_ALWAYS | HAMMER2_RESOLVE_SHARED);
	if (parent) {
		chain = hammer2_chain_lookup(&parent, &key_dummy, lbase, lbase,
		    &error, HAMMER2_LOOKUP_ALWAYS | HAMMER2_LOOKUP_SHARED);
		if (chain)
			error = chain->error;
	} else {
		error = HAMMER2_ERROR_EIO;
		chain = NULL;
	}
	hammer2_xop_feed(&xop->head, chain, clindex, error);
	if (chain) {
		hammer2_chain_unlock(chain);
		hammer2_chain_drop(chain);
	}
	if (parent) {
		hammer2_chain_unlock(parent);
		hammer2_chain_drop(parent);
	}

	error = hammer2_xop_collect(&xop->head, HAMMER2_XOP_COLLECT_NOWAIT);
	switch (error) {
	case 0:
		data = hammer2_xop_gdata(&xop->head)->buf;
		xop->error = hammer2_read_block(xop->head.cluster.focus,
		    xop->head.focus_dio, data, xop->data);
		hammer2_xop_pdata(&xop->head);
		break;
	case HAMMER2_ERROR_ENOENT:
		memset(xop->data, 0, HAMMER2_PBUFSIZE);
		xop->error = 0;
		break;
	default:
		/* An RMW read that ran out of memory is retried, not failed. */
		xop->error = hammer2_error_nomem(error) ? ENOMEM : EIO;
		break;
	}
}

static void hammer2_write_file_core(char *, hammer2_inode_t *,
    hammer2_chain_t **, hammer2_key_t, int, hammer2_tid_t, int *,
    hammer2_wref_t **);
static void hammer2_compress_and_write(char *, hammer2_inode_t *,
    hammer2_chain_t **, hammer2_key_t, int, hammer2_tid_t, int *, int,
    int, hammer2_wref_t **);
static void hammer2_zero_check_and_write(char *, hammer2_inode_t *,
    hammer2_chain_t **, hammer2_key_t, int, hammer2_tid_t, int *, int,
    hammer2_wref_t **);
static int test_block_zeros(const char *, size_t);
static void zero_write(char *, hammer2_inode_t *, hammer2_chain_t **,
    hammer2_key_t, hammer2_tid_t, int *);
static void hammer2_write_block(hammer2_chain_t *, char *, int, hammer2_tid_t,
    int *, int, hammer2_wref_t **);

/*
 * Keep the inode chain locked across the switch to a block table.
 * The first block has no previous mapping, so undoing its insertion
 * needs no additional allocation.
 */
int
hammer2_block_promote(hammer2_inode_t *ip, off_t size, char *block)
{
	hammer2_chain_t *parent, *chain = NULL;
	hammer2_inode_data_t *data;
	hammer2_wref_t *wref = NULL;
	hammer2_tid_t mtid;
	int error, check;

	rw_assert_wrlock(&ip->upc_lock);
	hammer2_mtx_assert_ex(&ip->lock);
	KASSERT(ip->meta.op_flags & HAMMER2_OPFLAG_DIRECTDATA);
	KASSERT(size == ip->meta.size || size > HAMMER2_EMBEDDED_BYTES);
	if (ip->meta.size > HAMMER2_EMBEDDED_BYTES)
		return (EIO);
	mtid = hammer2_trans_sub(ip->pmp);
	parent = hammer2_inode_chain(ip, 0, HAMMER2_RESOLVE_ALWAYS);
	if (parent == NULL)
		return (EIO);
	error = parent->error;
	if (error == 0)
		error = hammer2_chain_modify_ip(ip, parent, mtid, 0);
	if (error)
		goto out;
	data = &parent->data->ipdata;
	if ((data->meta.op_flags & HAMMER2_OPFLAG_DIRECTDATA) == 0) {
		error = HAMMER2_ERROR_EIO;
		goto out;
	}
	if (ip->meta.size != 0) {
		memcpy(block, data->u.data, ip->meta.size);
		memset(block + ip->meta.size, 0,
		    HAMMER2_ALLOC_MIN - ip->meta.size);
	}
	data->meta.op_flags &= ~HAMMER2_OPFLAG_DIRECTDATA;
	memset(&data->u.blockset, 0, sizeof(data->u.blockset));
	if (ip->meta.size != 0) {
		check = ip->meta.check_algo;
		error = hammer2_chain_create(&parent, &chain, NULL, ip->pmp,
		    HAMMER2_ENC_CHECK(check) | HAMMER2_ENC_COMP(HAMMER2_COMP_NONE),
		    0, HAMMER2_PBUFRADIX, HAMMER2_BREF_TYPE_DATA,
		    HAMMER2_ALLOC_MIN, mtid, 0, HAMMER2_INSERT_SAMEPARENT);
		if (error == 0) {
			wref = hammer2_wref_alloc(ip);
			hammer2_write_block(chain, block, HAMMER2_ALLOC_MIN,
			    mtid, &error, check, &wref);
		}
		if (error) {
			if (chain != NULL)
				hammer2_chain_delete(parent, chain, mtid,
				    HAMMER2_DELETE_PERMANENT);
			data->meta.op_flags |= HAMMER2_OPFLAG_DIRECTDATA;
			memcpy(data->u.data, block, HAMMER2_EMBEDDED_BYTES);
			goto out;
		}
		atomic_set_int(&ip->flags, HAMMER2_INODE_DIRTYDATA);
	}
	ip->meta.op_flags &= ~HAMMER2_OPFLAG_DIRECTDATA;
	ip->meta.size = size;
	data->meta = ip->meta;
out:
	if (chain != NULL) {
		hammer2_chain_unlock(chain);
		hammer2_chain_drop(chain);
	}
	hammer2_chain_unlock(parent);
	hammer2_chain_drop(parent);
	if (wref != NULL)
		hammer2_wref_complete(wref, hammer2_error_to_errno(error));
	return (hammer2_error_to_errno(error));
}

static void
hammer2_bioq_enter(hammer2_pfs_t *pmp)
{
	int limit;
	int lowat;

	hammer2_lk_ex(&pmp->bioq_lock);
	for (;;) {
		limit = READ_ONCE(hammer2_flush_pipe);
		if (limit <= 0 || pmp->bioq_inprog < limit)
			break;
		lowat = limit - limit / 4 - (limit % 4 != 0);
		if (lowat < 1)
			lowat = 1;
		do {
			rwsleep(&pmp->bioq_cv, &pmp->bioq_lock, PRIBIO,
			    "h2wpipe", 0);
		} while (pmp->bioq_inprog > lowat);
	}
	++pmp->bioq_inprog;
	hammer2_lk_unlock(&pmp->bioq_lock);
}

static void
hammer2_bioq_leave(hammer2_pfs_t *pmp)
{

	hammer2_lk_ex(&pmp->bioq_lock);
	KKASSERT(pmp->bioq_inprog > 0);
	--pmp->bioq_inprog;
	/*
	 * Wake any waiters whenever forward progress is made.  DragonFly uses
	 * a bit-packed atomic counter with hysteresis for this path; the
	 * OpenBSD port uses a simpler cv-based wait and recheck loop.
	 */
	hammer2_lkc_wakeup(&pmp->bioq_cv);
	hammer2_lk_unlock(&pmp->bioq_lock);
}

static void
hammer2_bioq_wait(hammer2_pfs_t *pmp, int count)
{

	hammer2_lk_ex(&pmp->bioq_lock);
	while (pmp->bioq_inprog > count)
		rwsleep(&pmp->bioq_cv, &pmp->bioq_lock, PRIBIO,
		    "h2lwinp", 0);
	hammer2_lk_unlock(&pmp->bioq_lock);
}

void
hammer2_xop_strategy_write(hammer2_xop_t *arg, void *scratch, int clindex)
{
	hammer2_xop_strategy_t *xop = &arg->xop_strategy;
	hammer2_chain_t *parent;
	hammer2_inode_t *ip = xop->head.ip1; /* retained by ref */
	hammer2_key_t lbase = xop->lbase;
	int error, pblksize;

	pblksize = hammer2_calc_physical(ip, lbase);
	parent = hammer2_inode_chain(ip, clindex, HAMMER2_RESOLVE_ALWAYS);
	if (parent != NULL && !parent->error && pblksize > 0 &&
	    pblksize <= HAMMER2_PBUFSIZE) {
		hammer2_write_file_core(xop->data, ip, &parent, lbase,
		    pblksize, xop->head.mtid, &error, &xop->wref);
	} else if (parent != NULL && (parent->error & HAMMER2_ERROR_ENOMEM))
		error = HAMMER2_ERROR_ENOMEM;
	else
		error = HAMMER2_ERROR_EIO;
	if (parent) {
		hammer2_chain_unlock(parent);
		hammer2_chain_drop(parent);
		parent = NULL; /* safety */
	}
	hammer2_xop_feed(&xop->head, NULL, clindex, error);

	error = hammer2_xop_collect(&xop->head, HAMMER2_XOP_COLLECT_NOWAIT);
	if (error == HAMMER2_ERROR_ENOENT)
		error = 0;
	xop->error = hammer2_error_to_errno(error);
	/*
	 * A memory shortage is not a media error. The caller keeps the
	 * data dirty and retries, so do not latch it in the PFS.
	 */
	if (error && xop->error != ENOMEM)
		hammer2_pfs_record_error(ip->pmp, xop->error);
	else if ((READ_ONCE(ip->flags) & HAMMER2_INODE_NOSIDEQ) == 0) {
		/* Mapped stores can reach the device without a write syscall. */
		hammer2_inode_delayed_sideq(ip);
	}
}

/*
 * Wait for pending logical write I/O to complete.
 */
void
hammer2_bioq_sync(hammer2_pfs_t *pmp)
{

	hammer2_bioq_wait(pmp, 0);
}

/*
 * A data write moves the block before the data reaches the media: the
 * chain gets its new location (and size) from hammer2_chain_create(),
 * hammer2_chain_resize() or hammer2_chain_modify(), and only then is the
 * device buffer allocated and filled.  If that fails for lack of memory
 * the write is retried later, so put the old location back.  Otherwise
 * a flush before the retry commits a block reference to a block that
 * was never written (bad check code), and the retry's read-modify-write
 * reads that block instead of the old data.
 */
#define HAMMER2_WUNDO_NONE	0
#define HAMMER2_WUNDO_MOVED	1	/* existing chain, bref saved */
#define HAMMER2_WUNDO_CREATED	2	/* new chain over a hole */

struct hammer2_wundo {
	hammer2_blockref_t	bref;
	int			initial;
	int			state;
};

static void
hammer2_write_undo(hammer2_chain_t *parent, hammer2_chain_t *chain,
    struct hammer2_wundo *undo, hammer2_tid_t mtid)
{
	int error, radix;

	if (chain == NULL)
		return;
	switch (undo->state) {
	case HAMMER2_WUNDO_MOVED:
		chain->bref.data_off = undo->bref.data_off;
		chain->bref.methods = undo->bref.methods;
		chain->bref.check = undo->bref.check;
		radix = (int)(undo->bref.data_off & HAMMER2_OFF_MASK_RADIX);
		chain->bytes = radix ? 1U << radix : 0;
		if (undo->initial)
			atomic_set_int(&chain->flags, HAMMER2_CHAIN_INITIAL);
		else
			atomic_clear_int(&chain->flags, HAMMER2_CHAIN_INITIAL);
		break;
	case HAMMER2_WUNDO_CREATED:
		/* Never block-mapped, so this does not modify the parent. */
		error = hammer2_chain_delete(parent, chain, mtid, 0);
		if (error)
			hprintf("cannot undo new data chain %016llx: %d\n",
			    (long long)chain->bref.key, error);
		break;
	}
	undo->state = HAMMER2_WUNDO_NONE;
}

/*
 * Assign physical storage at (cparent, lbase), returning a suitable chain
 * and setting *errorp appropriately.
 *
 * If no error occurs, the returned chain will be in a modified state.
 *
 * If an error occurs, the returned chain may or may not be NULL.  If
 * not-null any chain->error (if not 0) will also be rolled up into *errorp.
 * So the caller only needs to test *errorp.
 *
 * cparent can wind up being anything.
 *
 * If datap is not NULL, *datap points to the real data we intend to write.
 * If we can dedup the storage location we set *datap to NULL to indicate
 * to the caller that a dedup occurred.
 *
 * NOTE: Special case for data embedded in inode.
 */
static hammer2_chain_t *
hammer2_assign_physical(hammer2_inode_t *ip, hammer2_chain_t **parentp,
    hammer2_key_t lbase, int pblksize, hammer2_tid_t mtid, char **datap,
    int check_algo, int *errorp, struct hammer2_wundo *undo)
{
	hammer2_chain_t *chain;
	hammer2_key_t key_dummy;
	hammer2_off_t dedup_off;
	int pradix;

	KKASSERT(pblksize >= HAMMER2_ALLOC_MIN);
	pradix = hammer2_getradix(pblksize);
	undo->state = HAMMER2_WUNDO_NONE;

	/*
	 * Locate the chain associated with lbase and return it locked.
	 * Do not resolve the old file data during lookup. The caller
	 * already has the entire logical block.
	 */
	chain = hammer2_chain_lookup(parentp, &key_dummy, lbase, lbase, errorp,
	    HAMMER2_LOOKUP_NODATA);
	if (*errorp)
		return (chain);
	/*
	 * The lookup code should not return a DELETED chain to us, unless
	 * its a short-file embedded in the inode.  Then it is possible for
	 * the lookup to return a deleted inode.
	 */
	if (chain && (chain->flags & HAMMER2_CHAIN_DELETED) &&
	    chain->bref.type != HAMMER2_BREF_TYPE_INODE)
		hpanic("assign physical deleted %s chain %016llx/%d inum "
		    "%016llx lbase %016llx",
		    hammer2_breftype_to_str(chain->bref.type),
		    (long long)chain->bref.key, chain->bref.keybits,
		    (long long)ip->meta.inum, (long long)lbase);

	if (chain == NULL) {
		/*
		 * We found a hole, create a new chain entry.
		 *
		 * NOTE: DATA chains are created without device backing
		 *	 store (nor do we want any).
		 */
		dedup_off = hammer2_dedup_lookup((*parentp)->hmp, datap,
		    pblksize);
		*errorp |= hammer2_chain_create(parentp, &chain, NULL, ip->pmp,
		    HAMMER2_ENC_CHECK(check_algo) |
		    HAMMER2_ENC_COMP(HAMMER2_COMP_NONE), lbase,
		    HAMMER2_PBUFRADIX, HAMMER2_BREF_TYPE_DATA, pblksize, mtid,
		    dedup_off, 0);
		if (chain == NULL)
			goto failed;
		undo->state = HAMMER2_WUNDO_CREATED;
	} else if (chain->error == 0) {
		switch (chain->bref.type) {
		case HAMMER2_BREF_TYPE_INODE:
			/*
			 * The data is embedded in the inode, which requires
			 * a bit more finesse.
			 */
			*errorp |= hammer2_chain_modify_ip(ip, chain, mtid, 0);
			break;
		case HAMMER2_BREF_TYPE_DATA:
			/* Resize and modify move the block: keep the old one. */
			undo->bref = chain->bref;
			undo->initial = chain->flags & HAMMER2_CHAIN_INITIAL;
			undo->state = HAMMER2_WUNDO_MOVED;
			dedup_off = hammer2_dedup_lookup(chain->hmp, datap,
			    pblksize);
			if (chain->bytes != (unsigned int)pblksize) {
				*errorp |= hammer2_chain_resize(chain, mtid,
				    dedup_off, pradix, HAMMER2_MODIFY_OPTDATA);
				if (*errorp)
					break;
			}
			/*
			 * Mark the data chain modified even though the caller
			 * supplies the data. Compression can change the size
			 * of the allocation. After a resize we still have to
			 * update the chain for the new extent.
			 */
			*errorp |= hammer2_chain_modify(chain, mtid, dedup_off,
			    HAMMER2_MODIFY_OPTDATA);
			break;
		default:
			hpanic("bad blockref type %d", chain->bref.type);
			break;
		}
	} else {
		*errorp = chain->error;
	}
	atomic_set_int(&ip->flags, HAMMER2_INODE_DIRTYDATA);
failed:
	if (hammer2_error_nomem(*errorp))
		hammer2_write_undo(*parentp, chain, undo, mtid);
	return (chain);
}

/*
 * The core write function which determines which path to take
 * depending on compression settings.  We also have to locate the
 * related chains so we can calculate and set the check data for
 * the blockref.
 */
static void
hammer2_write_file_core(char *data, hammer2_inode_t *ip,
    hammer2_chain_t **parentp, hammer2_key_t lbase, int pblksize,
    hammer2_tid_t mtid, int *errorp, hammer2_wref_t **wrefp)
{
	hammer2_chain_t *chain;
	hammer2_inode_data_t *wipdata;
	struct hammer2_wundo undo;
	char *bdata;
	int comp_algo, check_algo;

	*errorp = 0;
	comp_algo = READ_ONCE(ip->meta.comp_algo);
	check_algo = READ_ONCE(ip->meta.check_algo);
	switch (HAMMER2_DEC_ALGO(comp_algo)) {
	case HAMMER2_COMP_NONE:
		/*
		 * Assign physical storage before writing the block.
		 * For data embedded in the inode, hammer2_assign_physical()
		 * returns the inode chain itself.
		 */
		bdata = data;
		chain = hammer2_assign_physical(ip, parentp, lbase, pblksize,
		    mtid, &bdata, check_algo, errorp, &undo);
		if (*errorp) {
			/* Skip modifications. */
		} else if (chain->bref.type == HAMMER2_BREF_TYPE_INODE) {
			wipdata = &chain->data->ipdata;
			KKASSERT(wipdata->meta.op_flags &
			    HAMMER2_OPFLAG_DIRECTDATA);
			bcopy(data, wipdata->u.data, HAMMER2_EMBEDDED_BYTES);
		} else if (bdata == NULL) {
			/* Copy of data already present on-media. */
			chain->bref.methods =
			    HAMMER2_ENC_COMP(HAMMER2_COMP_NONE) +
			    HAMMER2_ENC_CHECK(check_algo);
			hammer2_chain_setcheck(chain, data);
			atomic_clear_int(&chain->flags, HAMMER2_CHAIN_INITIAL);
		} else {
			hammer2_write_block(chain, data, pblksize, mtid,
			    errorp, check_algo, wrefp);
			if (hammer2_error_nomem(*errorp))
				hammer2_write_undo(*parentp, chain, &undo,
				    mtid);
		}
		if (chain) {
			hammer2_chain_unlock(chain);
			hammer2_chain_drop(chain);
		}
		break;
	case HAMMER2_COMP_AUTOZERO:
		/* Check for zero-fill only. */
		hammer2_zero_check_and_write(data, ip, parentp, lbase,
		    pblksize, mtid, errorp, check_algo, wrefp);
		break;
	case HAMMER2_COMP_LZ4:
	case HAMMER2_COMP_ZLIB:
	default:
		/* Check for zero-fill and attempt compression. */
		hammer2_compress_and_write(data, ip, parentp, lbase,
		    pblksize, mtid, errorp, comp_algo, check_algo, wrefp);
		break;
	}
}

/*
 * Generic function that will perform the compression in compression
 * write path. The compression algorithm is determined by the settings
 * obtained from inode.
 */
static void
hammer2_compress_and_write(char *data, hammer2_inode_t *ip,
    hammer2_chain_t **parentp, hammer2_key_t lbase, int pblksize,
    hammer2_tid_t mtid, int *errorp, int comp_algo, int check_algo,
    hammer2_wref_t **wrefp)
{
	hammer2_chain_t *chain;
	hammer2_inode_data_t *wipdata;
	struct hammer2_wundo undo;
	hammer2_io_t *dio;
	z_stream strm_compress;
	char *comp_buffer, *bdata;
	int comp_size, comp_block_size, comp_level, ret;

	KKASSERT(pblksize / 2 <= 32768);
	KKASSERT(pblksize / 2 <= HAMMER2_PBUFSIZE / 2);

	/*
	 * An all-zeros write creates a hole unless the check code
	 * is disabled.  When the check code is disabled all writes
	 * are done in-place, including any all-zeros writes.
	 *
	 * NOTE: A snapshot will still force a copy-on-write
	 *	 (see the HAMMER2_CHECK_NONE in hammer2_chain.c).
	 */
	if (check_algo != HAMMER2_CHECK_NONE &&
	    test_block_zeros(data, pblksize)) {
		zero_write(data, ip, parentp, lbase, mtid, errorp);
		return;
	}

	/*
	 * Compression requested.  Try to compress the block.  We store
	 * the data normally if we cannot sufficiently compress it.
	 *
	 * We have a heuristic to detect files which are mostly
	 * uncompressable and avoid the compression attempt in that
	 * case.  If the compression heuristic is turned off, we always
	 * try to compress.
	 */
	comp_size = 0;
	comp_buffer = NULL;

	if (ip->comp_heuristic < 8 || (ip->comp_heuristic & 7) == 0 ||
	    READ_ONCE(hammer2_always_compress)) {
		switch (HAMMER2_DEC_ALGO(comp_algo)) {
		case HAMMER2_COMP_LZ4:
			/*
			 * We need to prefix with the size, LZ4
			 * doesn't do it for us.  Add the related
			 * overhead.
			 *
			 * NOTE: The LZ4 code seems to assume at least an
			 *	 8-byte buffer size granularity and may
			 *	 overrun the buffer if given a 4-byte
			 *	 granularity.
			 */
			comp_buffer = hmalloc(HAMMER2_PBUFSIZE / 2,
			    M_HAMMER2_WBUF, M_NOWAIT);
			if (comp_buffer == NULL)
				break;
			comp_size = LZ4_compress_limitedOutput(data,
			    &comp_buffer[sizeof(int)], pblksize,
			    pblksize / 2 - sizeof(int64_t));
			*(int *)comp_buffer = comp_size;
			if (comp_size)
				comp_size += sizeof(int);
			break;
		case HAMMER2_COMP_ZLIB:
			comp_level = HAMMER2_DEC_LEVEL(comp_algo);
			if (comp_level == 0)
				comp_level = 6; /* default zlib compression */
			else if (comp_level < 6)
				comp_level = 6;
			else if (comp_level > 9)
				comp_level = 9;
			comp_buffer = hmalloc(HAMMER2_PBUFSIZE / 2,
			    M_HAMMER2_WBUF, M_NOWAIT);
			if (comp_buffer == NULL)
				break;
			bzero(&strm_compress, sizeof(strm_compress));
			ret = deflateInit(&strm_compress, comp_level);
			if (ret != Z_OK)
				break;
			strm_compress.next_in = data;
			strm_compress.avail_in = pblksize;
			strm_compress.next_out = comp_buffer;
			strm_compress.avail_out = pblksize / 2;
			ret = deflate(&strm_compress, Z_FINISH);
			if (ret == Z_STREAM_END)
				comp_size = pblksize / 2 -
				    strm_compress.avail_out;
			else
				comp_size = 0;
			ret = deflateEnd(&strm_compress);
			break;
		default:
			hprintf("unknown compression method %d\n", comp_algo);
			break;
		}
	}

	if (comp_size == 0) {
		/* Compression failed or turned off. */
		comp_block_size = pblksize; /* safety */
		if (++ip->comp_heuristic > 128)
			ip->comp_heuristic = 8;
	} else {
		/* Compression succeeded. */
		ip->comp_heuristic = 0;
		if (comp_size <= 1024) {
			comp_block_size = 1024;
		} else if (comp_size <= 2048) {
			comp_block_size = 2048;
		} else if (comp_size <= 4096) {
			comp_block_size = 4096;
		} else if (comp_size <= 8192) {
			comp_block_size = 8192;
		} else if (comp_size <= 16384) {
			comp_block_size = 16384;
		} else if (comp_size <= 32768) {
			comp_block_size = 32768;
		} else {
			hpanic("weird comp_size value");
			/* NOT REACHED */
		}
		/*
		 * Must zero the remainder or dedup (which operates on a
		 * physical block basis) will not find matches.
		 */
		if (comp_size < comp_block_size)
			bzero(comp_buffer + comp_size,
			    comp_block_size - comp_size);
	}

	/*
	 * Assign physical storage, bdata will be set to NULL if a live-dedup
	 * was successful.
	 */
	bdata = comp_size ? comp_buffer : data;
	chain = hammer2_assign_physical(ip, parentp, lbase, comp_block_size,
	    mtid, &bdata, check_algo, errorp, &undo);
	if (*errorp)
		goto done;
	if (chain->bref.type == HAMMER2_BREF_TYPE_INODE) {
		*errorp = hammer2_chain_modify_ip(ip, chain, mtid, 0);
		if (*errorp == 0) {
			wipdata = &chain->data->ipdata;
			KKASSERT(wipdata->meta.op_flags &
			    HAMMER2_OPFLAG_DIRECTDATA);
			bcopy(data, wipdata->u.data, HAMMER2_EMBEDDED_BYTES);
		}
	} else if (bdata == NULL) {
		/*
		 * Live deduplication, a copy of the data is already present
		 * on the media.
		 */
		if (comp_size)
			chain->bref.methods =
			    HAMMER2_ENC_COMP(comp_algo) +
			    HAMMER2_ENC_CHECK(check_algo);
		else
			chain->bref.methods =
			    HAMMER2_ENC_COMP(HAMMER2_COMP_NONE) +
			    HAMMER2_ENC_CHECK(check_algo);
		bdata = comp_size ? comp_buffer : data;
		hammer2_chain_setcheck(chain, bdata);
		atomic_clear_int(&chain->flags, HAMMER2_CHAIN_INITIAL);
	} else {
		KKASSERT(chain->flags & HAMMER2_CHAIN_MODIFIED);
		switch (chain->bref.type) {
		case HAMMER2_BREF_TYPE_INODE:
			hpanic("unexpected inode");
			break;
		case HAMMER2_BREF_TYPE_DATA:
			/* Optimize out the read-before-write if possible. */
			*errorp = hammer2_io_newnz(chain->hmp, chain->bref.type,
			    chain->bref.data_off, chain->bytes, &dio);
			if (*errorp) {
				hammer2_io_putblk(&dio);
				hprintf("block I/O error %d\n", *errorp);
				*errorp = hammer2_errno_to_error(*errorp);
				break;
			}
			bdata = hammer2_io_data(dio, chain->bref.data_off);
			/*
			 * When loading the block make sure we don't
			 * leave garbage after the compressed data.
			 */
			if (comp_size) {
				chain->bref.methods =
				    HAMMER2_ENC_COMP(comp_algo) +
				    HAMMER2_ENC_CHECK(check_algo);
				bcopy(comp_buffer, bdata, comp_block_size);
			} else {
				chain->bref.methods =
				    HAMMER2_ENC_COMP(HAMMER2_COMP_NONE) +
				    HAMMER2_ENC_CHECK(check_algo);
				bcopy(data, bdata, pblksize);
			}
			/*
			 * The flush code doesn't calculate check codes for
			 * file data (doing so can result in excessive I/O),
			 * so we do it here.
			 */
			hammer2_chain_setcheck(chain, bdata);
			/*
			 * Device buffer is now valid, chain is no longer in
			 * the initial state.
			 *
			 * (No blockref table worries with file data)
			 */
			atomic_clear_int(&chain->flags, HAMMER2_CHAIN_INITIAL);
			hammer2_dedup_record(chain, dio, bdata);
			/* Now write the related dio. */
			*errorp = hammer2_errno_to_error(
			    hammer2_io_write(&dio, wrefp));
			break;
		default:
			hpanic("bad blockref type %d", chain->bref.type);
			break;
		}
	}
	if (hammer2_error_nomem(*errorp))
		hammer2_write_undo(*parentp, chain, &undo, mtid);
done:
	if (chain) {
		hammer2_chain_unlock(chain);
		hammer2_chain_drop(chain);
	}
	if (comp_buffer)
		hfree(comp_buffer, M_HAMMER2_WBUF, HAMMER2_PBUFSIZE / 2);
}

/*
 * Function that performs zero-checking and writing without compression,
 * it corresponds to default zero-checking path.
 */
static void
hammer2_zero_check_and_write(char *data, hammer2_inode_t *ip,
    hammer2_chain_t **parentp, hammer2_key_t lbase, int pblksize,
    hammer2_tid_t mtid, int *errorp, int check_algo,
    hammer2_wref_t **wrefp)
{
	hammer2_chain_t *chain;
	struct hammer2_wundo undo;
	char *bdata;

	if (check_algo != HAMMER2_CHECK_NONE &&
	    test_block_zeros(data, pblksize)) {
		/*
		 * An all-zeros write creates a hole unless the check code
		 * is disabled.  When the check code is disabled all writes
		 * are done in-place, including any all-zeros writes.
		 *
		 * NOTE: A snapshot will still force a copy-on-write
		 *	 (see the HAMMER2_CHECK_NONE in hammer2_chain.c).
		 */
		zero_write(data, ip, parentp, lbase, mtid, errorp);
	} else {
		/* Normal write (bdata set to NULL if de-duplicated). */
		bdata = data;
		chain = hammer2_assign_physical(ip, parentp, lbase, pblksize,
		    mtid, &bdata, check_algo, errorp, &undo);
		if (*errorp) {
			/* Do nothing. */
		} else if (bdata) {
			hammer2_write_block(chain, data, pblksize, mtid,
			    errorp, check_algo, wrefp);
			if (hammer2_error_nomem(*errorp))
				hammer2_write_undo(*parentp, chain, &undo,
				    mtid);
		} else {
			/* Dedup occurred. */
			chain->bref.methods =
			    HAMMER2_ENC_COMP(HAMMER2_COMP_NONE) +
			    HAMMER2_ENC_CHECK(check_algo);
			hammer2_chain_setcheck(chain, data);
			atomic_clear_int(&chain->flags, HAMMER2_CHAIN_INITIAL);
		}
		if (chain) {
			hammer2_chain_unlock(chain);
			hammer2_chain_drop(chain);
		}
	}
}

/*
 * A function to test whether a block of data contains only zeros,
 * returns TRUE (non-zero) if the block is all zeros.
 */
static int
test_block_zeros(const char *buf, size_t bytes)
{
	size_t i;

	for (i = 0; i < bytes; i += sizeof(long)) {
		if (*(const long *)(buf + i) != 0)
			return (0);
	}
	return (1);
}

/*
 * Function to "write" a block that contains only zeros.
 */
static void
zero_write(char *data, hammer2_inode_t *ip, hammer2_chain_t **parentp,
    hammer2_key_t lbase, hammer2_tid_t mtid, int *errorp)
{
	hammer2_chain_t *chain;
	hammer2_inode_data_t *wipdata;
	hammer2_key_t key_dummy;

	chain = hammer2_chain_lookup(parentp, &key_dummy, lbase, lbase, errorp,
	    HAMMER2_LOOKUP_NODATA);
	if (chain) {
		if (chain->bref.type == HAMMER2_BREF_TYPE_INODE) {
			if (*errorp == 0)
				*errorp = hammer2_chain_modify_ip(ip, chain,
				    mtid, 0);
			if (*errorp == 0) {
				wipdata = &chain->data->ipdata;
				KKASSERT(wipdata->meta.op_flags &
				    HAMMER2_OPFLAG_DIRECTDATA);
				bzero(wipdata->u.data, HAMMER2_EMBEDDED_BYTES);
			}
		} else if (*errorp == 0) {
			/* Removing the mapping may require copying the parent. */
			*errorp = hammer2_chain_delete(*parentp, chain, mtid,
			    HAMMER2_DELETE_PERMANENT);
		}
		if (*errorp == 0)
			atomic_set_int(&ip->flags, HAMMER2_INODE_DIRTYDATA);
		hammer2_chain_unlock(chain);
		hammer2_chain_drop(chain);
	}
}

/*
 * Function to write the data as it is, without performing any sort of
 * compression. This function is used in path without compression and
 * default zero-checking path.
 */
static void
hammer2_write_block(hammer2_chain_t *chain, char *data, int pblksize,
    hammer2_tid_t mtid, int *errorp, int check_algo, hammer2_wref_t **wrefp)
{
	hammer2_inode_data_t *wipdata;
	hammer2_io_t *dio;
	char *bdata;
	int error = 0;

	KKASSERT(chain->flags & HAMMER2_CHAIN_MODIFIED);

	switch (chain->bref.type) {
	case HAMMER2_BREF_TYPE_INODE:
		wipdata = &chain->data->ipdata;
		KKASSERT(wipdata->meta.op_flags & HAMMER2_OPFLAG_DIRECTDATA);
		bcopy(data, wipdata->u.data, HAMMER2_EMBEDDED_BYTES);
		error = 0;
		break;
	case HAMMER2_BREF_TYPE_DATA:
		error = hammer2_io_newnz(chain->hmp, chain->bref.type,
		    chain->bref.data_off, chain->bytes, &dio);
		if (error) {
			hammer2_io_putblk(&dio);
			hprintf("block I/O error %d\n", error);
			error = hammer2_errno_to_error(error);
			break;
		}
		bdata = hammer2_io_data(dio, chain->bref.data_off);
		chain->bref.methods =
		    HAMMER2_ENC_COMP(HAMMER2_COMP_NONE) +
		    HAMMER2_ENC_CHECK(check_algo);
		bcopy(data, bdata, chain->bytes);
		/*
		 * The flush code doesn't calculate check codes for
		 * file data (doing so can result in excessive I/O),
		 * so we do it here.
		 */
		hammer2_chain_setcheck(chain, bdata);
		/*
		 * Device buffer is now valid, chain is no longer in
		 * the initial state.
		 *
		 * (No blockref table worries with file data)
		 */
		atomic_clear_int(&chain->flags, HAMMER2_CHAIN_INITIAL);
		hammer2_dedup_record(chain, dio, bdata);
		/* Now write the related dio. */
		error = hammer2_errno_to_error(hammer2_io_write(&dio, wrefp));
		break;
	default:
		hpanic("bad blockref type %d", chain->bref.type);
		break;
	}
	*errorp = error;
}

/*
 * Record the media offset and checksum for possible live deduplication.
 * The allocation and validation bits in the DIO must also be set before
 * a lookup can use this extent.
 *
 * Lookups copy a bucket under the mutex. An entry can change before the
 * lookup gets the DIO lock, so check both masks and compare the bytes.
 *
 * A write can register file data before the chain is flushed. Set
 * DEDUPABLE so that hammer2_chain_modify() allocates new storage on
 * the next modification even if MODIFIED is still set.
 */
static void
hammer2_dedup_record(hammer2_chain_t *chain, hammer2_io_t *dio,
    const char *data)
{
	hammer2_dev_t *hmp = chain->hmp;
	hammer2_dedup_t *dedup;
	uint64_t crc, mask;
	int i, dticks, best = 0;

	/*
	 * We can only record a match if we have media data to test
	 * against. Use the DIO that supplied the bytes. The chain
	 * may already refer to a different extent.
	 */
	if (dio == NULL || READ_ONCE(hammer2_dedup_enable) == 0)
		return;

	switch (HAMMER2_DEC_CHECK(chain->bref.methods)) {
	case HAMMER2_CHECK_ISCSI32:
		/*
		 * XXX use the built-in crc (the dedup lookup sequencing
		 * needs to be fixed so the check code is already present
		 * when dedup_lookup is called)
		 */
		crc = XXH64(data, chain->bytes, XXH_HAMMER2_SEED);
		break;
	case HAMMER2_CHECK_XXHASH64:
		crc = chain->bref.check.xxhash64.value;
		break;
	case HAMMER2_CHECK_SHA192:
		/*
		 * XXX use the built-in crc (the dedup lookup sequencing
		 * needs to be fixed so the check code is already present
		 * when dedup_lookup is called)
		 */
		crc = XXH64(data, chain->bytes, XXH_HAMMER2_SEED);
		break;
	default:
		/*
		 * Cannot dedup without a check code.
		 *
		 * NOTE: In particular, CHECK_NONE allows a sector to be
		 *	 overwritten without copy-on-write, recording
		 *	 a dedup block for a CHECK_NONE object would be
		 *	 a disaster!
		 */
		return;
	}

	atomic_set_int(&chain->flags, HAMMER2_CHAIN_DEDUPABLE);

	dedup = &hmp->heur_dedup[crc & (HAMMER2_DEDUP_HEUR_MASK & ~3)];
	mtx_enter(&hmp->dedup_mtx);
	for (i = 0; i < 4; ++i) {
		if (dedup[i].data_crc == crc) {
			best = i;
			break;
		}
		dticks = (int)(dedup[i].ticks - dedup[best].ticks);
		if (dticks < 0 || dticks > hz * 60 * 30)
			best = i;
	}

	dedup += best;
	dedup->ticks = getticks();
	dedup->data_off = chain->bref.data_off;
	dedup->data_crc = crc;
	mtx_leave(&hmp->dedup_mtx);

	/*
	 * Set the valid bits for the dedup only after we know the data
	 * buffer has been updated.  The alloc bits were set (and the valid
	 * bits cleared) when the media was allocated.
	 *
	 * This is done in two stages because the bulkfree code can race
	 * the gap between allocation and data population.  Both masks must
	 * be set before a bcmp/dedup operation is able to use the block.
	 */
	mask = hammer2_dedup_mask(dio, chain->bref.data_off, chain->bytes);
	hammer2_mtx_ex(&dio->lock);
	dio->dedup_valid |= mask; /* DragonFly uses atomic_set_64 */
	hammer2_mtx_unlock(&dio->lock);
}

static hammer2_off_t
hammer2_dedup_lookup(hammer2_dev_t *hmp, char **datap, int pblksize)
{
	hammer2_dedup_t *dedup, entries[4];
	hammer2_io_t *dio;
	hammer2_off_t off;
	char *data, *dtmp;
	uint64_t crc, mask;
	int i;

	if (READ_ONCE(hammer2_dedup_enable) == 0)
		return (0);
	data = *datap;
	if (data == NULL)
		return (0);

	/*
	 * XXX use the built-in crc (the dedup lookup sequencing
	 * needs to be fixed so the check code is already present
	 * when dedup_lookup is called)
	 */
	crc = XXH64(data, pblksize, XXH_HAMMER2_SEED);
	dedup = &hmp->heur_dedup[crc & (HAMMER2_DEDUP_HEUR_MASK & ~3)];

	mtx_enter(&hmp->dedup_mtx);
	memcpy(entries, dedup, sizeof(entries));
	mtx_leave(&hmp->dedup_mtx);
	for (i = 0; i < 4; ++i) {
		off = entries[i].data_off;
		if (off == 0 || entries[i].data_crc != crc)
			continue;
		if ((1 << (int)(off & HAMMER2_OFF_MASK_RADIX)) != pblksize)
			continue;
		dio = hammer2_io_getquick(hmp, off, pblksize);
		if (dio) {
			if (dio->error) {
				hammer2_io_putblk(&dio);
				continue;
			}
			dtmp = hammer2_io_data(dio, off);
			mask = hammer2_dedup_mask(dio, off, pblksize);
			hammer2_mtx_ex(&dio->lock);
			if ((dio->dedup_alloc & mask) == mask &&
			    (dio->dedup_valid & mask) == mask &&
			    bcmp(data, dtmp, pblksize) == 0) {
				hammer2_mtx_unlock(&dio->lock);
				hammer2_io_putblk(&dio);
				*datap = NULL;
				mtx_enter(&hmp->dedup_mtx);
				if (dedup[i].data_off == off &&
				    dedup[i].data_crc == crc)
					dedup[i].ticks = getticks();
				mtx_leave(&hmp->dedup_mtx);
				return (off);
			}
			hammer2_mtx_unlock(&dio->lock);
			hammer2_io_putblk(&dio);
		}
	}
	return (0);
}

/*
 * Clear the live deduplication table before a bulkfree pass. A lookup
 * may already have copied an offset from the table. If it reuses that
 * offset, hammer2_chain_modify() must restore the freemap entry to
 * fully allocated. The first bulkfree pass can then only stage the
 * space for reuse.
 *
 * Clear one bucket at a time to bound the time spent under the mutex.
 */
void
hammer2_dedup_clear(hammer2_dev_t *hmp)
{
	int i, j;

	for (i = 0; i < HAMMER2_DEDUP_HEUR_SIZE; i += 4) {
		mtx_enter(&hmp->dedup_mtx);
		for (j = i; j < i + 4; ++j) {
			hmp->heur_dedup[j].data_off = 0;
			hmp->heur_dedup[j].ticks = getticks() - 1;
		}
		mtx_leave(&hmp->dedup_mtx);
	}
}
