/*	$OpenBSD: ffs_alloc.c,v 1.115 2024/02/03 18:51:58 beck Exp $	*/
/*	$NetBSD: ffs_alloc.c,v 1.11 1996/05/11 18:27:09 mycroft Exp $	*/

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

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/vnode.h>
#include <sys/mount.h>
#include <sys/syslog.h>
#include <sys/stdint.h>
#include <sys/time.h>

#include <uvm/uvm.h>
#include <uvm/uvm_vnode.h>

#include <ufs/ufs/quota.h>
#include <ufs/ufs/inode.h>
#include <ufs/ufs/ufsmount.h>
#include <ufs/ufs/ufs_extern.h>

#include <ufs/ffs/fs.h>
#include <ufs/ffs/ffs_extern.h>
#include <ufs/ffs/ffs_cgcache.h>

#define ffs_fserr(fs, uid, cp) do {				\
	log(LOG_ERR, "uid %u on %s: %s\n", (uid),		\
	    (fs)->fs_fsmnt, (cp));				\
} while (0)

/* Terminal reserve denial, distinct from an exhausted CG (zero). */
#define FFS_ALLOC_NOSPACE	((daddr_t)-1)

daddr_t		ffs_alloccg(struct inode *, u_int, daddr_t, int, int);
daddr_t		ffs_alloccgblk(struct inode *, struct cg *, daddr_t, int, int);
ufsino_t	ffs_dirpref(struct inode *);
daddr_t		ffs_fragextend(struct inode *, u_int, daddr_t, int, int, int);
daddr_t		ffs_hashalloc(struct inode *, u_int, daddr_t, int, int,
		    daddr_t (*)(struct inode *, u_int, daddr_t, int, int));
daddr_t		ffs_nodealloccg(struct inode *, u_int, daddr_t, int, int);
daddr_t		ffs_mapsearch(struct fs *, struct cg *, daddr_t, int);

static const struct timeval	fserr_interval = { 2, 0 };


/* The same mutex protects reads and updates of the cylinder-group totals. */
static int64_t
ffs_alloc_available(struct inode *ip)
{
	int64_t available;

	FFS_SUM_ENTER(ip->i_ump);
	available = freespace(ip->i_fs, ip->i_fs->fs_minfree);
	FFS_SUM_LEAVE(ip->i_ump);
	return available;
}

static int64_t
ffs_alloc_count(struct inode *ip, u_int cg, int which)
{
	struct fs *fs = ip->i_fs;
	int64_t count;

	FFS_SUM_ENTER(ip->i_ump);
	if (which == 0)
		count = fs->fs_cstotal.cs_nbfree;
	else if (which == 1)
		count = fs->fs_cstotal.cs_nifree;
	else if (which == 2)
		count = fs->fs_cs(fs, cg).cs_nbfree;
	else if (which == 3)
		count = fs->fs_cs(fs, cg).cs_nifree;
	else
		count = fs->fs_cs(fs, cg).cs_nffree;
	FFS_SUM_LEAVE(ip->i_ump);
	return count;
}

/* Preference snapshots may be stale. The selected CG is rechecked. */
static void
ffs_alloc_totals(struct inode *ip, struct csum_total *total)
{
	FFS_SUM_ENTER(ip->i_ump);
	*total = ip->i_fs->fs_cstotal;
	FFS_SUM_LEAVE(ip->i_ump);
}

/*
 * cc_summary protects the copy of up to sixteen summaries. An operation
 * reference keeps the array and geometry valid while a group is selected
 * without the mutex. Allocation in the selected group rechecks its bitmap and
 * reserves.
 */
#define FFS_PREF_BATCH 16
struct ffs_prefscan {
	u_int ps_first;
	u_int ps_count;
	struct csum ps_summary[FFS_PREF_BATCH];
	u_int8_t ps_contigdirs[FFS_PREF_BATCH];
};

static u_int8_t
ffs_pref_summary(struct inode *ip, u_int cg, struct ffs_prefscan *scan,
    struct csum *summary)
{
	struct fs *fs = ip->i_fs;
	u_int count;

	KASSERT(cg < fs->fs_ncg);

	if (cg < scan->ps_first || cg - scan->ps_first >= scan->ps_count) {
		count = MIN(FFS_PREF_BATCH, fs->fs_ncg - cg);
		FFS_SUM_ENTER(ip->i_ump);
		memcpy(scan->ps_summary, &fs->fs_cs(fs, cg),
		    count * sizeof(scan->ps_summary[0]));
		memcpy(scan->ps_contigdirs, &fs->fs_contigdirs[cg], count);
		FFS_SUM_LEAVE(ip->i_ump);
		scan->ps_first = cg;
		scan->ps_count = count;
	}
	*summary = scan->ps_summary[cg - scan->ps_first];
	return scan->ps_contigdirs[cg - scan->ps_first];
}

/*
 * Allocate a block in the file system.
 *
 * The size of the requested block is given, which must be some
 * multiple of fs_fsize and <= fs_bsize.
 * A preference may be optionally specified. If a preference is given
 * the following hierarchy is used to allocate a block:
 *   1) allocate the requested block.
 *   2) allocate a rotationally optimal block in the same cylinder.
 *   3) allocate a block in the same cylinder group.
 *   4) quadratically rehash into other cylinder groups, until an
 *      available block is located.
 * If no block preference is given the following hierarchy is used
 * to allocate a block:
 *   1) allocate a block in the cylinder group that contains the
 *      inode for the file.
 *   2) quadratically rehash into other cylinder groups, until an
 *      available block is located.
 *
 * The operation pin retains geometry and joins mount policy changes. Hold the
 * inode lock exclusively for allocation and i_mtx when updating the inode.
 * Bitmap and search work holds one CG with a short shared summary debit. No
 * cylinder-group or summary lock is held during quota work or inode updates.
 */
static int
ffs_alloc_locked(struct inode *ip, daddr_t lbn, daddr_t bpref, int size,
    struct ucred *cred, daddr_t *bnp)
{
	static struct timeval fsfull_last;
	struct fs *fs = ip->i_fs;
	daddr_t bno;
	u_int cg;
	int minfrags, error, held;

	KASSERT(rrw_status(&ip->i_lock) == RW_WRITE);

	*bnp = 0;
#ifdef DIAGNOSTIC
	if ((u_int)size > fs->fs_bsize || fragoff(fs, size) != 0) {
		printf("dev = 0x%x, bsize = %d, size = %d, fs = %s\n",
		    ip->i_dev, fs->fs_bsize, size, fs->fs_fsmnt);
		panic("ffs_alloc: bad size");
	}
	if (cred == NOCRED)
		panic("ffs_alloc: missing credential");
#endif
	minfrags = cred->cr_uid != 0 ? numfrags(fs, size) : 0;
	if (size == fs->fs_bsize && ffs_alloc_count(ip, 0, 0) == 0)
		goto nospace;
	if (minfrags != 0 && ffs_alloc_available(ip) < minfrags)
		goto nospace;
	if ((error = ufs_quota_alloc_blocks(ip, btodb(size), cred)) != 0)
		return error;

	/*
	 * Start allocation in the preferred block's cylinder group or
	 * in the inode's cylinder group if no preference was specified.
	 */
	if (bpref >= fs->fs_size)
		bpref = 0;
	cg = bpref == 0 ? ino_to_cg(fs, ip->i_number) : dtog(fs, bpref);
	bno = ffs_hashalloc(ip, cg, bpref, size, minfrags, ffs_alloccg);
	if (bno > 0) {
		mtx_enter(&ip->i_mtx);
		DIP_ADD(ip, blocks, btodb(size));
		UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
		mtx_leave(&ip->i_mtx);
		*bnp = bno;
		return 0;
	}
	(void)ufs_quota_free_blocks(ip, btodb(size), cred);
nospace:
	held = vfs_kernel_enter();
	if (ratecheck(&fsfull_last, &fserr_interval)) {
		ffs_fserr(fs, cred->cr_uid, "file system full");
		uprintf("\n%s: write failed, file system is full\n",
		    fs->fs_fsmnt);
	}
	if (held)
		KERNEL_UNLOCK();
	return ENOSPC;
}

int
ffs_alloc(struct inode *ip, daddr_t lbn, daddr_t bpref, int size,
    struct ucred *cred, daddr_t *bnp)
{
	int result;

	ffs_cgcache_hold(ip->i_ump);
	result = ffs_alloc_locked(ip, lbn, bpref, size, cred, bnp);
	ffs_cgcache_release(ip->i_ump);
	return result;
}

/*
 * Reallocate a fragment to a bigger size
 *
 * The number and size of the old block is given, and a preference
 * and new size is also specified. The allocator attempts to extend
 * the original block. Failing that, the regular block allocator is
 * invoked to get an appropriate block.
 */
