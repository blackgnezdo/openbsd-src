/*	$OpenBSD: ffs_balloc.c,v 1.47 2024/04/13 23:44:11 jsg Exp $	*/
/*	$NetBSD: ffs_balloc.c,v 1.3 1996/02/09 22:22:21 christos Exp $	*/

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
 *	@(#)ffs_balloc.c	8.4 (Berkeley) 9/23/93
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/proc.h>
#include <sys/mount.h>
#include <sys/vnode.h>

#include <ufs/ufs/quota.h>
#include <ufs/ufs/inode.h>
#include <ufs/ufs/ufsmount.h>
#include <ufs/ufs/ufs_extern.h>

#include <ufs/ffs/fs.h>
#include <ufs/ffs/ffs_extern.h>
#include <ufs/ffs/ffs_cgcache.h>

int ffs1_balloc(struct inode *, off_t, int, struct ucred *, int,
    struct buf **, struct ffs_pagealloc *, int *);
#ifdef FFS2
int ffs2_balloc(struct inode *, off_t, int, struct ucred *, int,
    struct buf **, struct ffs_pagealloc *, int *);
#endif

static int
ffs_balloc_realloc(struct inode *ip, daddr_t lbn, daddr_t pref, int osize,
    int nsize, struct ucred *cred, struct buf **bpp, daddr_t *newb,
    struct ffs_pagealloc *pa, int previous)
{
#ifdef UPC
	int error;

	if (pa == NULL)
		return (ffs_realloccg(ip, lbn, pref, osize, nsize, cred,
		    bpp, newb));
	KASSERT(bpp == NULL);

	/* An image may have its EOF tail zeroed before an I/O error. */
	if (!(pa->fpa_flags & FFS_PA_PAGES))
		pa->fpa_modified |= previous ? FFS_PA_PREVIOUS : FFS_PA_TARGET;
	error = ffs_realloccg_pages(ip, lbn, pref, osize, nsize, cred,
	    (pa->fpa_flags & FFS_PA_PAGES) ? NULL :
	    previous ? pa->fpa_previous : pa->fpa_target,
	    pa->fpa_flags & (FFS_PA_DEFER | FFS_PA_PAGES), newb,
	    &pa->fpa_wb_error);
	return (error);
#else
	return (ffs_realloccg(ip, lbn, pref, osize, nsize, cred,
	    bpp, newb));
#endif
}

/* Save committed allocation state if a later block allocation fails. */
static void
ffs_balloc_published(struct inode *ip, struct ffs_pagealloc *pa,
    daddr_t bn, size_t bytes, int previous)
{
	if (pa == NULL)
		return;

	if (previous) {
		pa->fpa_previous_published = fsbtodb(ip->i_fs, bn);
		pa->fpa_previous_allocated = bytes;
	} else {
		pa->fpa_published = fsbtodb(ip->i_fs, bn);
		pa->fpa_allocated = bytes;
	}
}

/*
 * A full new block already has valid contents in the file pages. A buffered
 * write marks those pages dirty before releasing them, preserving FFS write
 * ordering without softdep. A synchronous write sends the contiguous data here
 * once. A new EOF fragment uses the same saved data and records its allocated
 * length. Deferred initialization similarly holds the pages busy and records
 * the new block address for both the target and old EOF block. Installing
 * their dirty-page maps must require no further lookup that could fail.
 * A caller retaining busy pages can initialize them after allocation and
 * before releasing them.
 */
#ifdef UPC
static int
ffs_balloc_init(struct inode *ip, daddr_t bn, daddr_t lbn, int len,
    int flags, struct ffs_pagealloc *pa)
{
	struct fs *fs = ip->i_fs;

	if (pa->fpa_flags & (FFS_PA_PAYLOAD | FFS_PA_DEFER | FFS_PA_PAGES)) {
		KASSERT(len > 0 && len <= fs->fs_bsize &&
		    fragoff(fs, len) == 0);
		KASSERT(!(pa->fpa_flags & FFS_PA_PAGES) || !(flags & B_SYNC));
		if (!(flags & B_SYNC))
			return (0);
	}
	KASSERT(pa->fpa_target != NULL);
	return (ffs_pageio_phys_report(ip, fsbtodb(fs, bn), lblktosize(fs, lbn),
	    pa->fpa_target, len, UIO_WRITE, &pa->fpa_wb_error));
}
#endif

/*
 * Balloc defines the structure of file system storage
 * by allocating the physical blocks on a device given
 * the inode and the logical block number in a file.
 */
int
ffs1_balloc(struct inode *ip, off_t startoffset, int size, struct ucred *cred,
    int flags, struct buf **bpp, struct ffs_pagealloc *pa, int *recorded)
{
	daddr_t lbn, nb, newb, pref;
	struct fs *fs;
	struct buf *bp, *nbp;
	struct vnode *vp;
	struct proc *p;
	struct indir indirs[NIADDR + 2];
	int32_t *bap;
	int deallocated, osize, nsize, num, i, error;
	int32_t *allocib, *blkp, *allocblk, allociblk[NIADDR+1];
	int unwindidx = -1;

	vp = ITOV(ip);
	fs = ip->i_fs;
	p = curproc;
	lbn = lblkno(fs, startoffset);
	size = blkoff(fs, startoffset) + size;
	if (size > fs->fs_bsize)
		panic("ffs1_balloc: blk too big");
	if (bpp != NULL)
		*bpp = NULL;
	if (lbn < 0)
		return (EFBIG);

	/*
	 * If the next write will extend the file into a new block,
	 * and the file is currently composed of a fragment
	 * this fragment has to be extended to be a full block.
	 */
	nb = lblkno(fs, ip->i_ffs1_size);
	if (nb < NDADDR && nb < lbn) {
		osize = blksize(fs, ip, nb);
		if (osize < fs->fs_bsize && osize > 0) {
			error = ffs_balloc_realloc(ip, nb,
			    ffs1_blkpref(ip, nb, (int)nb, &ip->i_ffs1_db[0]),
			    osize, (int)fs->fs_bsize, cred, bpp, &newb, pa, 1);
			if (error)
				return (error);

			UFS_SET_SIZE(ip, lblktosize(fs, nb + 1));
			uvm_vnp_setsize(vp, DIP(ip, size));
			ip->i_ffs1_db[nb] = newb;
			ffs_balloc_published(ip, pa, newb, fs->fs_bsize, 1);
			UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
			if (bpp != NULL) {
				bp = *bpp;
				*bpp = NULL;
				if (flags & B_SYNC) {
					error = bwrite_report(bp, recorded);
					if (error)
						return (error);
				} else
					bawrite(bp);
			}
		}
	}
	/*
	 * The first NDADDR blocks are direct blocks
	 */
	if (lbn < NDADDR) {
		nb = ip->i_ffs1_db[lbn];
		if (nb != 0 && ip->i_ffs1_size >= lblktosize(fs, lbn + 1)) {
			/*
			 * The block is an already-allocated direct block
			 * and the file already extends past this block,
			 * thus this must be a whole block.
			 * Just read the block (if requested).
			 */

			if (bpp != NULL) {
				error = bread(vp, lbn, fs->fs_bsize, bpp);
				if (error) {
					brelse(*bpp);
					return (error);
				}
			}
			return (0);
		}
		if (nb != 0) {
			/*
			 * Consider need to reallocate a fragment.
			 */
			osize = fragroundup(fs, blkoff(fs, ip->i_ffs1_size));
			nsize = fragroundup(fs, size);
			if (nsize <= osize) {
				/*
				 * The existing block is already
				 * at least as big as we want.
				 * Just read the block (if requested).
				 */
				if (bpp != NULL) {
					error = bread(vp, lbn, fs->fs_bsize,
					    bpp);
					if (error) {
						brelse(*bpp);
						return (error);
					}
					buf_adjcnt((*bpp), osize);
				}
				return (0);
			} else {
				/*
				 * The existing block is smaller than we
				 * want, grow it.
				 */
				error = ffs_balloc_realloc(ip, lbn,
				    ffs1_blkpref(ip, lbn, (int)lbn,
					&ip->i_ffs1_db[0]),
				    osize, nsize, cred, bpp, &newb, pa, 0);
				if (error)
					return (error);
			}
		} else {
			/*
			 * The block was not previously allocated,
			 * allocate a new block or fragment.
			 */

			if (ip->i_ffs1_size < lblktosize(fs, lbn + 1)) {
				nsize = fragroundup(fs, size);
				if (pa != NULL &&
				    lblkno(fs, ip->i_ffs1_size) == lbn)
					nsize = MAX(nsize, fragroundup(fs,
					    blkoff(fs, ip->i_ffs1_size)));
			} else
				nsize = fs->fs_bsize;
			error = ffs_alloc(ip, lbn,
			    ffs1_blkpref(ip, lbn, (int)lbn, &ip->i_ffs1_db[0]),
			    nsize, cred, &newb);
			if (error)
				return (error);
#ifdef UPC
			if (pa != NULL) {
				error = ffs_balloc_init(ip, newb, lbn, nsize,
				    flags, pa);
				if (error != 0) {
					(void)ffs_blkfree(ip, newb, nsize);
					mtx_enter(&ip->i_mtx);
					DIP_ADD(ip, blocks, -btodb(nsize));
					mtx_leave(&ip->i_mtx);
					(void)ufs_quota_free_blocks(ip,
					    btodb(nsize), cred);
					return (error);
				}
			}
#endif
			if (bpp != NULL) {
				*bpp = getblk(vp, lbn, fs->fs_bsize, 0, INFSLP);
				if (nsize < fs->fs_bsize)
					(*bpp)->b_bcount = nsize;
				(*bpp)->b_blkno = fsbtodb(fs, newb);
				if (flags & B_CLRBUF)
					clrbuf(*bpp);
			}
		}
		ip->i_ffs1_db[lbn] = newb;
		ffs_balloc_published(ip, pa, newb, nsize, 0);
		UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
		return (0);
	}

	/*
	 * Determine the number of levels of indirection.
	 */
	pref = 0;
	if ((error = ufs_getlbns(vp, lbn, indirs, &num)) != 0)
		return(error);
#ifdef DIAGNOSTIC
	if (num < 1)
		panic ("ffs1_balloc: ufs_bmaparray returned indirect block");
#endif
	/*
	 * Fetch the first indirect block allocating if necessary.
	 */
	--num;
	nb = ip->i_ffs1_ib[indirs[0].in_off];

	allocib = NULL;
	allocblk = allociblk;
	if (nb == 0) {
		/* A new indirect parent invalidates all cached block runs. */
		ufs_bmap_invalidate(ip);
		pref = ffs1_blkpref(ip, lbn, -indirs[0].in_off - 1, NULL);
	        error = ffs_alloc(ip, lbn, pref, (int)fs->fs_bsize,
				  cred, &newb);
		if (error)
			goto fail;
		nb = newb;

		*allocblk++ = nb;
		bp = getblk(vp, indirs[1].in_lbn, fs->fs_bsize, 0, INFSLP);
		bp->b_blkno = fsbtodb(fs, nb);
		clrbuf(bp);

		/*
		 * Write synchronously so that indirect blocks
		 * never point at garbage.
		 */
		if ((error = bwrite_report(bp, recorded)) != 0)
			goto fail;
		allocib = &ip->i_ffs1_ib[indirs[0].in_off];
		*allocib = nb;
		UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
	}

	/*
	 * Fetch through the indirect blocks, allocating as necessary.
	 */
	for (i = 1;;) {
		error = bread(vp, indirs[i].in_lbn,
		    (int)fs->fs_bsize, &bp);
		if (error) {
			brelse(bp);
			goto fail;
		}
		bap = (int32_t *)bp->b_data;
		nb = bap[indirs[i].in_off];
		if (i == num)
			break;
		i++;
		if (nb != 0) {
			brelse(bp);
			continue;
		}
		/* The new parent may cover more than the requested leaf. */
		ufs_bmap_invalidate(ip);
		if (pref == 0)
			pref = ffs1_blkpref(ip, lbn, i - num - 1, NULL);
		error = ffs_alloc(ip, lbn, pref, (int)fs->fs_bsize, cred,
				  &newb);
		if (error) {
			brelse(bp);
			goto fail;
		}
		nb = newb;
		*allocblk++ = nb;
		nbp = getblk(vp, indirs[i].in_lbn, fs->fs_bsize, 0, INFSLP);
		nbp->b_blkno = fsbtodb(fs, nb);
		clrbuf(nbp);

		/*
		 * Write synchronously so that indirect blocks
		 * never point at garbage.
		 */
		if ((error = bwrite_report(nbp, recorded)) != 0) {
			brelse(bp);
			goto fail;
		}
		bap[indirs[i - 1].in_off] = nb;
		if (allocib == NULL && unwindidx < 0)
			unwindidx = i - 1;
		/*
		 * If required, write synchronously, otherwise use
		 * delayed write.
		 */
		if (flags & B_SYNC) {
			error = bwrite_report(bp, recorded);
			if (error)
				goto writefail;
		} else {
			bdwrite(bp);
		}
	}
	/*
	 * Get the data block, allocating if necessary.
	 */
	if (nb == 0) {
		pref = ffs1_blkpref(ip, lbn, indirs[i].in_off, &bap[0]);
		error = ffs_alloc(ip, lbn, pref, (int)fs->fs_bsize, cred,
				  &newb);
		if (error) {
			brelse(bp);
			goto fail;
		}
		nb = newb;
		*allocblk++ = nb;
#ifdef UPC
		if (pa != NULL) {
			error = ffs_balloc_init(ip, nb, lbn, fs->fs_bsize,
			    flags, pa);
			if (error != 0) {
				brelse(bp);
				goto fail;
			}
		}
#endif
		if (bpp != NULL) {
			nbp = getblk(vp, lbn, fs->fs_bsize, 0, INFSLP);
			nbp->b_blkno = fsbtodb(fs, nb);
			if (flags & B_CLRBUF)
				clrbuf(nbp);
			*bpp = nbp;
		}
		bap[indirs[i].in_off] = nb;
		ffs_balloc_published(ip, pa, nb, fs->fs_bsize, 0);
		/*
		 * If required, write synchronously, otherwise use
		 * delayed write.
		 */
		if (flags & B_SYNC) {
			error = bwrite_report(bp, recorded);
			if (error)
				goto writefail;
		} else {
			bdwrite(bp);
		}
		return (0);
	}
	brelse(bp);
	if (bpp != NULL) {
		if (flags & B_CLRBUF) {
			error = bread(vp, lbn, (int)fs->fs_bsize, &nbp);
			if (error) {
				brelse(nbp);
				goto fail;
			}
		} else {
			nbp = getblk(vp, lbn, fs->fs_bsize, 0, INFSLP);
			nbp->b_blkno = fsbtodb(fs, nb);
		}
		*bpp = nbp;
	}
	return (0);

writefail:
	/*
	 * A failed metadata write may have installed the new block pointer
	 * on disk. Keep the allocation and quota charge. Initialize and
	 * submit the data buffer if the caller has not filled it. Return the
	 * metadata error even if the data write also fails.
	 */
	if (bpp != NULL && *bpp != NULL) {
		bp = *bpp;
		*bpp = NULL;
		clrbuf(bp);
		bp->b_flags |= B_NOCACHE;
		(void)bwrite(bp);
	}
	return (error);

fail:
	/* No new allocation needs initialization. */
	if (allocblk == allociblk)
		return (error);

	if (allocib != NULL) {
		/* Force the inode unlink even on an async mount. */
		nb = *allocib;
		*allocib = 0;
		UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
		if (ffs_update(ip, FFS_UPDATE_FORCE) != 0) {
			/* The on-disk root is uncertain. Keep its storage. */
			*allocib = nb;
			UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
			return (error);
		}
		unwindidx = 0;
	} else if (unwindidx >= 0) {
		int r;

		/*
		 * The new branch is detached before any referenced blocks are
		 * freed.
		 */
		r = bread(vp, indirs[unwindidx].in_lbn,
		    (int)fs->fs_bsize, &bp);
		if (r) {
			brelse(bp);
			return (error);
		}
		bap = (int32_t *)bp->b_data;
		bap[indirs[unwindidx].in_off] = 0;
		/* B_NOCACHE prevents MNT_ASYNC from delaying the unlink. */
		bp->b_flags |= B_NOCACHE;
		if (bwrite(bp) != 0)
			return (error);
	}

	if (unwindidx >= 0) {
		/*
		 * getblk waits for any in-flight descendant write. Discard
		 * delayed descendants so none can write after block reuse.
		 */
		for (i = unwindidx + 1; i <= num; i++) {
			bp = getblk(vp, indirs[i].in_lbn, (int)fs->fs_bsize,
			    0, INFSLP);
			bp->b_flags |= B_INVAL;
			brelse(bp);
		}
	}

	for (deallocated = 0, blkp = allociblk; blkp < allocblk; blkp++) {
		(void)ffs_blkfree(ip, *blkp, fs->fs_bsize);
		deallocated += fs->fs_bsize;
	}

	if (deallocated) {
		/*
		 * Restore user's disk quota because allocation failed.
		 */
		(void)ufs_quota_free_blocks(ip, btodb(deallocated), cred);

		mtx_enter(&ip->i_mtx);

		ip->i_ffs1_blocks -= btodb(deallocated);

		mtx_leave(&ip->i_mtx);
		UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
	}
	/* fsync would wait for pages that this allocation still holds BUSY. */
	if (pa == NULL)
		VOP_FSYNC(vp, p->p_ucred, MNT_WAIT, p);
	return (error);
}

#ifdef FFS2
int
ffs2_balloc(struct inode *ip, off_t off, int size, struct ucred *cred,
    int flags, struct buf **bpp, struct ffs_pagealloc *pa, int *recorded)
{
	daddr_t lbn, lastlbn, nb, newb, *blkp;
	daddr_t pref, *allocblk, allociblk[NIADDR + 1];
	daddr_t *bap, *allocib;
	int deallocated, osize, nsize, num, i, error, unwindidx, r;
	struct buf *bp, *nbp;
	struct indir indirs[NIADDR + 2];
	struct fs *fs;
	struct vnode *vp;
	struct proc *p;
	
	vp = ITOV(ip);
	fs = ip->i_fs;
	p = curproc;
	unwindidx = -1;

	lbn = lblkno(fs, off);
	size = blkoff(fs, off) + size;

	if (size > fs->fs_bsize)
		panic("ffs2_balloc: block too big");

	if (bpp != NULL)
		*bpp = NULL;

	if (lbn < 0)
		return (EFBIG);

	/*
	 * If the next write will extend the file into a new block, and the
	 * file is currently composed of a fragment, this fragment has to be
	 * extended to be a full block.
	 */
	lastlbn = lblkno(fs, ip->i_ffs2_size);
	if (lastlbn < NDADDR && lastlbn < lbn) {
		nb = lastlbn;
		osize = blksize(fs, ip, nb);
		if (osize < fs->fs_bsize && osize > 0) {
			error = ffs_balloc_realloc(ip, nb, ffs2_blkpref(ip,
			    lastlbn, nb, &ip->i_ffs2_db[0]), osize,
			    (int) fs->fs_bsize, cred, bpp, &newb, pa, 1);
			if (error)
				return (error);

			UFS_SET_SIZE(ip, lblktosize(fs, nb + 1));
			uvm_vnp_setsize(vp, DIP(ip, size));
			ip->i_ffs2_db[nb] = newb;
			ffs_balloc_published(ip, pa, newb, fs->fs_bsize, 1);
			UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);

			if (bpp) {
				bp = *bpp;
				*bpp = NULL;
				if (flags & B_SYNC) {
					error = bwrite_report(bp, recorded);
					if (error)
						return (error);
				} else
					bawrite(bp);
			}
		}
	}

	/*
	 * The first NDADDR blocks are direct.
	 */
	if (lbn < NDADDR) {

		nb = ip->i_ffs2_db[lbn];

		if (nb != 0 && ip->i_ffs2_size >= lblktosize(fs, lbn + 1)) {
			/*
			 * The direct block is already allocated and the file
			 * extends past this block, thus this must be a whole
			 * block. Just read it, if requested.
			 */
			if (bpp != NULL) {
				error = bread(vp, lbn, fs->fs_bsize, bpp);
				if (error) {
					brelse(*bpp);
					return (error);
				}
			}

			return (0);
		}

		if (nb != 0) {
			/*
			 * Consider the need to allocate a fragment.
			 */
			osize = fragroundup(fs, blkoff(fs, ip->i_ffs2_size));
			nsize = fragroundup(fs, size);

			if (nsize <= osize) {
				/*
				 * The existing block is already at least as
				 * big as we want. Just read it, if requested.
				 */
				if (bpp != NULL) {
					error = bread(vp, lbn, fs->fs_bsize,
					    bpp);
					if (error) {
						brelse(*bpp);
						return (error);
					}
					buf_adjcnt((*bpp), osize);
				}

				return (0);
			} else {
				/*
				 * The existing block is smaller than we want,
				 * grow it.
				 */
				error = ffs_balloc_realloc(ip, lbn,
				    ffs2_blkpref(ip, lbn, (int) lbn,
				    &ip->i_ffs2_db[0]), osize, nsize, cred,
				    bpp, &newb, pa, 0);
				if (error)
					return (error);
			}
		} else {
			/*
			 * The block was not previously allocated, allocate a
			 * new block or fragment.
			 */
			if (ip->i_ffs2_size < lblktosize(fs, lbn + 1)) {
				nsize = fragroundup(fs, size);
				if (pa != NULL &&
				    lblkno(fs, ip->i_ffs2_size) == lbn)
					nsize = MAX(nsize, fragroundup(fs,
					    blkoff(fs, ip->i_ffs2_size)));
			} else
				nsize = fs->fs_bsize;

			error = ffs_alloc(ip, lbn, ffs2_blkpref(ip, lbn,
			    (int) lbn, &ip->i_ffs2_db[0]), nsize, cred, &newb);
			if (error)
				return (error);
#ifdef UPC
			if (pa != NULL) {
				error = ffs_balloc_init(ip, newb, lbn, nsize,
				    flags, pa);
				if (error != 0) {
					(void)ffs_blkfree(ip, newb, nsize);
					mtx_enter(&ip->i_mtx);
					DIP_ADD(ip, blocks, -btodb(nsize));
					mtx_leave(&ip->i_mtx);
					(void)ufs_quota_free_blocks(ip,
					    btodb(nsize), cred);
					return (error);
				}
			}
#endif

			if (bpp != NULL) {
				bp = getblk(vp, lbn, fs->fs_bsize, 0, INFSLP);
				if (nsize < fs->fs_bsize)
					bp->b_bcount = nsize;
				bp->b_blkno = fsbtodb(fs, newb);
				if (flags & B_CLRBUF)
					clrbuf(bp);
				*bpp = bp;
			}
		}

		ip->i_ffs2_db[lbn] = newb;
		ffs_balloc_published(ip, pa, newb, nsize, 0);
		UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);

		return (0);
	}

	/*
	 * Determine the number of levels of indirection.
	 */
	pref = 0;
	error = ufs_getlbns(vp, lbn, indirs, &num);
	if (error)
		return (error);

