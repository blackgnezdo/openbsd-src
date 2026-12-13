/*	$OpenBSD: ffs_extern.h,v 1.51 2024/10/08 02:58:26 jsg Exp $	*/
/*	$NetBSD: ffs_extern.h,v 1.4 1996/02/09 22:22:22 christos Exp $	*/

/*
 * Copyright (c) 1991, 1993, 1994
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
 *	@(#)ffs_extern.h	8.3 (Berkeley) 4/16/94
 */

#define FFS_CLUSTERREAD		1	/* cluster reading enabled */
#define FFS_CLUSTERWRITE	2	/* cluster writing enabled */
#define FFS_REALLOCBLKS		3	/* block reallocation enabled */
#define FFS_ASYNCFREE		4	/* asynchronous block freeing enabled */
#define	FFS_MAX_SOFTDEPS	5	/* maximum structs before slowdown */
#define	FFS_SD_TICKDELAY	6	/* ticks to pause during slowdown */
#define	FFS_SD_WORKLIST_PUSH	7	/* # of worklist cleanups */
#define	FFS_SD_BLK_LIMIT_PUSH	8	/* # of times block limit neared */
#define	FFS_SD_INO_LIMIT_PUSH	9	/* # of times inode limit neared */
#define	FFS_SD_BLK_LIMIT_HIT	10	/* # of times block slowdown imposed */
#define	FFS_SD_INO_LIMIT_HIT	11	/* # of times inode slowdown imposed */
#define	FFS_SD_SYNC_LIMIT_HIT	12	/* # of synchronous slowdowns imposed */
#define	FFS_SD_INDIR_BLK_PTRS	13	/* bufs redirtied as indir ptrs not written */
#define	FFS_SD_INODE_BITMAP	14	/* bufs redirtied as inode bitmap not written */
#define	FFS_SD_DIRECT_BLK_PTRS	15	/* bufs redirtied as direct ptrs not written */
#define	FFS_SD_DIR_ENTRY	16	/* bufs redirtied as dir entry cannot write */
#define	FFS_DIRHASH_DIRSIZE	17	/* min directory size, in bytes */
#define	FFS_DIRHASH_MAXMEM	18	/* max kvm to use, in bytes */
#define	FFS_DIRHASH_MEM		19	/* current mem usage, in bytes */
#define	FFS_FSYNC_FLUSH		20	/* flush eligible providers on sync */
#define	FFS_MAXID		21	/* number of valid ffs ids */

#define FFS_NAMES { \
	{ 0, 0 }, \
	{ 0, 0 }, \
	{ 0, 0 }, \
	{ 0, 0 }, \
	{ 0, 0 }, \
	{ 0, 0 }, \
	{ 0, 0 }, \
	{ 0, 0 }, \
	{ 0, 0 }, \
	{ 0, 0 }, \
	{ 0, 0 }, \
	{ 0, 0 }, \
	{ 0, 0 }, \
	{ 0, 0 }, \
	{ 0, 0 }, \
	{ 0, 0 }, \
	{ 0, 0 }, \
	{ "dirhash_dirsize", CTLTYPE_INT }, \
	{ "dirhash_maxmem", CTLTYPE_INT }, \
	{ "dirhash_mem", CTLTYPE_INT }, \
	{ "fsync_flush", CTLTYPE_INT }, \
}

struct buf;
struct fid;
struct fs;
struct inode;
struct mount;
struct nameidata;
struct proc;
struct statfs;
struct timeval;
struct ucred;
struct ufsmount;
struct vfsconf;
struct uio;
struct vnode;
struct vm_page;
struct mbuf;
struct cg;
struct vop_vfree_args;
#ifdef UPC
void ffs_cgcache_block(struct mount *);
void ffs_cgcache_unblock(struct mount *);
int ffs_sync_dev_cache(struct mount *);
#endif

extern const struct vops	ffs_vops;
#ifdef UPC
extern const struct vops	ffs_page_vops;
#endif
extern const struct vops	ffs_specvops;
extern const struct vops	ffs_fifovops;

/* ffs_alloc.c */
int ffs_alloc(struct inode *, daddr_t, daddr_t , int, struct ucred *,
		   daddr_t *);