static int
ffs_realloccg1_locked(struct inode *ip, daddr_t lbprev, daddr_t bpref, int osize,
    int nsize, struct ucred *cred, struct buf **bpp, daddr_t *blknop,
    caddr_t data, int defer, int *recorded)
{
	static struct timeval fsfull_last;
	struct fs *fs;
	struct csum_total total;
	struct buf *bp = NULL;
	daddr_t quota_updated = 0;
	int minfrags, request, error, held;
#ifdef UPC
	int tail;
#endif
	u_int cg;
	daddr_t bprev, bno;

	KASSERT(rrw_status(&ip->i_lock) == RW_WRITE);

	if (recorded != NULL)
		*recorded = 0;
	if (bpp != NULL)
		*bpp = NULL;
	fs = ip->i_fs;
#ifdef DIAGNOSTIC
	if ((u_int)osize > fs->fs_bsize || fragoff(fs, osize) != 0 ||
	    (u_int)nsize > fs->fs_bsize || fragoff(fs, nsize) != 0) {
		printf(
		    "dev = 0x%x, bsize = %d, osize = %d, nsize = %d, fs = %s\n",
		    ip->i_dev, fs->fs_bsize, osize, nsize, fs->fs_fsmnt);
		panic("ffs_realloccg: bad size");
	}
	if (cred == NOCRED)
		panic("ffs_realloccg: missing credential");
#endif /* DIAGNOSTIC */
	minfrags = cred->cr_uid != 0 ? numfrags(fs, nsize - osize) : 0;
	if (minfrags != 0 && ffs_alloc_available(ip) < minfrags)
		goto nospace;

	bprev = DIP(ip, db[lbprev]);

	if (bprev == 0) {
		printf("dev = 0x%x, bsize = %d, bprev = %lld, fs = %s\n",
		    ip->i_dev, fs->fs_bsize, (long long)bprev, fs->fs_fsmnt);
		panic("ffs_realloccg: bad bprev");
	}

	/*
	 * Allocate the extra space in the buffer.
	 */
	if (bpp != NULL) {
		if ((error = bread(ITOV(ip), lbprev,
		    fs->fs_bsize, &bp)) != 0)
			goto error;
		buf_adjcnt(bp, osize);
	}

	if ((error = ufs_quota_alloc_blocks(ip, btodb(nsize - osize), cred))
	    != 0)
		goto error;

	quota_updated = btodb(nsize - osize);

	/*
	 * Check for extension in the existing location.
	 */
	cg = dtog(fs, bprev);
	bno = ffs_fragextend(ip, cg, bprev, osize, nsize, minfrags);
	if (bno == FFS_ALLOC_NOSPACE)
		goto nospace;
	if (bno > 0) {
#ifdef UPC
		if (data != NULL) {
			tail = MIN(osize, blkoff(fs, DIP(ip, size)));
			memset(data + tail, 0, nsize - tail);
			error = defer ? 0 : ffs_pageio_phys_report(ip, fsbtodb(fs, bno),
			    lblktosize(fs, lbprev), data, nsize, UIO_WRITE, recorded);
			if (error != 0) {
				(void)ffs_blkfree(ip, bno + numfrags(fs, osize),
				    nsize - osize);
				goto error;
			}
		}
#endif
		mtx_enter(&ip->i_mtx);
		DIP_ADD(ip, blocks, btodb(nsize - osize));
		UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
		mtx_leave(&ip->i_mtx);
		if (bpp != NULL) {
			if (bp->b_blkno != fsbtodb(fs, bno))
				panic("ffs_realloccg: bad blockno");
#ifdef DIAGNOSTIC
			if (nsize > bp->b_bufsize)
				panic("ffs_realloccg: small buf");
#endif
			buf_adjcnt(bp, nsize);
			bp->b_flags |= B_DONE;
			memset(bp->b_data + osize, 0, nsize - osize);
			*bpp = bp;
		}
		if (blknop != NULL) {
			*blknop = bno;
		}
		return (0);
	}
	/*
	 * Allocate a new disk location.
	 */
	if (bpref >= fs->fs_size)
		bpref = 0;
	ffs_alloc_totals(ip, &total);
	FFS_STATE_ENTER(ip->i_ump);
	switch (fs->fs_optim) {
	case FS_OPTSPACE:
		/*
		 * Allocate an exact sized fragment. Although this makes
		 * best use of space, we will waste time relocating it if
		 * the file continues to grow. If the fragmentation is
		 * less than half of the minimum free reserve, we choose
		 * to begin optimizing for time.
		 */
		request = nsize;
		if (fs->fs_minfree < 5 ||
		    total.cs_nffree >
		    fs->fs_dsize * fs->fs_minfree / (2 * 100))
			break;
		fs->fs_optim = FS_OPTTIME;
		break;
	case FS_OPTTIME:
		/*
		 * At this point we have discovered a file that is trying to
		 * grow a small fragment to a larger fragment. To save time,
		 * we allocate a full sized block, then free the unused portion.
		 * If the file continues to grow, the `ffs_fragextend' call
		 * above will be able to grow it in place without further
		 * copying. If aberrant programs cause disk fragmentation to
		 * grow within 2% of the free reserve, we choose to begin
		 * optimizing for space.
		 */
		request = fs->fs_bsize;
		if (total.cs_nffree <
		    fs->fs_dsize * (fs->fs_minfree - 2) / 100)
			break;
		fs->fs_optim = FS_OPTSPACE;
		break;
	default:
		printf("dev = 0x%x, optim = %d, fs = %s\n",
		    ip->i_dev, fs->fs_optim, fs->fs_fsmnt);
		panic("ffs_realloccg: bad optim");
		/* NOTREACHED */
	}
	FFS_STATE_LEAVE(ip->i_ump);
	/*
	 * Relocation needs space for the entire new allocation until
	 * initialization succeeds and the old allocation can be freed. Quota
	 * charges only the increase. Recheck the temporary space requirement
	 * under cc_summary before reducing the free count.
	 */
	minfrags = cred->cr_uid != 0 ? numfrags(fs, request) : 0;
	bno = ffs_hashalloc(ip, cg, bpref, request, minfrags, ffs_alloccg);
	if (bno <= 0)
		goto nospace;

#ifdef UPC
	if (data != NULL) {
		tail = MIN(osize, blkoff(fs, DIP(ip, size)));
		memset(data + tail, 0, nsize - tail);
		error = defer ? 0 : ffs_pageio_phys_report(ip, fsbtodb(fs, bno),
		    lblktosize(fs, lbprev), data, nsize, UIO_WRITE, recorded);
		if (error != 0) {
			/* No block pointer yet refers to this disk address. */
			(void)ffs_blkfree(ip, bno, request);
			goto error;
		}
	} else
#endif
	if (bpp != NULL) {
		(void)uvm_vnp_uncache(ITOV(ip));
	}
	/*
	 * The pages stay BUSY until balloc installs the new block pointer and
	 * the caller records its exact disk map and dirty charge. The caller
	 * removed the old map before entering here, so pageout cannot use the
	 * storage freed below.
	 */
	(void)ffs_blkfree(ip, bprev, (long)osize);
	if (nsize < request)
		(void)ffs_blkfree(ip, bno + numfrags(fs, nsize),
		    (long)(request - nsize));
	mtx_enter(&ip->i_mtx);
	DIP_ADD(ip, blocks, btodb(nsize - osize));
	UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
	mtx_leave(&ip->i_mtx);
	if (bpp != NULL) {
		bp->b_blkno = fsbtodb(fs, bno);
#ifdef DIAGNOSTIC
		if (nsize > bp->b_bufsize)
			panic("ffs_realloccg: small buf 2");
#endif
		buf_adjcnt(bp, nsize);
		bp->b_flags |= B_DONE;
		memset(bp->b_data + osize, 0, nsize - osize);
		*bpp = bp;
	}
	if (blknop != NULL) {
		*blknop = bno;
	}
	return (0);

nospace:
	held = vfs_kernel_enter();
	if (ratecheck(&fsfull_last, &fserr_interval)) {
		ffs_fserr(fs, cred->cr_uid, "file system full");
		uprintf("\n%s: write failed, file system is full\n",
		    fs->fs_fsmnt);
	}
	if (held)
		KERNEL_UNLOCK();
	error = ENOSPC;

error:
	if (bp != NULL) {
		brelse(bp);
		bp = NULL;
	}

 	/*
	 * Restore user's disk quota because allocation failed.
	 */
	if (quota_updated != 0)
		(void)ufs_quota_free_blocks(ip, quota_updated, cred);

	return error;
}

static int
ffs_realloccg1(struct inode *ip, daddr_t lbprev, daddr_t bpref, int osize,
    int nsize, struct ucred *cred, struct buf **bpp, daddr_t *blknop,
    caddr_t data, int defer, int *recorded)
{
	int result;

	ffs_cgcache_hold(ip->i_ump);
	result = ffs_realloccg1_locked(ip, lbprev, bpref, osize, nsize, cred,
	    bpp, blknop, data, defer, recorded);
	ffs_cgcache_release(ip->i_ump);
	return result;
}

int
ffs_realloccg(struct inode *ip, daddr_t lbn, daddr_t pref, int osize,
    int nsize, struct ucred *cred, struct buf **bpp, daddr_t *newb)
{
	KASSERT(bpp != NULL);
	return (ffs_realloccg1(ip, lbn, pref, osize, nsize, cred, bpp,
	    newb, NULL, 0, NULL));
}

/*
 * A supplied image contains the old EOF block. With deferred output the
 * caller may keep its pages busy and initialize them before release.
 */
#ifdef UPC
int
ffs_realloccg_pages(struct inode *ip, daddr_t lbn, daddr_t pref, int osize,
    int nsize, struct ucred *cred, caddr_t data, int defer, daddr_t *newb,
    int *recorded)
{
	KASSERT(data != NULL || defer);
	return (ffs_realloccg1(ip, lbn, pref, osize, nsize, cred, NULL,
	    newb, data, defer, recorded));
}
#endif