#ifdef DIAGNOSTIC
	if (num < 1)
		panic("ffs2_balloc: ufs_bmaparray returned indirect block");
#endif

	/*
	 * Fetch the first indirect block allocating it necessary.
	 */
	--num;
	nb = ip->i_ffs2_ib[indirs[0].in_off];
	allocib = NULL;
	allocblk = allociblk;

	if (nb == 0) {
		/* A new indirect parent invalidates all cached block runs. */
		ufs_bmap_invalidate(ip);
		pref = ffs2_blkpref(ip, lbn, -indirs[0].in_off - 1, NULL);
		error = ffs_alloc(ip, lbn, pref, (int) fs->fs_bsize, cred,
		    &newb);
		if (error)
			goto fail;

		nb = newb;
		*allocblk++ = nb;
		bp = getblk(vp, indirs[1].in_lbn, fs->fs_bsize, 0, INFSLP);
		bp->b_blkno = fsbtodb(fs, nb);
		clrbuf(bp);

		/*
		 * Write synchronously so that indirect blocks never
		 * point at garbage.
		 */
		error = bwrite_report(bp, recorded);
		if (error)
			goto fail;

		unwindidx = 0;
		allocib = &ip->i_ffs2_ib[indirs[0].in_off];
		*allocib = nb;
		UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
	}

	/*
	 * Fetch through the indirect blocks, allocating as necessary.
	 */
	for (i = 1;;) {
		error = bread(vp, indirs[i].in_lbn,
		    (int)fs->fs_bsize, &bp);
		if (error) {
			brelse(bp);
			goto fail;
		}

		bap = (int64_t *) bp->b_data;
		nb = bap[indirs[i].in_off];

		if (i == num)
			break;

		i++;

		if (nb != 0) {
			brelse(bp);
			continue;
		}

		/* The new parent may cover more than the requested leaf. */
		ufs_bmap_invalidate(ip);
		if (pref == 0)
			pref = ffs2_blkpref(ip, lbn, i - num - 1, NULL);

		error = ffs_alloc(ip, lbn, pref, (int) fs->fs_bsize, cred,
		    &newb);
		if (error) {
			brelse(bp);
			goto fail;
		}

		nb = newb;
		*allocblk++ = nb;
		nbp = getblk(vp, indirs[i].in_lbn, fs->fs_bsize, 0, INFSLP);
		nbp->b_blkno = fsbtodb(fs, nb);
		clrbuf(nbp);

		/*
		 * Write synchronously so that indirect blocks never
		 * point at garbage.
		 */
		error = bwrite_report(nbp, recorded);
		if (error) {
			brelse(bp);
			goto fail;
		}

		if (unwindidx < 0)
			unwindidx = i - 1;

		bap[indirs[i - 1].in_off] = nb;

		/*
		 * If required, write synchronously, otherwise use delayed
		 * write.
		 */
		if (flags & B_SYNC) {
			error = bwrite_report(bp, recorded);
			if (error)
				goto writefail;
		} else
			bdwrite(bp);
	}

	/*
	 * Get the data block, allocating if necessary.
	 */
	if (nb == 0) {
		pref = ffs2_blkpref(ip, lbn, indirs[num].in_off, &bap[0]);

		error = ffs_alloc(ip, lbn, pref, (int)fs->fs_bsize, cred,
		    &newb);
		if (error) {
			brelse(bp);
			goto fail;
		}

		nb = newb;
		*allocblk++ = nb;
#ifdef UPC
		if (pa != NULL) {
			error = ffs_balloc_init(ip, nb, lbn, fs->fs_bsize,
			    flags, pa);
			if (error != 0) {
				brelse(bp);
				goto fail;
			}
		}
#endif
		if (bpp != NULL) {
			nbp = getblk(vp, lbn, fs->fs_bsize, 0, INFSLP);
			nbp->b_blkno = fsbtodb(fs, nb);
			if (flags & B_CLRBUF)
				clrbuf(nbp);
			*bpp = nbp;
		}

		bap[indirs[num].in_off] = nb;
		ffs_balloc_published(ip, pa, nb, fs->fs_bsize, 0);

		if (allocib == NULL && unwindidx < 0)
			unwindidx = i - 1;

		/*
		 * If required, write synchronously, otherwise use delayed
		 * write.
		 */
		if (flags & B_SYNC) {
			error = bwrite_report(bp, recorded);
			if (error)
				goto writefail;
		} else
			bdwrite(bp);

		return (0);
	}

	brelse(bp);

	if (bpp != NULL) {
		if (flags & B_CLRBUF) {
			error = bread(vp, lbn, (int)fs->fs_bsize, &nbp);
			if (error) {
				brelse(nbp);
				goto fail;
			}
		} else {
			nbp = getblk(vp, lbn, fs->fs_bsize, 0, INFSLP);
			nbp->b_blkno = fsbtodb(fs, nb);
			clrbuf(nbp);
		}

		*bpp = nbp;
	}

	return (0);