int ffs_realloccg(struct inode *, daddr_t, daddr_t, int, int ,
		       struct ucred *, struct buf **, daddr_t *);
int ffs_inode_alloc(struct inode *, mode_t, struct ucred *, struct vnode **);
int ffs_inode_free(struct inode *, ufsino_t, mode_t);
int ffs_freefile(struct inode *, ufsino_t, mode_t);

int32_t ffs1_blkpref(struct inode *, daddr_t, int, int32_t *);
#ifdef FFS2
int64_t ffs2_blkpref(struct inode *, daddr_t, int, int64_t *);
#endif
int ffs_blkfree(struct inode *, daddr_t, long);
#define FFS_BLKFREE_BATCH 64
int ffs_blkfree_run(struct inode *, daddr_t, int);
void ffs_clusteracct(struct fs *, struct cg *, daddr_t, int);

/*
 * During regular-file block allocation, the caller keeps these ranges busy
 * while filling or copying them.
 */
#define FFS_PA_PREVIOUS	0x01
#define FFS_PA_TARGET	0x02
/* data retained in object pages, including the fragment tail */
#define FFS_PA_PAYLOAD	0x01
/* retain initialized data until the dirty map is installed */
#define FFS_PA_DEFER	0x02
/* caller initializes busy pages before releasing them */
#define FFS_PA_PAGES	0x04
/*
 * Locks used to protect struct members in struct ffs_pagealloc:
 *	p	private to the allocating thread
 */
struct ffs_pagealloc {
	/* Stable images of BUSY object pages, possibly in private buffers. */
	caddr_t	fpa_previous;		/* [p] initialized old EOF block */
	caddr_t	fpa_target;		/* [p] initialized target block */
	/* [p] vnode object containing the pages */
	struct uvm_object *fpa_object;
	off_t	fpa_previous_off, fpa_target_off;	/* [p] file offsets */
	/* [p] initialized lengths */
	size_t	fpa_previous_len, fpa_target_len;
	/*
	 * May-have-written mask, valid on success and failure. Not dirty state.
	 */
	/* [p] ranges possibly changed, including on error */
	int	fpa_modified;
	/* Describes the returned errno, excluding errors during cleanup. */
	/* [p] writeback error for the returned result */
	int	fpa_wb_error;
	int	fpa_flags;		/* [p] initialization mode */
	/* Data pointer installed, including before a failed metadata write. */
	daddr_t	fpa_published;		/* [p] installed target disk block */
	/* allocated byte count at the new disk address */
	size_t	fpa_allocated;		/* [p] */
	/* Old EOF can commit before a subsequent target allocation fails. */
	/* [p] installed disk block for old EOF */
	daddr_t	fpa_previous_published;
	size_t	fpa_previous_allocated;	/* [p] bytes allocated for old EOF */
};
/*
 * The first block lookup is valid for one ffs_write_pages iteration while the
 * vnode stays exclusively locked from write_alloc through prepare_write.
 * Allocation, truncate and reload must hold that lock to change the block
 * pointers. The hint expires on any such change or vnode unlock. Dropping just
 * the kernel lock for copying or I/O leaves the vnode locked.
 */
/* p: private to the calling thread, while the vnode stays locked. */
struct ffs_bmap_hint {
	daddr_t	ub_lbn, ub_bn;		/* [p] */
	int	ub_valid;		/* [p] */
};
#ifdef UPC
struct bio_provider *ffs_pageio_provider(struct vnode *);
int ffs_pageio_phys_pages(struct inode *, daddr_t, off_t, struct vm_page **,
    int, size_t, size_t);
#endif
int ffs_pageio(struct vnode *, caddr_t, off_t, size_t, int, int);
int ffs_readahead_pages(void *);
int ffs_vop_pageio(void *);
int ffs_vop_pagemap(void *);
struct uvm_pc_window;
int ffs_pagemap(struct vnode *, struct uvm_pc_window *);
void ffs_page_resize_commit(struct vnode *, off_t);
off_t ffs_page_flush_end(struct vnode *, off_t);
int ffs_vop_pageprepare(void *);
int ffs_prepare_page_backing(struct vnode *, off_t, size_t, off_t,
    struct ucred *, int);