/*
 * Allocate an inode in the file system.
 *
 * If allocating a directory, use ffs_dirpref to select the inode.
 * If allocating in a directory, the following hierarchy is followed:
 *   1) allocate the preferred inode.
 *   2) allocate an inode in the same cylinder group.
 *   3) quadratically rehash into other cylinder groups, until an
 *      available inode is located.
 * If no inode preference is given the following hierarchy is used
 * to allocate an inode:
 *   1) allocate an inode in cylinder group 0.
 *   2) quadratically rehash into other cylinder groups, until an
 *      available inode is located.
 */
static int
ffs_inode_alloc_locked(struct inode *pip, mode_t mode, struct ucred *cred,
    struct vnode **vpp)
{
	static struct timeval fsnoinodes_last;
	struct vnode *pvp = ITOV(pip);
	struct fs *fs;
	struct inode *ip;
	struct ufs_quota_reservation qr;

	ufsino_t ino, ipref;
	u_int cg;
	u_int32_t gen;
	int error, held;

	KASSERT(rrw_status(&pip->i_lock) == RW_WRITE);
	*vpp = NULL;
	fs = pip->i_fs;
	if (ffs_alloc_count(pip, 0, 1) == 0)
		goto noinodes;

	/*
	 * Both create paths charge the new inode's UID and its parent
	 * directory's GID.
	 */
	error = ufs_quota_inode_reserve(pip, cred->cr_uid, DIP(pip, gid),
	    cred, &qr);
	if (error != 0)
		return error;

	if ((mode & IFMT) == IFDIR)
		ipref = ffs_dirpref(pip);
	else
		ipref = pip->i_number;
	if (ipref >= fs->fs_ncg * fs->fs_ipg)
		ipref = 0;
	cg = ino_to_cg(fs, ipref);

	/*
	 * Track number of dirs created one after another
	 * in a same cg without intervening by files.
	 */
	FFS_SUM_ENTER(pip->i_ump);
	if ((mode & IFMT) == IFDIR) {
		if (fs->fs_contigdirs[cg] < 255)
			fs->fs_contigdirs[cg]++;
	} else {
		if (fs->fs_contigdirs[cg] > 0)
			fs->fs_contigdirs[cg]--;
	}
	FFS_SUM_LEAVE(pip->i_ump);
	ino = (ufsino_t)ffs_hashalloc(pip, cg, ipref, mode, 0, ffs_nodealloccg);
	if (ino == 0) {
		ufs_quota_inode_cancel(pip, &qr);
		goto noinodes;
	}
	error = VFS_VGET(pvp->v_mount, ino, vpp);
	if (error) {
		ffs_inode_free(pip, ino, mode);
		ufs_quota_inode_cancel(pip, &qr);
		return (error);
	}

	ip = VTOI(*vpp);

	if (DIP(ip, mode)) {
		printf("mode = 0%o, inum = %u, fs = %s\n",
		    DIP(ip, mode), ip->i_number, fs->fs_fsmnt);
		panic("ffs_valloc: dup alloc");
	}

	if (DIP(ip, blocks)) {
		printf("free inode %s/%d had %lld blocks\n",
		    fs->fs_fsmnt, ino, (long long)DIP(ip, blocks));
		mtx_enter(&ip->i_mtx);
		DIP_ASSIGN(ip, blocks, 0);
		mtx_leave(&ip->i_mtx);
	}

	mtx_enter(&ip->i_mtx);
	DIP_ASSIGN(ip, flags, 0);
	DIP_ASSIGN(ip, uid, cred->cr_uid);
	DIP_ASSIGN(ip, gid, DIP(pip, gid));
	mtx_leave(&ip->i_mtx);
	ufs_quota_inode_attach(ip, &qr);

	/*
	 * Set up a new generation number for this inode.
	 * On wrap, we make sure to assign a number != 0 and != UINT_MAX
	 * (the original value).
	 */
	gen = DIP(ip, gen);
	if (gen != 0)
		gen++;
	while (gen == 0)
		gen = arc4random_uniform(UINT_MAX);
	mtx_enter(&ip->i_mtx);
	DIP_ASSIGN(ip, gen, gen);
	mtx_leave(&ip->i_mtx);

	return (0);

noinodes:
	held = vfs_kernel_enter();
	if (ratecheck(&fsnoinodes_last, &fserr_interval)) {
		ffs_fserr(fs, cred->cr_uid, "out of inodes");
		uprintf("\n%s: create/symlink failed, no inodes free\n",
		    fs->fs_fsmnt);
	}
	if (held)
		KERNEL_UNLOCK();
	return (ENOSPC);
}

int
ffs_inode_alloc(struct inode *pip, mode_t mode, struct ucred *cred,
    struct vnode **vpp)
{
	int result;

	ffs_cgcache_hold(pip->i_ump);
	result = ffs_inode_alloc_locked(pip, mode, cred, vpp);
	ffs_cgcache_release(pip->i_ump);
	return result;
}

/*
 * Find a cylinder group to place a directory.
 *
 * The policy implemented by this algorithm is to allocate a
 * directory inode in the same cylinder group as its parent
 * directory, but also to reserve space for its files inodes
 * and data. Restrict the number of directories which may be
 * allocated one after another in the same cylinder group
 * without intervening allocation of files.
 *
 * If we allocate a first level directory then force allocation
 * in another cylinder group.
 */
ufsino_t
ffs_dirpref(struct inode *pip)
{
	struct fs *fs = pip->i_fs;
	struct csum_total total;
	struct csum cs;
	struct ffs_prefscan scan;

	ufsino_t result;
	int root;
	u_int8_t contigdirs;
	u_int cg, prefcg, dirsize, cgsize;
	u_int avgifree, avgbfree, avgndir, curdirsize;
	u_int minifree, minbfree, maxndir, mincg, minndir, maxcontigdirs;

	KASSERT(rrw_status(&pip->i_lock) == RW_WRITE);
	root = (ITOV(pip)->v_flag & VROOT) != 0;
	prefcg = ino_to_cg(fs, pip->i_number);
	scan.ps_first = scan.ps_count = 0;
	ffs_cg_policy_enter(pip);
	ffs_alloc_totals(pip, &total);
	avgifree = total.cs_nifree / fs->fs_ncg;
	avgbfree = total.cs_nbfree / fs->fs_ncg;
	avgndir = total.cs_ndir / fs->fs_ncg;
	/*
	 * Spread first-level directories among cylinder groups. Start
	 * at a random group so ties do not favor the first group.
	 */
	if (root) {
		prefcg = arc4random_uniform(fs->fs_ncg);
		mincg = prefcg;
		minndir = fs->fs_ipg;
		for (cg = prefcg; cg < fs->fs_ncg; cg++) {
			ffs_pref_summary(pip, cg, &scan, &cs);
			if (cs.cs_ndir < minndir && cs.cs_nifree >= avgifree &&
			    cs.cs_nbfree >= avgbfree) {
				mincg = cg;
				minndir = cs.cs_ndir;
			}
		}
		for (cg = 0; cg < prefcg; cg++) {
			ffs_pref_summary(pip, cg, &scan, &cs);
			if (cs.cs_ndir < minndir && cs.cs_nifree >= avgifree &&
			    cs.cs_nbfree >= avgbfree) {
				mincg = cg;
				minndir = cs.cs_ndir;
			}
		}
		cg = mincg;
		goto out;
	}

	/*
	 * Limit the number of directories in one cylinder group and
	 * reserve space and inodes for the files in those directories.
	 */
	maxndir = min(avgndir + fs->fs_ipg / 16, fs->fs_ipg);
	minifree = avgifree - avgifree / 4;
	if (minifree < 1)
		minifree = 1;
	minbfree = avgbfree - avgbfree / 4;
	if (minbfree < 1)
		minbfree = 1;
	cgsize = fs->fs_fsize * fs->fs_fpg;
	dirsize = fs->fs_avgfilesize * fs->fs_avgfpdir;
	curdirsize = avgndir ? (cgsize - avgbfree * fs->fs_bsize) / avgndir : 0;
	if (dirsize < curdirsize)
		dirsize = curdirsize;
	if (dirsize <= 0)
		maxcontigdirs = 0;
	else
		maxcontigdirs = min(avgbfree * fs->fs_bsize / dirsize, 255);
	if (fs->fs_avgfpdir > 0)
		maxcontigdirs = min(maxcontigdirs, fs->fs_ipg / fs->fs_avgfpdir);
	if (maxcontigdirs == 0)
		maxcontigdirs = 1;

	/*
	 * Scan forward from the preferred cylinder group looking for a
	 * group that meets our criteria. If we get to the last group
	 * without finding one, start again at the beginning of the
	 * filesystem.
	 *
	 * While it might seem sensible to scan backwards or to alternate
	 * looking forward and backward, this fails badly when the
	 * filesystem is nearly full. We first search all the areas that
	 * have no space and finally try the one preceding them. We repeat
	 * this on every request and for the last block end up searching
	 * the entire filesystem. By wrapping to the front, successive
	 * forward searches visit new cylinder groups instead.
	 */
	for (cg = prefcg; cg < fs->fs_ncg; cg++) {
		contigdirs = ffs_pref_summary(pip, cg, &scan, &cs);
		if (cs.cs_ndir < maxndir && cs.cs_nifree >= minifree &&
		    cs.cs_nbfree >= minbfree &&
		    contigdirs < maxcontigdirs)
			goto out;
	}
	for (cg = 0; cg < prefcg; cg++) {
		contigdirs = ffs_pref_summary(pip, cg, &scan, &cs);
		if (cs.cs_ndir < maxndir && cs.cs_nifree >= minifree &&
		    cs.cs_nbfree >= minbfree &&
		    contigdirs < maxcontigdirs)
			goto out;
	}

	/* If space is short, settle for a group with enough free inodes. */
	for (cg = prefcg; cg < fs->fs_ncg; cg++) {
		ffs_pref_summary(pip, cg, &scan, &cs);
		if (cs.cs_nifree >= avgifree)
			goto out;
	}
	for (cg = 0; cg < prefcg; cg++) {
		ffs_pref_summary(pip, cg, &scan, &cs);
		if (cs.cs_nifree >= avgifree)
			goto out;
	}
out:
	result = fs->fs_ipg * cg;
	ffs_cg_policy_leave(pip);
	return result;
}