writefail:
	/*
	 * A failed metadata write may have installed the new block pointer
	 * on disk. Keep the allocation and quota charge. Initialize and
	 * submit the data buffer if the caller has not filled it. Return the
	 * metadata error even if the data write also fails.
	 */
	if (bpp != NULL && *bpp != NULL) {
		bp = *bpp;
		*bpp = NULL;
		clrbuf(bp);
		bp->b_flags |= B_NOCACHE;
		(void)bwrite(bp);
	}
	return (error);

fail:
	/* No new allocation needs initialization. */
	if (allocblk == allociblk)
		return (error);

	if (allocib != NULL) {
		/* Force the inode unlink even on an async mount. */
		nb = *allocib;
		*allocib = 0;
		UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
		if (ffs_update(ip, FFS_UPDATE_FORCE) != 0) {
			/* The on-disk root is uncertain. Keep its storage. */
			*allocib = nb;
			UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
			return (error);
		}
		unwindidx = 0;
	} else if (unwindidx >= 0) {
		/*
		 * The new branch is detached before any referenced blocks are
		 * freed.
		 */
		r = bread(vp, indirs[unwindidx].in_lbn,
		    (int)fs->fs_bsize, &bp);
		if (r) {
			brelse(bp);
			return (error);
		}
		bap = (int64_t *)bp->b_data;
		bap[indirs[unwindidx].in_off] = 0;
		/* B_NOCACHE prevents MNT_ASYNC from delaying the unlink. */
		bp->b_flags |= B_NOCACHE;
		if (bwrite(bp) != 0)
			return (error);
	}

	if (unwindidx >= 0) {
		/*
		 * getblk waits for any in-flight descendant write. Discard
		 * delayed descendants so none can write after block reuse.
		 */
		for (i = unwindidx + 1; i <= num; i++) {
			bp = getblk(vp, indirs[i].in_lbn, (int)fs->fs_bsize,
			    0, INFSLP);
			bp->b_flags |= B_INVAL;
			brelse(bp);
		}
	}

	for (deallocated = 0, blkp = allociblk; blkp < allocblk; blkp++) {
		(void)ffs_blkfree(ip, *blkp, fs->fs_bsize);
		deallocated += fs->fs_bsize;
	}

	if (deallocated) {
		/*
	 	 * Restore user's disk quota because allocation failed.
	 	 */
		(void) ufs_quota_free_blocks(ip, btodb(deallocated), cred);

		mtx_enter(&ip->i_mtx);

		ip->i_ffs2_blocks -= btodb(deallocated);

		mtx_leave(&ip->i_mtx);
		UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
	}
	/* fsync would wait for pages that this allocation still holds BUSY. */
	if (pa == NULL)
		VOP_FSYNC(vp, p->p_ucred, MNT_WAIT, p);
	return (error);
}
#endif /* FFS2 */

