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

#ifndef _UFS_FFS_CGVAR_H_
#define _UFS_FFS_CGVAR_H_

/*
 * Each FFS mount, including MFS, has a cylinder-group table. Drop the kernel
 * lock before waiting for ce_write or ce_lock and restore its nesting depth on
 * return. With the vnode locked, a writer takes ce_write before ce_lock. Under
 * ce_lock it can take cc_summary or cc_state. A superblock snapshot takes
 * cc_state before cc_summary. Never sleep with either mutex held. Update the
 * inode under i_mtx and process quotas after releasing the cylinder group. VM
 * backing operations may take the kernel lock under ce_lock or ce_write.
 * Reclaim only tries the backing object's lock while holding VM locks.
 */
/*
 * Locks used to protect struct members in struct ffs_cgentry:
 *	c	ce_lock
 */
struct ffs_cgentry {
	struct rwlock ce_lock;
#ifdef UPC
	struct rwlock ce_write;
	/* [c] optional metadata pages */
	struct uvm_pc_backing *ce_backing;
	uint64_t ce_gen;		/* [c] last bitmap change */
	/* [c] last generation written successfully */
	uint64_t ce_done;
	int ce_error;			/* [c] last write error */
	/* [c] writeback needed, worker samples unlocked */
	volatile u_int ce_dirty;
#endif
};

/*
 * A thread can enter and leave on different CPUs. The sum of the per-CPU
 * counts is valid once all CPUs have stopped accepting new operations.
 */
/*
 * Locks used to protect struct members in struct ffs_cgcache_cpu:
 *	p	ccc_mtx
 */
struct ffs_cgcache_cpu {
	struct mutex ccc_mtx;
	uint64_t ccc_refs;		/* [p] per-CPU operation balance */
	int ccc_closed;			/* [p] blocks local entry */
};

/*
 * Locks used to protect struct members in struct ffs_cgcache:
 *	K	kernel lock
 *	I	immutable after mount setup
 *	a	cc_admission
 *	s	cc_state
 *	g	cc_gate_mtx
 */
struct ffs_cgcache {
	/* [I] filesystem containing the table */
	struct ufsmount *cc_ump;
	struct ffs_cgentry *cc_entries;	/* [I] cylinder-group lock table */
	struct mutex cc_summary;
	struct mutex cc_state;
	/* Serializes nested closes and changes to references while closed. */
	struct mutex cc_admission;
	struct cpumem *cc_cpus;		/* [I] */
	u_int cc_blocks;		/* [a] nested closes */
	/* cc_state protects fs_fmod and cc_generation. */
	uint64_t cc_generation;		/* [s] superblock change generation */
#ifdef UPC
	/* Serializes timeout scheduling and write-error diagnostics. */
	struct mutex cc_gate_mtx;
	/* [K] worker started, sampled unlocked */
	u_int cc_started;
	u_int cc_dead;			/* [g] */
	uint64_t cc_errors;		/* [g] count of write failures */
	struct timeval cc_last_error;	/* [g] */
	size_t cc_bytes;		/* [K] */
	size_t cc_worker_bytes;		/* [I] */
	size_t cc_image_limit;		/* [I] */
	u_int cc_cursor;		/* [K] */
	struct taskq *cc_taskq;		/* [I] */
	struct timeout cc_timeout;
	struct task cc_task;
#endif
};

void ffs_cg_begin(struct ffs_cgcache *);
void ffs_cg_end(struct ffs_cgcache *);
#ifdef UPC
int ffs_cg_budget_take(size_t);
void ffs_cg_budget_put(size_t);
void ffs_cg_backing_init(struct ffs_cgcache *);
void ffs_cg_storage_drop(struct ffs_cgcache *, struct ffs_cgentry *, int);
int ffs_cg_refill(struct ffs_cgcache *, struct ffs_cgentry *, u_int,
    struct vnode *, int);
#endif
#endif