/*
 * Select the desired position for the next block in a file.  The file is
 * logically divided into sections. The first section is composed of the
 * direct blocks. Each additional section contains fs_maxbpg blocks.
 *
 * If no blocks have been allocated in the first section, the policy is to
 * request a block in the same cylinder group as the inode that describes
 * the file. The first indirect is allocated immediately following the last
 * direct block and the data blocks for the first indirect immediately
 * follow it.
 *
 * If no blocks have been allocated in any other section, the indirect
 * block(s) are allocated in the same cylinder group as its inode in an
 * area reserved immediately following the inode blocks. The policy for
 * the data blocks is to place them in a cylinder group with a greater than
 * average number of free blocks. An appropriate cylinder group is found
 * by using a rotor that sweeps the cylinder groups. When a new group of
 * blocks is needed, the sweep begins in the cylinder group following the
 * cylinder group from which the previous allocation was made. The sweep
 * continues until a cylinder group with greater than the average number
 * of free blocks is found. If the allocation is for the first block in an
 * indirect block, the information on the previous allocation is unavailable;
 * here a best guess is made based upon the logical block number being
 * allocated.
 */
static int32_t
ffs1_blkpref_locked(struct inode *ip, daddr_t lbn, int indx, int32_t *bap)
{
	struct fs *fs;
	struct csum_total total;
	struct csum cs;
	struct ffs_prefscan scan;
	u_int cg, inocg;
	u_int avgbfree, startcg;
	uint32_t pref;

	KASSERT(rrw_status(&ip->i_lock) == RW_WRITE);
	KASSERT(indx <= 0 || bap != NULL);
	fs = ip->i_fs;
	/*
	 * Allocation of indirect blocks is indicated by passing negative
	 * values in indx: -1 for single indirect, -2 for double indirect,
	 * -3 for triple indirect. As noted below, we attempt to allocate
	 * the first indirect inline with the file data. For all later
	 * indirect blocks, the data is often allocated in other cylinder
	 * groups. However to speed random file access and to speed up
	 * fsck, the filesystem reserves the first fs_metaspace blocks
	 * (typically half of fs_minfree) of the data area of each cylinder
	 * group to hold these later indirect blocks.
	 */
	inocg = ino_to_cg(fs, ip->i_number);
	if (indx < 0) {
		/*
		 * Our preference for indirect blocks is the zone at the
		 * beginning of the inode's cylinder group data area that
		 * we try to reserve for indirect blocks.
		 */
		pref = cgmeta(fs, inocg);
		/*
		 * If we are allocating the first indirect block, try to
		 * place it immediately following the last direct block.
		 */
		if (indx == -1 && lbn < NDADDR + NINDIR(fs) &&
		    ip->i_din1->di_db[NDADDR - 1] != 0)
			pref = ip->i_din1->di_db[NDADDR - 1] + fs->fs_frag;
		return (pref);
	}
	/*
	 * If we are allocating the first data block in the first indirect
	 * block and the indirect has been allocated in the data block area,
	 * try to place it immediately following the indirect block.
	 */
	if (lbn == NDADDR) {
		pref = ip->i_din1->di_ib[0];
		if (pref != 0 && pref >= cgdata(fs, inocg) &&
		    pref < cgbase(fs, inocg + 1))
			return (pref + fs->fs_frag);
	}
	/*
	 * If we are the beginning of a file, or we have already allocated
	 * the maximum number of blocks per cylinder group, or we do not
	 * have a block allocated immediately preceding us, then we need
	 * to decide where to start allocating new blocks.
	 */
	if (indx % fs->fs_maxbpg == 0 || bap[indx - 1] == 0) {
		/*
		 * If we are allocating a directory data block, we want
		 * to place it in the metadata area.
		 */
		if ((DIP(ip, mode) & IFMT) == IFDIR)
			return (cgmeta(fs, inocg));
		/*
		 * Until we fill all the direct and all the first indirect's
		 * blocks, we try to allocate in the data area of the inode's
		 * cylinder group.
		 */
		if (lbn < NDADDR + NINDIR(fs))
			return (cgdata(fs, inocg));
		/*
		 * Find a cylinder with greater than average number of
		 * unused data blocks.
		 */
		if (indx == 0 || bap[indx - 1] == 0)
			startcg = inocg + lbn / fs->fs_maxbpg;
		else
			startcg = dtog(fs, bap[indx - 1]) + 1;
		startcg %= fs->fs_ncg;
		/*
		 * A direct or contiguous preference needs no additional
		 * lock.
		 */
		scan.ps_first = scan.ps_count = 0;
		ffs_cg_policy_enter(ip);
		ffs_alloc_totals(ip, &total);
		avgbfree = total.cs_nbfree / fs->fs_ncg;
		for (cg = startcg; cg < fs->fs_ncg; cg++) {
			ffs_pref_summary(ip, cg, &scan, &cs);
			if (cs.cs_nbfree >= avgbfree) {
				pref = cgdata(fs, cg);
				ffs_cg_policy_leave(ip);
				FFS_STATE_ENTER(ip->i_ump);
				fs->fs_cgrotor = cg;
				FFS_STATE_LEAVE(ip->i_ump);
				return (pref);
			}
		}
		for (cg = 0; cg <= startcg; cg++) {
			ffs_pref_summary(ip, cg, &scan, &cs);
			if (cs.cs_nbfree >= avgbfree) {
				pref = cgdata(fs, cg);
				ffs_cg_policy_leave(ip);
				FFS_STATE_ENTER(ip->i_ump);
				fs->fs_cgrotor = cg;
				FFS_STATE_LEAVE(ip->i_ump);
				return (pref);
			}
		}
		ffs_cg_policy_leave(ip);
		return (0);
	}
	/*
	 * Otherwise, we just always try to lay things out contiguously.
	 */
	return (bap[indx - 1] + fs->fs_frag);
}

int32_t
ffs1_blkpref(struct inode *ip, daddr_t lbn, int indx, int32_t *bap)
{
	int32_t result;

	ffs_cgcache_hold(ip->i_ump);
	result = ffs1_blkpref_locked(ip, lbn, indx, bap);
	ffs_cgcache_release(ip->i_ump);
	return result;
}


/*
 * Same as above, for UFS2.
 */