/*
 * Balloc defines the structure of file system storage by allocating the
 * physical blocks given the inode and the logical block number in a file.
 */
int
ffs_balloc(struct inode *ip, off_t off, int size, struct ucred *cred,
    int flags, struct buf **bpp)
{
	return ffs_balloc_report(ip, off, size, cred, flags, bpp, NULL);
}

int
ffs_balloc_report(struct inode *ip, off_t off, int size, struct ucred *cred,
    int flags, struct buf **bpp, int *recorded)
{
	int error;

	if (recorded != NULL)
		*recorded = 0;
	/* Fragment relocation must preserve the old contents in a buffer. */
	KASSERT(bpp != NULL);
	/* Regular file data resides in the vnode object. */
	KASSERT(!uvm_pc_enabled(ITOV(ip)));
	/*
	 * A mount reference keeps geometry valid across cylinder-group waits
	 * and rollback.
	 */
	ffs_cgcache_hold(ip->i_ump);
	/*
	 * A valid range invalidates just the corresponding logical blocks. An
	 * invalid range clears the entire map cache.
	 */
	if (off < 0 || size <= 0 || off > LLONG_MAX - (size - 1))
		ufs_bmap_update_begin(ip);
	else
		ufs_bmap_update_range(ip, lblkno(ip->i_fs, off),
		    lblkno(ip->i_fs, off + size - 1));
#ifdef FFS2
	if (ip->i_fs->fs_magic == FS_UFS2_MAGIC)
		error = ffs2_balloc(ip, off, size, cred, flags, bpp, NULL, recorded);
	else
#endif
		error = ffs1_balloc(ip, off, size, cred, flags, bpp, NULL, recorded);
	/*
	 * Rollback or a metadata write with uncertain results invalidates all
	 * cached runs.
	 */
	if (error != 0)
		ufs_bmap_invalidate(ip);
	ufs_bmap_update_end(ip);
	ffs_cgcache_release(ip->i_ump);
	return (error);
}