int ffs_prepare_write_backing(struct vnode *, off_t, size_t, struct ucred *,
    int, size_t *, struct ffs_bmap_hint *);
int ffs_write_user_block(struct vnode *, struct uio *, size_t, struct ucred *,
    int, size_t *, struct ffs_bmap_hint *, int *, struct uvm_object *);
int ffs_write_new_block(struct vnode *, struct uio *, size_t, struct ucred *,
    int, size_t *, struct ffs_bmap_hint *);
int ffs_truncate_page_tail(struct inode *, off_t, struct ucred *, int,
    int *, int *);
int ffs_truncate_report(struct inode *, off_t, int, struct ucred *,
    int *);
int ffs_pageio_phys(struct inode *, daddr_t, off_t, caddr_t, size_t, int);
int ffs_pageio_phys_report(struct inode *, daddr_t, off_t, caddr_t, size_t,
    int, int *);
int ffs_pagealloc(struct inode *, off_t, int, struct ucred *, int,
    struct ffs_pagealloc *);
int ffs_realloccg_pages(struct inode *, daddr_t, daddr_t, int, int,
    struct ucred *, caddr_t, int, daddr_t *, int *);
int ffs_balloc_pages(struct inode *, off_t, int, struct ucred *, int,
    struct ffs_pagealloc *);

/* ffs_balloc.c */
int ffs_balloc(struct inode *, off_t, int, struct ucred *, int, struct buf **);
int ffs_balloc_report(struct inode *, off_t, int, struct ucred *, int,
    struct buf **, int *);

/* ffs_inode.c */
#define FFS_UPDATE_FORCE	2 /* Allocation rollback ignores MNT_ASYNC. */
int ffs_init(struct vfsconf *);
int ffs_update(struct inode *, int);
int ffs_truncate(struct inode *, off_t, int, struct ucred *);

/* ffs_subr.c */
int  ffs_bufatoff(struct inode *, off_t, char **, struct buf **);
void ffs_fragacct(struct fs *, int, int32_t[], int);
int  ffs_isfreeblock(struct fs *, u_char *, daddr_t);
int  ffs_isblock(struct fs *, u_char *, daddr_t);
void ffs_clrblock(struct fs *, u_char *, daddr_t);
void ffs_setblock(struct fs *, u_char *, daddr_t);
int  ffs_vinit(struct mount *, struct vnode **);

/* ffs_vfsops.c */
int ffs_mountroot(void);
int ffs_set_rw(struct mount *);
int ffs_mount(struct mount *, const char *, void *, struct nameidata *,
		   struct proc *);
int ffs_reload(struct mount *, struct ucred *, struct proc *);
int ffs_mountfs(struct vnode *, struct mount *, struct proc *);
int ffs_oldfscompat(struct fs *);
int ffs_unmount(struct mount *, int, struct proc *);
int ffs_flushfiles(struct mount *, int, struct proc *);
int ffs_statfs(struct mount *, struct statfs *, struct proc *);
int ffs_sync(struct mount *, int, int, struct ucred *, struct proc *);
int ffs_vget(struct mount *, ino_t, struct vnode **);
int ffs_fhget(struct mount *, ino_t, struct vnode **);
int ffs_fhtovp(struct mount *, struct fid *, struct vnode **);
int ffs_vptofh(struct vnode *, struct fid *);
int ffs_sysctl(int *, u_int, void *, size_t *, void *, size_t,
		    struct proc *);
int ffs_sbupdate(struct ufsmount *, int);

/* ffs_vnops.c */
int ffs_read(void *);
int ffs_readlink(void *);
int ffs_write(void *);
int ffs_fsync(void *);
int ffs_reclaim(void *);
int ffsfifo_reclaim(void *);

/*
 * Soft dependency function prototypes.
 */

struct vop_vfree_args;
struct vop_fsync_args;

extern struct pool ffs_ino_pool;	/* memory pool for inodes */
extern struct pool ffs_dinode1_pool;	/* memory pool for UFS1 dinodes */
#ifdef FFS2
extern struct pool ffs_dinode2_pool;	/* memory pool for UFS2 dinodes */
#endif