#ifdef FFS2
static int64_t
ffs2_blkpref_locked(struct inode *ip, daddr_t lbn, int indx, int64_t *bap)
{
	struct fs *fs;
	struct csum_total total;
	struct csum cs;
	struct ffs_prefscan scan;
	u_int cg, inocg;
	u_int avgbfree, startcg;
	uint64_t pref;

	KASSERT(rrw_status(&ip->i_lock) == RW_WRITE);
	KASSERT(indx <= 0 || bap != NULL);
	fs = ip->i_fs;
	/*
	 * Allocation of indirect blocks is indicated by passing negative
	 * values in indx: -1 for single indirect, -2 for double indirect,
	 * -3 for triple indirect. As noted below, we attempt to allocate
	 * the first indirect inline with the file data. For all later
	 * indirect blocks, the data is often allocated in other cylinder
	 * groups. However to speed random file access and to speed up
	 * fsck, the filesystem reserves the first fs_metaspace blocks
	 * (typically half of fs_minfree) of the data area of each cylinder
	 * group to hold these later indirect blocks.
	 */
	inocg = ino_to_cg(fs, ip->i_number);
	if (indx < 0) {
		/*
		 * Our preference for indirect blocks is the zone at the
		 * beginning of the inode's cylinder group data area that
		 * we try to reserve for indirect blocks.
		 */
		pref = cgmeta(fs, inocg);
		/*
		 * If we are allocating the first indirect block, try to
		 * place it immediately following the last direct block.
		 */
		if (indx == -1 && lbn < NDADDR + NINDIR(fs) &&
		    ip->i_din2->di_db[NDADDR - 1] != 0)
			pref = ip->i_din2->di_db[NDADDR - 1] + fs->fs_frag;
		return (pref);
	}
	/*
	 * If we are allocating the first data block in the first indirect
	 * block and the indirect has been allocated in the data block area,
	 * try to place it immediately following the indirect block.
	 */
	if (lbn == NDADDR) {
		pref = ip->i_din2->di_ib[0];
		if (pref != 0 && pref >= cgdata(fs, inocg) &&
		    pref < cgbase(fs, inocg + 1))
			return (pref + fs->fs_frag);
	}
	/*
	 * If we are the beginning of a file, or we have already allocated
	 * the maximum number of blocks per cylinder group, or we do not
	 * have a block allocated immediately preceding us, then we need
	 * to decide where to start allocating new blocks.
	 */

	if (indx % fs->fs_maxbpg == 0 || bap[indx - 1] == 0) {
		/*
		 * If we are allocating a directory data block, we want
		 * to place it in the metadata area.
		 */
		if ((DIP(ip, mode) & IFMT) == IFDIR)
			return (cgmeta(fs, inocg));
		/*
		 * Until we fill all the direct and all the first indirect's
		 * blocks, we try to allocate in the data area of the inode's
		 * cylinder group.
		 */
		if (lbn < NDADDR + NINDIR(fs))
			return (cgdata(fs, inocg));
		/*
		 * Find a cylinder with greater than average number of
		 * unused data blocks.
		 */
		if (indx == 0 || bap[indx - 1] == 0)
			startcg = inocg + lbn / fs->fs_maxbpg;
		else
			startcg = dtog(fs, bap[indx - 1] + 1);

		startcg %= fs->fs_ncg;
		/*
		 * A direct or contiguous preference needs no additional
		 * lock.
		 */
		scan.ps_first = scan.ps_count = 0;
		ffs_cg_policy_enter(ip);
		ffs_alloc_totals(ip, &total);
		avgbfree = total.cs_nbfree / fs->fs_ncg;

		for (cg = startcg; cg < fs->fs_ncg; cg++) {
			ffs_pref_summary(ip, cg, &scan, &cs);
			if (cs.cs_nbfree >= avgbfree) {
				pref = cgbase(fs, cg) + fs->fs_frag;
				ffs_cg_policy_leave(ip);
				return (pref);
			}
		}

		for (cg = 0; cg < startcg; cg++) {
			ffs_pref_summary(ip, cg, &scan, &cs);
			if (cs.cs_nbfree >= avgbfree) {
				pref = cgbase(fs, cg) + fs->fs_frag;
				ffs_cg_policy_leave(ip);
				return (pref);
			}
		}

		ffs_cg_policy_leave(ip);
		return (0);
	}

	/*
	 * Otherwise, we just always try to lay things out contiguously.
	 */
	return (bap[indx - 1] + fs->fs_frag);
}

int64_t
ffs2_blkpref(struct inode *ip, daddr_t lbn, int indx, int64_t *bap)
{
	int64_t result;

	ffs_cgcache_hold(ip->i_ump);
	result = ffs2_blkpref_locked(ip, lbn, indx, bap);
	ffs_cgcache_release(ip->i_ump);
	return result;
}

#endif /* FFS2 */

/*
 * Implement the cylinder overflow algorithm.
 *
 * The policy implemented by this algorithm is:
 *   1) allocate the block in its requested cylinder group.
 *   2) quadratically rehash on the cylinder group number.
 *   3) brute force search for a free block.
 * minfrags is the caller's reserve charge (zero for privileged or inode
 * allocation). A zero result asks to try another CG. FFS_ALLOC_NOSPACE stops
 * the search so the caller takes its ENOSPC and quota cleanup paths.
 */
daddr_t
ffs_hashalloc(struct inode *ip, u_int cg, daddr_t pref, int size,
    int minfrags,
    daddr_t (*allocator)(struct inode *, u_int, daddr_t, int, int))
{
	struct fs *fs;
	daddr_t result;
	u_int i, icg = cg;

	fs = ip->i_fs;
	/*
	 * 1: preferred cylinder group
	 */
	result = (*allocator)(ip, cg, pref, size, minfrags);
	if (result)
		return (result);
	/*
	 * 2: quadratic rehash
	 */
	for (i = 1; i < fs->fs_ncg; i *= 2) {
		cg += i;
		if (cg >= fs->fs_ncg)
			cg -= fs->fs_ncg;
		result = (*allocator)(ip, cg, 0, size, minfrags);
		if (result)
			return (result);
	}
	/*
	 * 3: brute force search
	 * Note that we start at i == 2, since 0 was checked initially,
	 * and 1 is always checked in the quadratic rehash.
	 */
	cg = (icg + 2) % fs->fs_ncg;
	for (i = 2; i < fs->fs_ncg; i++) {
		result = (*allocator)(ip, cg, 0, size, minfrags);
		if (result)
			return (result);
		cg++;
		if (cg == fs->fs_ncg)
			cg = 0;
	}
	return (0);
}


/*
 * Determine whether a fragment can be extended.
 *
 * Check to see if the necessary fragments are available, and
 * if they are, allocate them.
 */
daddr_t
ffs_fragextend(struct inode *ip, u_int cg, daddr_t bprev, int osize, int nsize,
    int minfrags)
{
	struct fs *fs;
	struct cg *cgp;
	struct ffs_cgref ref;
	struct timespec now;
	daddr_t bno;
	int i, frags, bbase, growfrags;

	fs = ip->i_fs;
	growfrags = numfrags(fs, nsize - osize);
	if (ffs_alloc_count(ip, cg, 4) < growfrags)
		return (0);
	frags = numfrags(fs, nsize);
	bbase = fragnum(fs, bprev);
	if (bbase > fragnum(fs, (bprev + frags - 1))) {
		/* cannot extend across a block boundary */
		return (0);
	}

	if (ffs_cg_get(ip, cg, &ref) != 0)
		return (0);

	cgp = ref.cr_cg;
	bno = dtogd(fs, bprev);
	for (i = numfrags(fs, osize); i < frags; i++)
		if (isclr(cg_blksfree(cgp), bno + i)) {
			ffs_cg_put(ip, &ref, 0);
			return (0);
		}
	/*
	 * the current fragment can be extended
	 * deduct the count on fragment being extended into
	 * increase the count on the remaining fragment (if any)
	 * allocate the extended piece
	 */
	for (i = frags; i < fs->fs_frag - bbase; i++)
		if (isclr(cg_blksfree(cgp), bno + i))
			break;
	/*
	 * The cylinder-group lock prevents another allocator from taking these
	 * fragments.
	 */
	KASSERT(minfrags == 0 || minfrags == growfrags);
	FFS_SUM_ENTER(ip->i_ump);
	if (minfrags != 0 && freespace(fs, fs->fs_minfree) < minfrags) {
		FFS_SUM_LEAVE(ip->i_ump);
		ffs_cg_put(ip, &ref, 0);
		return (FFS_ALLOC_NOSPACE);
	}
	fs->fs_cstotal.cs_nffree -= growfrags;
	fs->fs_cs(fs, cg).cs_nffree -= growfrags;
	FFS_SUM_LEAVE(ip->i_ump);
	nanotime(&now);
	cgp->cg_ffs2_time = now.tv_sec;
	cgp->cg_time = now.tv_sec;
	cgp->cg_frsum[i - numfrags(fs, osize)]--;
	if (i != frags)
		cgp->cg_frsum[i - frags]++;
	for (i = numfrags(fs, osize); i < frags; i++) {
		clrbit(cg_blksfree(cgp), bno + i);
		cgp->cg_cs.cs_nffree--;
	}

	ffs_cg_put(ip, &ref, 1);
	return (bprev);
}

/*
 * Determine whether a block can be allocated.
 *
 * Check to see if a block of the appropriate size is available,
 * and if it is, allocate it.
 */
/* The cylinder-group lock covers both bitmap lookup and update. */
daddr_t
ffs_alloccg(struct inode *ip, u_int cg, daddr_t bpref, int size,
    int minfrags)
{
	struct fs *fs;
	struct cg *cgp;
	struct ffs_cgref ref;
	struct timespec now;
	daddr_t bno;
	int i, frags, allocsiz, error;
	u_int32_t frotor;

	fs = ip->i_fs;
	if (size == fs->fs_bsize && ffs_alloc_count(ip, cg, 2) == 0)
		return (0);

	error = ffs_cg_get(ip, cg, &ref);
	if (error != 0)
		return (0);

	cgp = ref.cr_cg;
	if (cgp->cg_cs.cs_nbfree == 0 && size == fs->fs_bsize) {
		ffs_cg_put(ip, &ref, 0);
		return (0);
	}

	if (size == fs->fs_bsize) {
		/* allocate and return a complete data block */
		bno = ffs_alloccgblk(ip, cgp, bpref, size, minfrags);
		goto done;
	}
	/*
	 * check to see if any fragments are already available
	 * allocsiz is the size which will be allocated, hacking
	 * it down to a smaller size if necessary
	 */
	frags = numfrags(fs, size);
	for (allocsiz = frags; allocsiz < fs->fs_frag; allocsiz++)
		if (cgp->cg_frsum[allocsiz] != 0)
			break;
	if (allocsiz == fs->fs_frag) {
		/*
		 * no fragments were available, so a block will be
		 * allocated, and hacked up
		 */
		if (cgp->cg_cs.cs_nbfree == 0) {
			ffs_cg_put(ip, &ref, 0);
			return (0);
		}
		bno = ffs_alloccgblk(ip, cgp, bpref, size, minfrags);
		goto done;
	}
	frotor = cgp->cg_frotor;
	bno = ffs_mapsearch(fs, cgp, bpref, allocsiz);
	if (bno < 0) {
		ffs_cg_put(ip, &ref, 0);
		return (0);
	}

	KASSERT(minfrags == 0 || minfrags == frags);
	FFS_SUM_ENTER(ip->i_ump);
	if (minfrags != 0 && freespace(fs, fs->fs_minfree) < minfrags) {
		FFS_SUM_LEAVE(ip->i_ump);
		cgp->cg_frotor = frotor;
		ffs_cg_put(ip, &ref, 0);
		return (FFS_ALLOC_NOSPACE);
	}
	fs->fs_cstotal.cs_nffree -= frags;
	fs->fs_cs(fs, cg).cs_nffree -= frags;
	FFS_SUM_LEAVE(ip->i_ump);
	for (i = 0; i < frags; i++)
		clrbit(cg_blksfree(cgp), bno + i);
	cgp->cg_cs.cs_nffree -= frags;
	cgp->cg_frsum[allocsiz]--;
	if (frags != allocsiz)
		cgp->cg_frsum[allocsiz - frags]++;

	bno += cgbase(fs, cg);
done:
	if (bno > 0) {
		nanotime(&now);
		cgp->cg_ffs2_time = now.tv_sec;
		cgp->cg_time = now.tv_sec;
	}
	ffs_cg_put(ip, &ref, bno > 0);
	return (bno);
}