/* The caller holds the object pages busy before taking any indirect buffer. */
#ifdef UPC
int
ffs_balloc_pages(struct inode *ip, off_t off, int size, struct ucred *cred,
    int flags, struct ffs_pagealloc *pa)
{
	int error;

	KASSERT(pa != NULL);

	pa->fpa_wb_error = 0;

	/*
	 * A mount reference keeps geometry valid across cylinder-group waits
	 * and rollback.
	 */
	ffs_cgcache_hold(ip->i_ump);

	/*
	 * A valid range invalidates just the corresponding logical blocks. An
	 * invalid range clears the entire map cache.
	 */
	if (off < 0 || size <= 0 || off > LLONG_MAX - (size - 1))
		ufs_bmap_update_begin(ip);
	else
		ufs_bmap_update_range(ip, lblkno(ip->i_fs, off),
		    lblkno(ip->i_fs, off + size - 1));
#ifdef FFS2
	if (ip->i_fs->fs_magic == FS_UFS2_MAGIC)
		error = ffs2_balloc(ip, off, size, cred, flags, NULL, pa, &pa->fpa_wb_error);
	else
#endif
		error = ffs1_balloc(ip, off, size, cred, flags, NULL, pa, &pa->fpa_wb_error);

	/*
	 * Rollback or a metadata write with uncertain results invalidates all
	 * cached runs.
	 */
	if (error != 0)
		ufs_bmap_invalidate(ip);
	ufs_bmap_update_end(ip);
	ffs_cgcache_release(ip->i_ump);
	return error;
}
#endif
