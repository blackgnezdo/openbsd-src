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

/* FFS cylinder-group locking for buffer and VM backing. */
#ifndef _UFS_FFS_CGCACHE_H_
#define _UFS_FFS_CGCACHE_H_

#ifdef UPC
#include <uvm/uvm_pc_backing.h>
#endif

struct buf;
struct cg;
struct inode;
struct mount;
struct ufsmount;
struct ffs_cgentry;
struct ffs_cgcache;

/*
 * ffs_cg_get locks the cylinder group until ffs_cg_put. Both preserve
 * the caller's kernel-lock state.
 */
/*
 * Locks used to protect struct members in struct ffs_cgref:
 *	p	private to the caller from ffs_cg_get to ffs_cg_put
 */
struct ffs_cgref {
	struct buf *cr_bp;		/* [p] busy disk buffer, when used */
	struct cg *cr_cg;		/* [p] cylinder-group bytes */
	struct ffs_cgentry *cr_entry;	/* [p] locked cylinder group */
	struct ffs_cgcache *cr_cache;	/* [p] mount cylinder-group table */
	struct inode *cr_inode;		/* [p] inode performing the operation */
#ifdef UPC
	struct uvm_pc_view cr_view;	/* [p] optional view of backing pages */
#endif
};

/* The caller holds the exclusive inode lock during the allocation scan. */
void ffs_cg_policy_enter(struct inode *);
void ffs_cg_policy_leave(struct inode *);

int ffs_cg_get(struct inode *, u_int, struct ffs_cgref *);
void ffs_cg_put(struct inode *, struct ffs_cgref *, int);
void ffs_cg_io_enter(struct ffs_cgref *);
void ffs_cg_io_leave(struct ffs_cgref *);
int ffs_cg_inited(struct ufsmount *, u_int, u_int32_t *);
void ffs_cg_summary_enter(struct ufsmount *);
void ffs_cg_summary_leave(struct ufsmount *);
void ffs_cg_state_enter(struct ufsmount *);
void ffs_cg_state_leave(struct ufsmount *);
uint64_t ffs_cg_generation(struct ufsmount *);
int ffs_cgcache_init(struct ufsmount *);
void ffs_cgcache_destroy(struct ufsmount *, int);
void ffs_cgcache_block(struct mount *);
void ffs_cgcache_unblock(struct mount *);
/* Outer operation pin accepts either kernel-lock state. */
void ffs_cgcache_hold(struct ufsmount *);
void ffs_cgcache_release(struct ufsmount *);
#ifdef UPC
void ffs_cgcache_stop(struct ufsmount *);
int ffs_cgcache_sync(struct ufsmount *, int);
int ffs_cgcache_reset(struct ufsmount *);
#else
static inline void
ffs_cgcache_stop(struct ufsmount *ump)
{
}

static inline int
ffs_cgcache_sync(struct ufsmount *ump, int waitfor)
{
	return 0;
}

static inline int
ffs_cgcache_reset(struct ufsmount *ump)
{
	return 0;
}
#endif
#define FFS_SUM_ENTER(ump) ffs_cg_summary_enter(ump)
#define FFS_SUM_LEAVE(ump) ffs_cg_summary_leave(ump)
#define FFS_STATE_ENTER(ump) ffs_cg_state_enter(ump)
#define FFS_STATE_LEAVE(ump) ffs_cg_state_leave(ump)
#endif