/*
 * Search and update the bitmap and cluster counts with the cylinder group
 * locked. Under cc_summary, check minfree and charge only the fragments
 * being allocated. Splitting a free block returns its unused tail.
 * Relocation must reserve all the fragments in the new allocation. A zero
 * minfrags permits use of the reserve.
 */
daddr_t
ffs_alloccgblk(struct inode *ip, struct cg *cgp, daddr_t bpref, int size,
    int minfrags)
{
	struct fs *fs;
	daddr_t bno, blkno;
	u_int8_t *blksfree;
	int cylno, cgbpref, frags, spare, i, update_rotor = 0;
	u_int32_t frotor;

	fs = ip->i_fs;
	KASSERT(size > 0 && (u_int)size <= fs->fs_bsize &&
	    fragoff(fs, size) == 0);
	frags = numfrags(fs, size);
	spare = fs->fs_frag - frags;
	blksfree = cg_blksfree(cgp);
	frotor = cgp->cg_frotor;

	if (bpref == 0) {
		bpref = cgp->cg_rotor;
	} else if ((cgbpref = dtog(fs, bpref)) != cgp->cg_cgx) {
		/* map bpref to correct zone in this cg */
		if (bpref < cgdata(fs, cgbpref))
			bpref = cgmeta(fs, cgp->cg_cgx);
		else
			bpref = cgdata(fs, cgp->cg_cgx);
	}
	/*
	 * If the requested block is available, use it.
	 */
	bno = dtogd(fs, blknum(fs, bpref));
	if (ffs_isblock(fs, blksfree, fragstoblks(fs, bno)))
		goto gotit;
	/*
	 * Take the next available block in this cylinder group.
	 */
	bno = ffs_mapsearch(fs, cgp, bpref, (int) fs->fs_frag);
	if (bno < 0)
		return (0);

	/* Update cg_rotor only if allocated from the data zone */
	if (bno >= dtogd(fs, cgdata(fs, cgp->cg_cgx)))
		update_rotor = 1;

gotit:
	/*
	 * The cylinder group stays locked while checking and debiting the
	 * mount reserve, so another allocator cannot spend the same space. The
	 * bitmap update cannot fail after this point.
	 */
	KASSERT(minfrags == 0 || minfrags == frags);
	FFS_SUM_ENTER(ip->i_ump);
	if (minfrags != 0 && freespace(fs, fs->fs_minfree) < minfrags) {
		FFS_SUM_LEAVE(ip->i_ump);
		cgp->cg_frotor = frotor;
		return (FFS_ALLOC_NOSPACE);
	}
	fs->fs_cstotal.cs_nbfree--;
	fs->fs_cs(fs, cgp->cg_cgx).cs_nbfree--;
	if (spare != 0) {
		fs->fs_cstotal.cs_nffree += spare;
		fs->fs_cs(fs, cgp->cg_cgx).cs_nffree += spare;
	}
	FFS_SUM_LEAVE(ip->i_ump);

	if (update_rotor)
		cgp->cg_rotor = bno;
	blkno = fragstoblks(fs, bno);
	ffs_clrblock(fs, blksfree, blkno);
	ffs_clusteracct(fs, cgp, blkno, -1);
	cgp->cg_cs.cs_nbfree--;

	if (fs->fs_magic != FS_UFS2_MAGIC) {
		cylno = cbtocylno(fs, bno);
		cg_blks(fs, cgp, cylno)[cbtorpos(fs, bno)]--;
		cg_blktot(cgp)[cylno]--;
	}
	if (spare != 0) {
		for (i = frags; i < fs->fs_frag; i++)
			setbit(blksfree, bno + i);
		cgp->cg_cs.cs_nffree += spare;
		cgp->cg_frsum[spare]++;
	}

	blkno = cgbase(fs, cgp->cg_cgx) + bno;

	return (blkno);
}

/* inode allocation routine */
daddr_t
ffs_nodealloccg(struct inode *ip, u_int cg, daddr_t ipref, int mode,
    int minfrags)
{
	struct fs *fs;
	struct cg *cgp;
	struct ffs_cgref ref;
	struct timespec now;
	int start, len, loc, map, i;
#ifdef FFS2
	struct buf *ibp;
	u_int32_t irotor;
	int error;
	struct ufs2_dinode *dp2;
#endif

	/*
	 * Inode hashing shares the callback shape, not the data-block reserve.
	 */
	KASSERT(minfrags == 0);

	/*
	 * For efficiency, before looking at the bitmaps for free inodes,
	 * check the counters kept in the superblock cylinder group summaries,
	 * and in the cylinder group itself.
	 */
	fs = ip->i_fs;
	if (ffs_alloc_count(ip, cg, 3) == 0)
		return (0);

	if (ffs_cg_get(ip, cg, &ref) != 0)
		return (0);

	cgp = ref.cr_cg;
	if (cgp->cg_cs.cs_nifree == 0) {
		ffs_cg_put(ip, &ref, 0);
		return (0);
	}

#ifdef FFS2
	irotor = cgp->cg_irotor;
#endif

	/*
	 * If there was a preferred location for the new inode, try to find it.
	 */
	if (ipref) {
		ipref %= fs->fs_ipg;
		if (isclr(cg_inosused(cgp), ipref))
			goto gotit; /* inode is free, grab it. */
	}

	/*
	 * Otherwise, look for the next available inode, starting at cg_irotor
	 * (the position in the bitmap of the last used inode).
	 */
	start = cgp->cg_irotor / NBBY;
	len = howmany(fs->fs_ipg - cgp->cg_irotor, NBBY);
	loc = skpc(0xff, len, &cg_inosused(cgp)[start]);
	if (loc == 0) {
		/*
		 * If we didn't find a free inode in the upper part of the
		 * bitmap (from cg_irotor to the end), then look at the bottom
		 * part (from 0 to cg_irotor).
		 */
		len = start + 1;
		start = 0;
		loc = skpc(0xff, len, &cg_inosused(cgp)[0]);
		if (loc == 0) {
			/*
			 * If we failed again, then either the bitmap or the
			 * counters kept for the cylinder group are wrong.
			 */
			printf("cg = %d, irotor = %d, fs = %s\n",
			    cg, cgp->cg_irotor, fs->fs_fsmnt);
			panic("ffs_nodealloccg: map corrupted");
			/* NOTREACHED */
		}
	}

	/* skpc() returns the position relative to the end */
	i = start + len - loc;

	/*
	 * Okay, so now in 'i' we have the location in the bitmap of a byte
	 * holding a free inode. Find the corresponding bit and set it,
	 * updating cg_irotor as well, accordingly.
	 */
	map = cg_inosused(cgp)[i];
	ipref = i * NBBY;
	for (i = 1; i < (1 << NBBY); i <<= 1, ipref++) {
		if ((map & i) == 0) {
			cgp->cg_irotor = ipref;
			goto gotit;
		}
	}

	printf("fs = %s\n", fs->fs_fsmnt);
	panic("ffs_nodealloccg: block not in map");
	/* NOTREACHED */

gotit:

#ifdef FFS2
	/*
	 * For FFS2, check if all inodes in this cylinder group have been used
	 * at least once. If they haven't, and we are allocating an inode past
	 * the last allocated block of inodes, read in a block and initialize
	 * all inodes in it.
	 */
	if (fs->fs_magic == FS_UFS2_MAGIC &&
	    /* Inode is beyond last initialized block of inodes? */
	    ipref + INOPB(fs) > cgp->cg_initediblk &&
	    /* Has any inode not been used at least once? */
	    cgp->cg_initediblk < cgp->cg_ffs2_niblk) {

		/*
		 * Give each inode a generation number and write the inode
		 * block before updating the bitmap or advancing the count
		 * of initialized inodes.
		 */
		ibp = getblk(ip->i_devvp, fsbtodb(fs,
		    ino_to_fsba(fs, cg * fs->fs_ipg + cgp->cg_initediblk)),
		    (int)fs->fs_bsize, 0, INFSLP);
		memset(ibp->b_data, 0, fs->fs_bsize);
		dp2 = (struct ufs2_dinode *)ibp->b_data;
		for (i = 0; i < INOPB(fs); i++, dp2++) {
			while (dp2->di_gen == 0)
				dp2->di_gen = arc4random();
		}
		/*
		 * MNT_ASYNC must not turn this dependency into delayed output.
		 */
		ibp->b_flags |= B_NOCACHE;
		error = bwrite(ibp);
		if (error != 0) {
			cgp->cg_irotor = irotor;
			ffs_cg_put(ip, &ref, 0);
			return 0;
		}
		cgp->cg_initediblk += INOPB(fs);
	}
#endif /* FFS2 */

	nanotime(&now);
	cgp->cg_ffs2_time = now.tv_sec;
	cgp->cg_time = now.tv_sec;
	setbit(cg_inosused(cgp), ipref);
	cgp->cg_cs.cs_nifree--;
	if ((mode & IFMT) == IFDIR)
		cgp->cg_cs.cs_ndir++;

	FFS_SUM_ENTER(ip->i_ump);
	fs->fs_cstotal.cs_nifree--;
	fs->fs_cs(fs, cg).cs_nifree--;
	if ((mode & IFMT) == IFDIR) {
		fs->fs_cstotal.cs_ndir++;
		fs->fs_cs(fs, cg).cs_ndir++;
	}
	FFS_SUM_LEAVE(ip->i_ump);
	ffs_cg_put(ip, &ref, 1);

	/* Return the allocated inode number */
	return (cg * fs->fs_ipg + ipref);
}

/*
 * Free a block or fragment.
 *
 * The specified block or fragment is placed back in the
 * free map. If a fragment is deallocated, a possible
 * block reassembly is checked.
 *
 * The caller withdraws references before freeing storage and retains inode
 * and quota accounting. Drop the kernel lock before taking the cylinder-group
 * lock for the bitmap update. Release the cylinder group before updating the
 * inode image or refunding quota. Cleanup callers retain their existing
 * best-effort treatment of acquisition errors.
 */
static int
ffs_blkfree_locked(struct inode *ip, daddr_t bno, long size, int count)
{
	struct fs *fs;
	struct cg *cgp;
	struct ffs_cgref ref;
	struct timespec now;
	daddr_t blkno;
	int i, cg, blk, frags, bbase, error;
	int nbfree = 0, nffree = 0;

	KASSERT(rrw_status(&ip->i_lock) == RW_WRITE);

	fs = ip->i_fs;
	if (size <= 0 || (u_long)size > fs->fs_bsize ||
	    fragoff(fs, size) != 0 ||
	    fragnum(fs, bno) + numfrags(fs, size) > fs->fs_frag) {
		printf("dev = 0x%x, bsize = %d, size = %ld, fs = %s\n",
		    ip->i_dev, fs->fs_bsize, size, fs->fs_fsmnt);
		panic("ffs_blkfree: bad size");
	}
	if (bno < 0 || bno >= fs->fs_size ||
	    fs->fs_size - bno < numfrags(fs, size)) {
		printf("bad block %lld, ino %u\n", (long long)bno, ip->i_number);
		ffs_fserr(fs, DIP(ip, uid), "bad block");
		return EINVAL;
	}
	cg = dtog(fs, bno);
	KASSERT(count >= 1 && count <= FFS_BLKFREE_BATCH);
	KASSERT(count == 1 || size == fs->fs_bsize);
	KASSERT(dtogd(fs, bno) >= (count - 1) * fs->fs_frag);
	if ((error = ffs_cg_get(ip, cg, &ref)) != 0)
		return error;
	cgp = ref.cr_cg;
	bno = dtogd(fs, bno);
	blkno = fragstoblks(fs, bno);
	nanotime(&now);
	cgp->cg_ffs2_time = now.tv_sec;
	cgp->cg_time = now.tv_sec;

	if (size == fs->fs_bsize) {
		for (nbfree = 0; nbfree < count; nbfree++, blkno--,
		    bno -= fs->fs_frag) {
			if (!ffs_isfreeblock(fs, cg_blksfree(cgp), blkno)) {
				printf("dev = 0x%x, block = %lld, fs = %s\n",
				    ip->i_dev, (long long)bno, fs->fs_fsmnt);
				panic("ffs_blkfree: freeing free block");
			}
			ffs_setblock(fs, cg_blksfree(cgp), blkno);
			ffs_clusteracct(fs, cgp, blkno, 1);

			if (fs->fs_magic != FS_UFS2_MAGIC) {
				i = cbtocylno(fs, bno);
				cg_blks(fs, cgp, i)[cbtorpos(fs, bno)]++;
				cg_blktot(cgp)[i]++;
			}
		}
		cgp->cg_cs.cs_nbfree += nbfree;
	} else {
		bbase = bno - fragnum(fs, bno);
		/*
		 * decrement the counts associated with the old frags
		 */
		blk = blkmap(fs, cg_blksfree(cgp), bbase);
		ffs_fragacct(fs, blk, cgp->cg_frsum, -1);
		/*
		 * deallocate the fragment
		 */
		frags = numfrags(fs, size);
		for (i = 0; i < frags; i++) {
			if (isset(cg_blksfree(cgp), bno + i)) {
				printf("dev = 0x%x, block = %lld, fs = %s\n",
				    ip->i_dev, (long long)(bno + i),
				    fs->fs_fsmnt);
				panic("ffs_blkfree: freeing free frag");
			}
			setbit(cg_blksfree(cgp), bno + i);
		}
		cgp->cg_cs.cs_nffree += i;
		nffree = i;
		/*
		 * add back in counts associated with the new frags
		 */
		blk = blkmap(fs, cg_blksfree(cgp), bbase);
		ffs_fragacct(fs, blk, cgp->cg_frsum, 1);
		/*
		 * if a complete block has been reassembled, account for it
		 */
		blkno = fragstoblks(fs, bbase);
		if (ffs_isblock(fs, cg_blksfree(cgp), blkno)) {
			cgp->cg_cs.cs_nffree -= fs->fs_frag;
			nffree -= fs->fs_frag;
			ffs_clusteracct(fs, cgp, blkno, 1);
			cgp->cg_cs.cs_nbfree++;
			nbfree = 1;

			if (fs->fs_magic != FS_UFS2_MAGIC) {
				i = cbtocylno(fs, bbase);
				cg_blks(fs, cgp, i)[cbtorpos(fs, bbase)]++;
				cg_blktot(cgp)[i]++;
			}
		}
	}
	/*
	 * Free space becomes available after the cylinder group bitmap and
	 * cluster map are updated.
	 */
	FFS_SUM_ENTER(ip->i_ump);
	fs->fs_cstotal.cs_nbfree += nbfree;
	fs->fs_cs(fs, cg).cs_nbfree += nbfree;
	fs->fs_cstotal.cs_nffree += nffree;
	fs->fs_cs(fs, cg).cs_nffree += nffree;
	FFS_SUM_LEAVE(ip->i_ump);
	ffs_cg_put(ip, &ref, 1);
	return 0;
}

int
ffs_blkfree(struct inode *ip, daddr_t bno, long size)
{
	int result;

	ffs_cgcache_hold(ip->i_ump);
	result = ffs_blkfree_locked(ip, bno, size, 1);
	ffs_cgcache_release(ip->i_ump);
	return result;
}

/*
 * The cylinder-group operation reference lasts until truncate has freed all
 * blocks.
 */
int
ffs_blkfree_run(struct inode *ip, daddr_t bno, int count)
{
	return ffs_blkfree_locked(ip, bno, ip->i_fs->fs_bsize, count);
}

int
ffs_inode_free(struct inode *pip, ufsino_t ino, mode_t mode)
{
	int result;

	ffs_cgcache_hold(pip->i_ump);
	result = ffs_freefile(pip, ino, mode);
	ffs_cgcache_release(pip->i_ump);
	return result;
}

/*
 * Do the actual free operation.
 * The specified inode is placed back in the free map.
 */
int
ffs_freefile(struct inode *pip, ufsino_t ino, mode_t mode)
{
	struct fs *fs;
	struct cg *cgp;
	struct ffs_cgref ref;
	struct timespec now;
	u_int cg;

	KASSERT(rrw_status(&pip->i_lock) == RW_WRITE);

	fs = pip->i_fs;
	if (ino >= fs->fs_ipg * fs->fs_ncg)
		panic("ffs_freefile: range: dev = 0x%x, ino = %d, fs = %s",
		    pip->i_dev, ino, fs->fs_fsmnt);

	cg = ino_to_cg(fs, ino);
	if (ffs_cg_get(pip, cg, &ref) != 0)
		return (0);

	cgp = ref.cr_cg;
	nanotime(&now);
	cgp->cg_ffs2_time = now.tv_sec;
	cgp->cg_time = now.tv_sec;

	ino %= fs->fs_ipg;
	if (isclr(cg_inosused(cgp), ino)) {
		printf("dev = 0x%x, ino = %u, fs = %s\n",
		    pip->i_dev, ino, fs->fs_fsmnt);
		if (fs->fs_ronly == 0)
			panic("ffs_freefile: freeing free inode");
	}
	clrbit(cg_inosused(cgp), ino);
	if (ino < cgp->cg_irotor)
		cgp->cg_irotor = ino;
	cgp->cg_cs.cs_nifree++;
	if ((mode & IFMT) == IFDIR)
		cgp->cg_cs.cs_ndir--;
	/*
	 * The free-inode count increases after the corresponding bitmap bit is
	 * cleared.
	 */
	FFS_SUM_ENTER(pip->i_ump);
	fs->fs_cstotal.cs_nifree++;
	fs->fs_cs(fs, cg).cs_nifree++;
	if ((mode & IFMT) == IFDIR) {
		fs->fs_cstotal.cs_ndir--;
		fs->fs_cs(fs, cg).cs_ndir--;
	}
	FFS_SUM_LEAVE(pip->i_ump);
	ffs_cg_put(pip, &ref, 1);
	return (0);
}


/*
 * Find a block of the specified size in the specified cylinder group.
 *
 * It is a panic if a request is made to find a block if none are
 * available.
 */
daddr_t
ffs_mapsearch(struct fs *fs, struct cg *cgp, daddr_t bpref, int allocsiz)
{
	daddr_t bno;
	int start, len, loc, i;
	int blk, field, subfield, pos;

	/*
	 * find the fragment by searching through the free block
	 * map for an appropriate bit pattern
	 */
	if (bpref)
		start = dtogd(fs, bpref) / NBBY;
	else
		start = cgp->cg_frotor / NBBY;
	len = howmany(fs->fs_fpg, NBBY) - start;
	loc = scanc((u_int)len, (u_char *)&cg_blksfree(cgp)[start],
		(u_char *)fragtbl[fs->fs_frag],
		(u_char)(1 << (allocsiz - 1 + (fs->fs_frag % NBBY))));
	if (loc == 0) {
		len = start + 1;
		start = 0;
		loc = scanc((u_int)len, (u_char *)&cg_blksfree(cgp)[0],
			(u_char *)fragtbl[fs->fs_frag],
			(u_char)(1 << (allocsiz - 1 + (fs->fs_frag % NBBY))));
		if (loc == 0) {
			printf("start = %d, len = %d, fs = %s\n",
			    start, len, fs->fs_fsmnt);
			panic("ffs_alloccg: map corrupted");
			/* NOTREACHED */
		}
	}
	bno = (start + len - loc) * NBBY;
	cgp->cg_frotor = bno;
	/*
	 * found the byte in the map
	 * sift through the bits to find the selected frag
	 */
	for (i = bno + NBBY; bno < i; bno += fs->fs_frag) {
		blk = blkmap(fs, cg_blksfree(cgp), bno);
		blk <<= 1;
		field = around[allocsiz];
		subfield = inside[allocsiz];
		for (pos = 0; pos <= fs->fs_frag - allocsiz; pos++) {
			if ((blk & field) == subfield)
				return (bno + pos);
			field <<= 1;
			subfield <<= 1;
		}
	}
	printf("bno = %lld, fs = %s\n", (long long)bno, fs->fs_fsmnt);
	panic("ffs_alloccg: block not in map");
	return (-1);
}

/*
 * Update the cluster map because of an allocation or free.
 *
 * Cnt == 1 means free. cnt == -1 means allocating. The caller holds the
 * cylinder-group lock. The cluster scan and fs_maxcluster[cg] are CG-local.
 * They do not require the mount summary mutex. Attach/reload changes to that
 * array occur only after active allocations have drained.
 */
void
ffs_clusteracct(struct fs *fs, struct cg *cgp, daddr_t blkno, int cnt)
{
	int32_t *sump;
	int32_t *lp;
	u_char *freemapp, *mapp;
	int i, start, end, forw, back, map, bit;

	if (fs->fs_contigsumsize <= 0)
		return;
	freemapp = cg_clustersfree(cgp);
	sump = cg_clustersum(cgp);
	/*
	 * Allocate or clear the actual block.
	 */
	if (cnt > 0)
		setbit(freemapp, blkno);
	else
		clrbit(freemapp, blkno);
	/*
	 * Find the size of the cluster going forward.
	 */
	start = blkno + 1;
	end = start + fs->fs_contigsumsize;
	if (end >= cgp->cg_nclusterblks)
		end = cgp->cg_nclusterblks;
	mapp = &freemapp[start / NBBY];
	map = *mapp++;
	bit = 1 << (start % NBBY);
	for (i = start; i < end; i++) {
		if ((map & bit) == 0)
			break;
		if ((i & (NBBY - 1)) != (NBBY - 1)) {
			bit <<= 1;
		} else {
			map = *mapp++;
			bit = 1;
		}
	}
	forw = i - start;
	/*
	 * Find the size of the cluster going backward.
	 */
	start = blkno - 1;
	end = start - fs->fs_contigsumsize;
	if (end < 0)
		end = -1;
	mapp = &freemapp[start / NBBY];
	map = *mapp--;
	bit = 1 << (start % NBBY);
	for (i = start; i > end; i--) {
		if ((map & bit) == 0)
			break;
		if ((i & (NBBY - 1)) != 0) {
			bit >>= 1;
		} else {
			map = *mapp--;
			bit = 1 << (NBBY - 1);
		}
	}
	back = start - i;
	/*
	 * Account for old cluster and the possibly new forward and
	 * back clusters.
	 */
	i = back + forw + 1;
	if (i > fs->fs_contigsumsize)
		i = fs->fs_contigsumsize;
	sump[i] += cnt;
	if (back > 0)
		sump[back] -= cnt;
	if (forw > 0)
		sump[forw] -= cnt;
	/*
	 * Update cluster summary information.
	 */
	lp = &sump[fs->fs_contigsumsize];
	for (i = fs->fs_contigsumsize; i > 0; i--)
		if (*lp-- > 0)
			break;
	fs->fs_maxcluster[cgp->cg_cgx] = i;
}

/*
 * The caller retains the vnode lock and image or busy vector until completion.
 */
#ifdef UPC
static int
ffs_pageio_phys_common(struct inode *ip, daddr_t bn, off_t off, caddr_t data,
    size_t len, int rw, int *recorded, struct vm_page **pages, int npages,
    size_t pageoff)
{
	struct vnode *vp = ITOV(ip);
	struct buf buf, *bp = &buf;
	int error, waiterror, held = 0;
#ifdef UPC
	struct bio_provider *provider;
#endif

	if (recorded != NULL)
		*recorded = 0;
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT(vnode_uvm(vp) != NULL);

	/* Completion is synchronous, so the request header needs no pool. */
	memset(bp, 0, sizeof(*bp));
#ifdef UPC
	provider = ffs_pageio_provider(vp);
	if (provider != NULL) {
		if (pages != NULL)
			error = bio_pageio_prepare_provider_pages(bp, vp,
			    provider, &vnode_uvm(vp)->u_obj, off, bn,
			    pages, npages, pageoff, len);
		else
			error = bio_pageio_prepare_provider(bp, vp, provider,
			    &vnode_uvm(vp)->u_obj, off, bn, data, len);
	} else
#endif
	{
		held = vfs_kernel_enter();
#ifdef UPC
		if (pages != NULL)
			error = bio_pageio_prepare_pages(bp, vp,
			    ip->i_ump->um_devvp, &vnode_uvm(vp)->u_obj,
			    off, bn, pages, npages, pageoff, len);
		else
#endif
			error = bio_pageio_prepare(bp, vp, ip->i_ump->um_devvp,
			    &vnode_uvm(vp)->u_obj, off, bn, data, len);
	}
	if (error != 0)
		goto out;
	error = bio_pageio_submit_mp(bp, rw, NULL);
	if (error != 0) {
		(void)bio_pageio_cancel(bp);
		goto out;
	}
	waiterror = bio_pageio_wait(bp);
	error = bio_pageio_result(bp);
	if (error == 0)
		error = waiterror;

	/*
	 * Logical completion also reports an error returned only to the
	 * waiter.
	 */
	if (error != 0) {
		bp->b_flags |= B_ERROR;
		bp->b_error = error;
	}

	/*
	 * A vnd backing-file allocation can return EAGAIN. The caller still
	 * holds the busy pages. New blocks are either unreachable or rolled
	 * back, and old dirty pages remain charged. The caller receives the
	 * error without recording a permanent writeback error for this
	 * attempt.
	 */
	bio_pageio_complete(bp, error == EAGAIN ? 0 : error);
	if (recorded != NULL)
		*recorded = error != 0 && bp->b_wb_error;
out:
	if (held)
		KERNEL_UNLOCK();

	return (error);
}
#endif

/* Write or read a linear block image while the caller holds the vnode lock. */
#ifdef UPC
int
ffs_pageio_phys_report(struct inode *ip, daddr_t bn, off_t off, caddr_t data,
    size_t len, int rw, int *recorded)
{
	return ffs_pageio_phys_common(ip, bn, off, data, len, rw, recorded,
	    NULL, 0, 0);
}
#endif

#ifdef UPC
int
ffs_pageio_phys_pages(struct inode *ip, daddr_t bn, off_t off,
    struct vm_page **pages, int npages, size_t pageoff, size_t len)
{
	return ffs_pageio_phys_common(ip, bn, off, NULL, len, UIO_READ, NULL,
	    pages, npages, pageoff);
}
#endif
