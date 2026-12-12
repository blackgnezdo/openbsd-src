/*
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
 *	@(#)ffs_inode.c	8.8 (Berkeley) 10/19/94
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

/* File page allocation and I/O for FFS regular files. */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#include <machine/atomic.h>
#include <sys/mount.h>
#include <sys/limits.h>

#include <uvm/uvm.h>
#include <uvm/uvm_extern.h>
#include <uvm/uvm_vnode.h>
#include <uvm/uvm_pc.h>
#include <uvm/uvm_pc_io.h>

#include <ufs/ufs/quota.h>
#include <ufs/ufs/inode.h>
#include <ufs/ufs/ufsmount.h>
#include <ufs/ufs/ufs_extern.h>
#include <ufs/ffs/fs.h>
#include <ufs/ffs/ffs_extern.h>

#ifdef DIAGNOSTIC
/* Provider writes retain their inode/kernel guard instead of v_iolock. */
static void
ffs_assert_write_locked(struct vnode *vp)
{

	if (vn_is_backing_file(vp)) {
		KERNEL_ASSERT_LOCKED();
		KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
		return;
	}
	VN_IO_ASSERT_EXCLUSIVE(vp);
}
#else
#define ffs_assert_write_locked(vp) do { } while (0)
#endif

/*
 * The exclusive vnode lock protects this lookup. The mount and vnode remain
 * valid through I/O completion. Closing the provider leaves bp_devvp and
 * bp_caps intact. The I/O path checks readiness when it takes a provider
 * reference.
 */
struct bio_provider *
ffs_pageio_provider(struct vnode *vp)
{
	struct bio_provider *provider;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	provider = vp->v_mount != NULL ? vp->v_mount->mnt_io_provider : NULL;
	if (provider == NULL || provider->bp_devvp != VTOI(vp)->i_devvp ||
	    (provider->bp_caps & BIO_CAP_NOVFS) == 0 ||
	    (provider->bp_caps & BIO_CAP_PAGEIO) == 0)
		return NULL;
	return provider;
}

static unsigned int
ffs_pageio_class(struct vnode *vp)
{
	unsigned int class;
	int held;

	if (ffs_pageio_provider(vp) != NULL)
		return UVM_PC_IO_PHYSICAL;
	held = vfs_kernel_enter();
	class = uvm_pc_provider_class(VTOI(vp)->i_devvp);
	if (held)
		KERNEL_UNLOCK();
	return class;
}

/*
 * Sequential read-ahead covers one contiguous run of full pages. The caller
 * holds the kernel and vnode locks while checking the physical device and
 * its minphys limit. Adaptive callers also hold v_iolock shared. Requested
 * windows may grow, but every transfer obeys the block-I/O limits and any
 * smaller limit reported by the device.
 *
 * uvm_pc_readahead_ready checks the cache and available resources before BMAP.
 * A resident page needs no metadata lookup. BMAP can read an indirect block
 * synchronously. Only data transfer is asynchronous. Skip holes and the
 * partial page at EOF.
 *
 * The vnode stays locked until the VM marks the new pages BUSY and
 * increments u_nio. Later relocation or truncate then waits for those
 * pages. This read-ahead bypasses the file data buffer cache and stacked
 * devices.
 */
int
ffs_readahead_pages(void *v)
{
	struct vop_readahead_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct inode *ip = VTOI(vp);
	struct fs *fs = ip->i_fs;
	struct vnode *devvp = ip->i_ump->um_devvp;
	daddr_t lbn, bn;
	off_t off, end;
	size_t len;
	int boff, bsize, error, run;

	KERNEL_ASSERT_LOCKED();

	ap->a_queued = ap->a_limit = 0;
	KASSERT(VOP_ISLOCKED(vp) == LK_SHARED ||
	    VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	if (uvm_pc_provider_class(devvp) != UVM_PC_IO_PHYSICAL ||
	    ap->a_offset < 0 || ap->a_offset > LLONG_MAX - PAGE_MASK ||
	    ap->a_length == 0)
		return 0;

	ap->a_limit = trunc_page(bio_pageio_maxsize(devvp, fs->fs_bsize));
	if (ap->a_limit == 0)
		return 0;

	off = round_page((voff_t)ap->a_offset);
	end = trunc_page((voff_t)DIP(ip, size));
	if (off >= end || !uvm_pc_readahead_ready(vp, off))
		return 0;
	lbn = lblkno(fs, off);
	boff = blkoff(fs, off);
	bsize = blksize(fs, ip, lbn);
	if (boff >= bsize)
		return 0;

	error = VOP_BMAP(vp, lbn, NULL, &bn, &run);
	if (error != 0 || bn < 0 || run < 0)
		return 0;

	len = bsize - boff;
	if (bsize == fs->fs_bsize)
		len = ((size_t)MIN(run, MAXPHYS / bsize) + 1) * bsize - boff;
	len = MIN(len, MIN(ap->a_length, ap->a_limit));
	len = MIN(len, end - off);
	len = trunc_page(len);
	if (len != 0)
		ap->a_queued = uvm_pc_read_ahead(vp, devvp, off,
		    bn + btodb(boff), len);
	return 0;
}

/*
 * The vnode lock prevents truncation and block relocation until physical I/O
 * completes. The VM keeps the pages busy and u_nio raised through page
 * completion, which can outlast v_numoutput. data points to mapped pages or
 * the caller's private copy, including any allocation-time zeroes. This
 * transfer needs no page allocation, copying, data-buffer lookup or
 * VOP_READ/WRITE. BMAP can still read metadata through the buffer cache.
 */
int
ffs_pageio_phys(struct inode *ip, daddr_t bn, off_t off, caddr_t data,
    size_t len, int rw)
{
	return ffs_pageio_phys_report(ip, bn, off, data, len, rw, NULL);
}

/* Zero a scalar image or the indicated bytes of a borrowed busy vector. */
static int
ffs_pageio_zero(caddr_t data, struct vm_page **pages, size_t pos, size_t len)
{
	size_t copied;
	int error;

	if (pages == NULL) {
		memset(data, 0, len);
		return 0;
	}
	pages += atop(pos);
	pos &= PAGE_MASK;
	error = pmap_copy_pages(pages, howmany(pos + len, PAGE_SIZE), pos,
	    NULL, len, PMAP_COPY_TO_PAGE, &copied);
	return error != 0 ? error : copied != len ? EIO : 0;
}

/*
 * Fill busy file pages from existing extents. Holes and bytes beyond EOF read
 * as zeroes. A fill may extend past EOF when allocation needs the old EOF
 * page. Scalar and vector fills share the same mapping and fragment bounds.
 */
static int
ffs_pageio_read(struct vnode *vp, caddr_t data, struct vm_page **pages,
    int npages, off_t off, size_t len, int rw, int flags)
{
	struct inode *ip = VTOI(vp);
	struct fs *fs = ip->i_fs;
	daddr_t lbn, bn;
	off_t end;
	size_t n, valid, tail, pos = 0, pageoff;
	int boff, bsize, error, run;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	(void)flags;
	if (rw != UIO_READ)
		return (EOPNOTSUPP);
	if (vp->v_type != VREG || (data == NULL && pages == NULL) ||
	    (data != NULL && pages != NULL) || off < 0 || len == 0 ||
	    len > MAXBSIZE || off > LLONG_MAX - len ||
	    off % DEV_BSIZE != 0 || len % DEV_BSIZE != 0)
		return (EINVAL);
	if (pages != NULL && ((off & PAGE_MASK) != 0 ||
	    npages != howmany(len, PAGE_SIZE)))
		return EINVAL;

	end = DIP(ip, size);
	while (len != 0) {
		if (off >= end)
			return ffs_pageio_zero(data, pages, pos, len);
		lbn = lblkno(fs, off);
		boff = blkoff(fs, off);
		bsize = blksize(fs, ip, lbn);
		if (boff >= bsize)
			return (EIO);
		n = MIN(len, bsize - boff);
		error = VOP_BMAP(vp, lbn, NULL, &bn, &run);
		if (error != 0)
			return (error);
		if (bn != -1) {
			/*
			 * BMAP reports adjacency without another metadata read.
			 */
			if (bsize == fs->fs_bsize)
				n = MIN(len, ((size_t)run + 1) * bsize - boff);
			n = MIN(n, MIN(MAXBSIZE, MAXPHYS));
			/*
			 * The extent stops at the last allocated byte of an
			 * EOF fragment.
			 */
			if (n > end - off) {
				tail = blkoff(fs, end);
				n = MIN(n, end - off +
				    fragroundup(fs, tail) - tail);
			}
		}

		valid = MIN(n, end - off);
		if (bn == -1) {
			error = ffs_pageio_zero(data, pages, pos, n);
		} else {
			if (pages != NULL) {
				pageoff = pos & PAGE_MASK;
				error = ffs_pageio_phys_pages(ip,
				    bn + btodb(boff), off, pages + atop(pos),
				    howmany(pageoff + n, PAGE_SIZE),
				    pageoff, n);
			} else
				error = ffs_pageio_phys(ip,
				    bn + btodb(boff), off, data, n, UIO_READ);
			if (error != 0)
				return (error);
			if (valid < n)
				error = ffs_pageio_zero(
				    data != NULL ? data + valid : NULL,
				    pages, pos + valid, n - valid);
		}
		if (error != 0)
			return error;

		if (data != NULL)
			data += n;
		pos += n;
		off += n;
		len -= n;
	}
	return (0);
}

int
ffs_pageio(struct vnode *vp, caddr_t data, off_t off, size_t len, int rw,
    int flags)
{
	return ffs_pageio_read(vp, data, NULL, 0, off, len, rw, flags);
}

/*
 * ffs_balloc_busy_pages acquires the page ranges before it takes an indirect buffer.
 * It holds the vnode lock, makes the pages busy and removes writable PTEs. The
 * allocator can use either mappings of those pages or private copies. The
 * caller copies modified ranges back from a private copy on success or error
 * before releasing the pages. Page fill never calls this allocator.
 *
 * Growth requires the target range even when an existing fragment has enough
 * space. Growth across an unaligned EOF also requires the old EOF block,
 * including full direct and indirect blocks. Extending beyond a direct EOF
 * fragment can first expand it to a full block and update its block pointer.
 * The write caller restores the original size on rollback. A write fault can
 * allocate only within the existing file size.
 *
 * fpa_modified reports that the page bytes may have changed, even on error.
 * Allocation success and page dirty state are tracked separately.
 */
int
ffs_pagealloc(struct inode *ip, off_t off, int size, struct ucred *cred,
    int flags, struct ffs_pagealloc *pa)
{
	struct vnode *vp = ITOV(ip);
	struct fs *fs = ip->i_fs;
	daddr_t lbn, lastlbn, bn;
	off_t base, previous, osize;
	int error, needtarget, needprevious, growing, oldtail;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	if (pa == NULL)
		return (EINVAL);
	pa->fpa_modified = 0;
	pa->fpa_wb_error = 0;
	pa->fpa_published = pa->fpa_previous_published = -1;
	pa->fpa_allocated = pa->fpa_previous_allocated = 0;
	if (vp->v_type != VREG || off < 0 || size <= 0 ||
	    size > fs->fs_bsize - blkoff(fs, off) ||
	    off > LLONG_MAX - size ||
	    off > fs->fs_maxfilesize - size || cred == NOCRED ||
	    vnode_uvm(vp) == NULL ||
	    pa->fpa_object != &vnode_uvm(vp)->u_obj)
		return (EINVAL);
	if (fs->fs_ronly)
		return (EROFS);

	/* Every deferred byte must fit in object pages retained at EOF. */
	if ((pa->fpa_flags & FFS_PA_DEFER) &&
	    ((flags & B_SYNC) || (vp->v_mount->mnt_flag & MNT_SYNCHRONOUS) ||
	    fs->fs_bsize < PAGE_SIZE || (fs->fs_bsize & PAGE_MASK) ||
	    fs->fs_fsize > PAGE_SIZE))
		return (EINVAL);

	osize = DIP(ip, size);
	lbn = lblkno(fs, off);
	lastlbn = lblkno(fs, osize);
	base = lblktosize(fs, lbn);
	growing = off + size > osize;
	oldtail = blkoff(fs, osize);
	needprevious = growing && lastlbn < lbn && oldtail != 0;
	previous = lblktosize(fs, lastlbn);
	if (lastlbn < NDADDR && lastlbn < lbn &&
	    blksize(fs, ip, lastlbn) > 0 &&
	    blksize(fs, ip, lastlbn) < fs->fs_bsize) {
		if (DIP(ip, db[lastlbn]) == 0)
			return (EIO);
	}
	if (needprevious) {
		if (pa->fpa_previous == NULL ||
		    pa->fpa_previous_off != previous ||
		    pa->fpa_previous_len < fs->fs_bsize)
			return (EINVAL);
	}

	if (pa->fpa_flags & FFS_PA_PAGES) {
		/* The caller fills the busy pages before releasing them. */
		if ((flags & B_SYNC) ||
		    (vp->v_mount->mnt_flag & MNT_SYNCHRONOUS) ||
		    fs->fs_bsize < PAGE_SIZE || (fs->fs_bsize & PAGE_MASK) ||
		    needprevious || pa->fpa_target_off != base ||
		    pa->fpa_target_len < fs->fs_bsize)
			return (EINVAL);
		return (ffs_balloc_pages(ip, off, size, cred, flags, pa));
	}
	if (lbn < NDADDR)
		needtarget = DIP(ip, db[lbn]) == 0 ||
		    (lbn == lastlbn &&
		    fragroundup(fs, blkoff(fs, off) + size) >
		    fragroundup(fs, blkoff(fs, DIP(ip, size))));
	else {
		error = VOP_BMAP(vp, lbn, NULL, &bn, NULL);
		if (error != 0)
			return (error);
		needtarget = bn == -1;
	}
	needtarget |= growing;
	if (pa->fpa_flags & FFS_PA_PAYLOAD) {
		/*
		 * Only synchronous payload I/O needs a contiguous source image.
		 */
		if (needprevious || off != base || size <= 0 ||
		    size > fs->fs_bsize || (base & PAGE_MASK) ||
		    (fs->fs_bsize & PAGE_MASK) ||
		    pa->fpa_target_off != base ||
		    pa->fpa_target_len < fs->fs_bsize ||
		    ((flags & B_SYNC) && pa->fpa_target == NULL))
			return (EINVAL);
		return (ffs_balloc_pages(ip, off, size, cred, flags, pa));
	}
	if (needtarget) {
		if (pa->fpa_target == NULL || pa->fpa_target_off != base ||
		    pa->fpa_target_len < fs->fs_bsize)
			return (EINVAL);
	}

	/* Both ranges must be valid before either page mapping changes. */
	if (needprevious) {
		pa->fpa_modified |= FFS_PA_PREVIOUS;
		memset(pa->fpa_previous + oldtail, 0, fs->fs_bsize - oldtail);
	}
	if (needtarget) {
		/*
		 * Existing PTE stores past EOF must not become new file bytes.
		 */
		if (base >= osize) {
			pa->fpa_modified |= FFS_PA_TARGET;
			memset(pa->fpa_target, 0, fs->fs_bsize);
		} else if (osize - base < fs->fs_bsize) {
			pa->fpa_modified |= FFS_PA_TARGET;
			memset(pa->fpa_target + osize - base, 0,
			    fs->fs_bsize - (osize - base));
		}
	}

	return (ffs_balloc_pages(ip, off, size, cred, flags, pa));
}

/*
 * This routine saves the disk addresses for later writeback. Pages stay BUSY
 * until the transfer completes, and allocation and truncate must first acquire
 * all pages of any block they move or free. Pageout can therefore use these
 * addresses without locking the vnode or reading metadata. The caller reserved
 * replacement descriptors before making the pages busy. A swap installs each
 * new descriptor and leaves unused storage in the window. No descriptor
 * allocation can fail after a block pointer changes.
 */
static int
ffs_build_pagemaps(struct vnode *vp, struct uvm_pc_window *win)
{
	struct inode *ip = VTOI(vp);
	struct fs *fs = ip->i_fs;
	struct uvm_object *uobj = &vnode_uvm(vp)->u_obj;
	struct uvm_pc_map *map;
	struct vm_page *pg;
	off_t off, end, limit;
	daddr_t lbn, bn, mapped_lbn = -1, mapped_bn = -1;
	size_t n;
	int errors[UVM_PC_IO_MAXPAGES], holes[UVM_PC_IO_MAXPAGES];
	int i, boff, bsize, hole, error, firsterror = 0;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT(win->uw_npages > 0 && win->uw_npages <= nitems(errors));

	/*
	 * The vnode lock and BUSY pages keep the vnode and page offsets valid
	 * during metadata lookups.
	 */
	for (i = 0; i < win->uw_npages; i++) {
		pg = win->uw_pages[i];
		KASSERT(pg->uobject == uobj && (pg->pg_flags & PG_BUSY));
		map = win->uw_maps[i];
		KASSERT(map != NULL);
		error = hole = 0;
		off = pg->offset;
		if (off >= DIP(ip, size) &&
		    uvm_pc_pageout_bytes(pg, DIP(ip, size)) != 0) {
			/* Keep the disk map for unfinished fragment padding. */
			errors[i] = 0;
			holes[i] = -1;
			continue;
		}
		if (off < DIP(ip, size)) {
			map->um_devvp = ip->i_ump->um_devvp;
			map->um_class = ffs_pageio_class(vp);
			if (map->um_class >= UVM_PC_IO_CLASSES)
				error = EIO;
			map->um_iosize = MIN(fs->fs_fsize, PAGE_SIZE);
			map->um_nsegs = 0;
			limit = off + PAGE_SIZE;
			end = MIN(limit, DIP(ip, size));
			if (fragoff(fs, end) != 0)
				end += MIN(limit - end,
				    fs->fs_fsize - fragoff(fs, end));
			while (error == 0 && off < end) {
				lbn = lblkno(fs, off);
				boff = blkoff(fs, off);
				bsize = blksize(fs, ip, lbn);
				if (boff >= bsize) {
					error = EIO;
					break;
				}
				/*
				 * The vnode lock keeps the block mapping
				 * valid for this window.
				 */
				if (lbn == mapped_lbn) {
					bn = mapped_bn;
				} else {
					error = VOP_BMAP(vp, lbn, NULL, &bn, NULL);
					if (error != 0)
						break;
					mapped_lbn = lbn;
					mapped_bn = bn;
				}
				if (bn == -1) {
					hole = 1;
					break;
				}
				n = MIN(end - off, bsize - boff);
				/*
				 * Invalid geometry leaves the reserved map
				 * intact.
				 */
				if (map->um_nsegs == nitems(map->um_segs)) {
					error = EIO;
					break;
				}
				map->um_segs[map->um_nsegs].us_block =
				    bn + btodb(boff);
				map->um_segs[map->um_nsegs].us_offset =
				    off - pg->offset;
				map->um_segs[map->um_nsegs].us_len = n;
				map->um_nsegs++;
				off += n;
			}
		}
		errors[i] = error;
		holes[i] = hole;
	}

	/*
	 * All page maps are installed together under the object lock. BMAP and
	 * provider lookups precede this lock. The dirty and PTE checks below
	 * require it.
	 */
	rw_enter(uobj->vmobjlock, RW_WRITE);
	for (i = 0; i < win->uw_npages; i++) {
		pg = win->uw_pages[i];
		map = win->uw_maps[i];
		hole = holes[i];
		error = errors[i];
		KASSERT(pg->uobject == uobj && (pg->pg_flags & PG_BUSY));
		if (hole == -1)
			continue;
		/*
		 * A dirty page cannot safely survive losing its physical map.
		 */
		if (hole && ((pg->pg_flags & PG_DIRTYCHARGED) ||
		    !(pg->pg_flags & PG_CLEAN) || pmap_is_modified(pg)))
			error = EIO;
		if (error == 0) {
			if (!hole && pg->offset < DIP(ip, size))
				win->uw_maps[i] = uvm_pc_map_swap(pg, map);
			else
				uvm_pc_map_replace(pg, NULL);
		}
		if (firsterror == 0)
			firsterror = error;
	}
	rw_exit(uobj->vmobjlock);
	return (firsterror);
}

int
ffs_pagemap(struct vnode *vp, struct uvm_pc_window *win)
{
	return (ffs_build_pagemaps(vp, win));
}

int
ffs_vop_pagemap(void *v)
{
	struct vop_pagemap_args *ap = v;

	return (ffs_pagemap(ap->a_vp, ap->a_window));
}

/* Keep initialized pages belonging to the last retained allocation. */
void
ffs_page_resize_commit(struct vnode *vp, off_t size)
{
	struct inode *ip = VTOI(vp);
	struct fs *fs = ip->i_fs;
	off_t end = 0;
	daddr_t lbn;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	if (size != 0) {
		lbn = lblkno(fs, size - 1);
		end = lblktosize(fs, lbn) + blksize(fs, ip, lbn);
	}
	uvm_pc_resize_commit_alloc(vp, size, end);
}

/* Include pending initialization in the last block of a bounded flush. */
off_t
ffs_page_flush_end(struct vnode *vp, off_t end)
{
	struct inode *ip = VTOI(vp);
	struct fs *fs = ip->i_fs;
	off_t base, allocated;
	daddr_t lbn;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	if (DIP(ip, size) == 0)
		return end;
	lbn = lblkno(fs, DIP(ip, size) - 1);
	base = lblktosize(fs, lbn);
	allocated = base + blksize(fs, ip, lbn);
	if (end > base && end < allocated &&
	    uvm_pc_pending_padding(vp, allocated))
		end = allocated;
	return end;
}

static void
ffs_clear_pagemaps(struct uvm_pc_window *win)
{
	struct uvm_pc_map *map;
	int i;

	rw_enter(win->uw_uobj->vmobjlock, RW_WRITE);
	for (i = 0; i < win->uw_npages; i++) {
		map = uvm_pc_map_swap(win->uw_pages[i], NULL);
		/* Installing the first mapping may consume the spare. */
		if (win->uw_maps[i] == NULL)
			win->uw_maps[i] = map;
		else
			uvm_pc_map_free(map);
		KASSERT(win->uw_maps[i] != NULL);
	}
	rw_exit(win->uw_uobj->vmobjlock);
}

/*
 * Initialization writes zeroes outside the old/new EOF, or writes bytes to
 * storage before making them part of the file. Preserve the page's prior
 * dirty state instead of letting those kernel stores create dirty holes.
 * Content initialization acquires WRITE and removes user mappings. Fault
 * allocation initializes only its private image. The hole has no writable
 * mapping until its backing is complete. BUSY excludes new mappings and
 * pageout until both calls have completed.
 */
static void
ffs_page_init_begin(struct uvm_pc_window *win)
{
	struct vm_page *pg;
	int i;

	rw_enter(win->uw_uobj->vmobjlock, RW_WRITE);
	for (i = 0; i < win->uw_npages; i++) {
		pg = win->uw_pages[i];
		KASSERT(pg->pg_flags & PG_BUSY);
		uvm_pc_assert_charged(pg);
		if (pmap_is_modified(pg))
			atomic_clearbits_int(&pg->pg_flags, PG_CLEAN);
	}
	rw_exit(win->uw_uobj->vmobjlock);
}

static void
ffs_page_init_end(struct uvm_pc_window *win)
{
	struct vm_page *pg;
	int i;

	rw_enter(win->uw_uobj->vmobjlock, RW_WRITE);
	for (i = 0; i < win->uw_npages; i++) {
		pg = win->uw_pages[i];
		KASSERT(pg->pg_flags & PG_BUSY);
		if (pg->pg_flags & PG_CLEAN)
			pmap_clear_modify(pg);
	}
	rw_exit(win->uw_uobj->vmobjlock);
}

/* Retained initialization survives writeback EIO while its object is live. */
static void
ffs_dirty_initialized_pages(struct uvm_pc_window *win, off_t start, off_t end)
{
	struct vm_page *pg, *pages[UVM_PC_IO_MAXPAGES];
	int i, n = 0;

	if (start >= end)
		return;
	KASSERT(win->uw_npages <= nitems(pages));

	rw_enter(win->uw_uobj->vmobjlock, RW_WRITE);
	for (i = 0; i < win->uw_npages; i++) {
		pg = win->uw_pages[i];
		if (pg->offset >= end || pg->offset + PAGE_SIZE <= start ||
		    (pg->pg_flags & PG_RELEASED) || pg->pg_filemap == NULL)
			continue;
		atomic_setbits_int(&pg->pg_flags, PG_INITINMEM);
		atomic_clearbits_int(&pg->pg_flags, PG_CLEAN);
		pages[n++] = pg;
	}
	if (n != 0)
		uvm_pc_dirty_enter_batch(win->uw_uobj, pages, n);
	rw_exit(win->uw_uobj->vmobjlock);
}

/*
 * The new map records the disk address and allocated byte count. At EOF a
 * short fragment covers only its allocated bytes. Pages beyond it stay clean,
 * so a later extension cannot write an unallocated suffix. A fresh BMAP could
 * fail reading an indirect block after its pointer changed, losing the only
 * dirty copy of the initialized data. The pages and descriptors are already
 * reserved, so installing the maps needs no further lookup or allocation
 * before the pages are unbusied.
 */
static void
ffs_page_set_block_locked(struct vnode *vp, struct uvm_pc_window *win,
    off_t off, daddr_t bn, size_t bytes, int sync, unsigned int class)
{
	struct inode *ip = VTOI(vp);
	struct uvm_pc_map *map;
	struct vm_page *pg;
	int i, first;

	KASSERT(rw_write_held(win->uw_uobj->vmobjlock));
	KASSERT(class < UVM_PC_IO_CLASSES);
	KASSERT(off >= win->uw_start && (off & PAGE_MASK) == 0 &&
	    off - win->uw_start <= win->uw_len);
	KASSERT(bytes > 0 && bytes <= win->uw_len - (off - win->uw_start) &&
	    fragoff(ip->i_fs, bytes) == 0);
	first = atop(off - win->uw_start);

	for (i = 0; i < howmany(bytes, PAGE_SIZE); i++) {
		pg = win->uw_pages[first + i];
		map = win->uw_maps[first + i];
		KASSERT(map != NULL && pg->pg_filemap == NULL);
		KASSERT((pg->pg_flags & (PG_BUSY | PG_CLEAN)) ==
		    (PG_BUSY | PG_CLEAN));
		KASSERT(!(pg->pg_flags & PG_DIRTYCHARGED));
		map->um_devvp = ip->i_ump->um_devvp;
		map->um_class = class;
		map->um_iosize = MIN(ip->i_fs->fs_fsize, PAGE_SIZE);
		map->um_nsegs = 1;
		map->um_segs[0].us_block = bn + btodb(ptoa(i));
		map->um_segs[0].us_offset = 0;
		map->um_segs[0].us_len = MIN(PAGE_SIZE, bytes - ptoa(i));
		win->uw_maps[first + i] = uvm_pc_map_swap(pg, map);
		if (!sync)
			atomic_setbits_int(&pg->pg_flags, PG_INITINMEM);
	}
	if (!sync)
		uvm_pc_dirty_enter_batch(win->uw_uobj, win->uw_pages + first,
		    howmany(bytes, PAGE_SIZE));
}

static void
ffs_page_set_block(struct vnode *vp, struct uvm_pc_window *win,
    off_t off, daddr_t bn, size_t bytes, int sync, unsigned int class)
{

	rw_enter(win->uw_uobj->vmobjlock, RW_WRITE);
	ffs_page_set_block_locked(vp, win, off, bn, bytes, sync, class);
	rw_exit(win->uw_uobj->vmobjlock);
}

/*
 * Inode size already covers this installed allocation. Publish initialized
 * flags, VM EOF, maps and dirty charges before dropping the object lock.
 * No page is released here, even after an allocator or source-copy error.
 */
static void
ffs_page_set_new_block(struct vnode *vp, struct uvm_pc_window *win,
    off_t off, daddr_t bn, size_t bytes, off_t newsize, unsigned int class)
{

	KASSERT(newsize == DIP(VTOI(vp), size));
	KASSERT(bn >= 0 && newsize > off && (voff_t)(newsize - off) <= bytes);
	KASSERT(blkoff(VTOI(vp)->i_fs, off) == 0);
	KASSERT(vp->v_writeflags & VN_IO_WRITE_ACTIVE);
	rw_enter(win->uw_uobj->vmobjlock, RW_WRITE);
	uvm_pc_window_initialize_grow(win, off, round_page(bytes), newsize);
	ffs_page_set_block_locked(vp, win, off, bn, bytes, 0, class);
	rw_exit(win->uw_uobj->vmobjlock);
}

/*
 * The pages may already be dirty. Their new maps use the block address
 * returned by the allocator or a lookup made before the block pointer changed.
 * getrange reserved every descriptor, so installing a new pointer needs no
 * further BMAP, allocation or provider lookup. This block starts and ends on
 * page boundaries. Its pages cannot contain another block or hole. A zero
 * length restores a hole.
 */
static void
ffs_page_map_block(struct vnode *vp, struct uvm_pc_window *win,
    daddr_t bn, size_t bytes, unsigned int class)
{
	struct inode *ip = VTOI(vp);
	struct uvm_pc_map *map;
	struct vm_page *pg;
	int i;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT((win->uw_start & PAGE_MASK) == 0);
	KASSERT(class < UVM_PC_IO_CLASSES);
	KASSERT(bytes <= win->uw_len &&
	    bytes % MIN(ip->i_fs->fs_fsize, PAGE_SIZE) == 0);
	KASSERT((bn == -1) == (bytes == 0));
	KASSERT(bn >= 0 || bytes == 0);

	rw_enter(win->uw_uobj->vmobjlock, RW_WRITE);
	for (i = 0; i < howmany(bytes, PAGE_SIZE); i++) {
		pg = win->uw_pages[i];
		map = win->uw_maps[i];
		KASSERT((pg->pg_flags & (PG_BUSY | PG_RELEASED)) == PG_BUSY);
		KASSERT(pg->offset == win->uw_start + ptoa(i));
		KASSERT(map != NULL && pg->pg_filemap == NULL);
		map->um_devvp = ip->i_ump->um_devvp;
		map->um_class = class;
		map->um_iosize = MIN(ip->i_fs->fs_fsize, PAGE_SIZE);
		map->um_nsegs = 1;
		map->um_segs[0].us_block = bn + btodb(ptoa(i));
		map->um_segs[0].us_offset = 0;
		map->um_segs[0].us_len = MIN(PAGE_SIZE, bytes - ptoa(i));
		win->uw_maps[i] = uvm_pc_map_swap(pg, map);
	}
	rw_exit(win->uw_uobj->vmobjlock);
}

/*
 * Subpage blocks share object pages with unchanged siblings and holes.
 * Copy their geometry before mutation. Installing the new window can
 * exchange or free map descriptors, so this snapshot never retains a
 * descriptor pointer.
 */
struct ffs_blockmap_snapshot {
	struct vnode *fms_devvp;
	off_t fms_start;
	unsigned int fms_class;
	unsigned int fms_bsize;
	unsigned int fms_fsize;
	unsigned int fms_nblocks;
	struct {
		daddr_t fmb_bn;
		size_t fmb_bytes;
	} fms_blocks[MAXBSIZE / UVM_PC_MIN_RUN];
};

/* A clean page with an unprepared in-file hole has no writable map. */
static int
ffs_blockmap_compose(const struct ffs_blockmap_snapshot *snapshot,
    off_t offset, off_t size, struct uvm_pc_map *map)
{
	off_t off, end;
	size_t bytes;
	unsigned int block;

	map->um_nsegs = 0;
	if (offset >= size)
		return (0);
	map->um_devvp = snapshot->fms_devvp;
	map->um_class = snapshot->fms_class;
	map->um_iosize = snapshot->fms_fsize;
	end = MIN(offset + PAGE_SIZE, size);
	end = roundup(end, snapshot->fms_fsize);
	block = (offset - snapshot->fms_start) / snapshot->fms_bsize;
	for (off = offset; off < end; off += bytes, block++) {
		KASSERT(block < snapshot->fms_nblocks);
		KASSERT(map->um_nsegs < nitems(map->um_segs));
		bytes = MIN(end - off, snapshot->fms_bsize);
		if (snapshot->fms_blocks[block].fmb_bn == -1 ||
		    snapshot->fms_blocks[block].fmb_bytes < bytes) {
			map->um_nsegs = 0;
			return (0);
		}
		map->um_segs[map->um_nsegs].us_block =
		    snapshot->fms_blocks[block].fmb_bn;
		map->um_segs[map->um_nsegs].us_offset = off - offset;
		map->um_segs[map->um_nsegs].us_len = bytes;
		map->um_nsegs++;
	}
	return (1);
}

/* All fallible lookups and dirty-page coverage checks precede mutation. */
static int
ffs_blockmap_save(struct vnode *vp, struct uvm_pc_window *win,
    unsigned int class, struct ffs_blockmap_snapshot *snapshot)
{
	struct inode *ip = VTOI(vp);
	struct fs *fs = ip->i_fs;
	struct uvm_pc_map map;
	struct vm_page *pg;
	daddr_t lbn, bn;
	unsigned int i;
	int bytes, error = 0;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	if (fs->fs_bsize < UVM_PC_MIN_RUN || fs->fs_bsize >= PAGE_SIZE ||
	    (fs->fs_bsize & (fs->fs_bsize - 1)) != 0 ||
	    fs->fs_fsize < DEV_BSIZE || fs->fs_bsize % fs->fs_fsize != 0 ||
	    fs->fs_fsize % DEV_BSIZE != 0 ||
	    (win->uw_start & PAGE_MASK) != 0 || win->uw_len == 0 ||
	    win->uw_len > MAXBSIZE || (win->uw_len & PAGE_MASK) != 0 ||
	    win->uw_npages != atop(win->uw_len) ||
	    win->uw_len / fs->fs_bsize > nitems(snapshot->fms_blocks) ||
	    PAGE_SIZE / fs->fs_bsize > nitems(map.um_segs) ||
	    class >= UVM_PC_IO_CLASSES)
		return (EIO);
	snapshot->fms_devvp = ip->i_ump->um_devvp;
	snapshot->fms_start = win->uw_start;
	snapshot->fms_class = class;
	snapshot->fms_bsize = fs->fs_bsize;
	snapshot->fms_fsize = fs->fs_fsize;
	snapshot->fms_nblocks = win->uw_len / fs->fs_bsize;
	lbn = lblkno(fs, win->uw_start);
	for (i = 0; i < snapshot->fms_nblocks; i++, lbn++) {
		error = VOP_BMAP(vp, lbn, NULL, &bn, NULL);
		if (error != 0)
			return (error);
		bytes = bn == -1 ? 0 : blksize(fs, ip, lbn);
		if (bn < -1 || (bn != -1 && bytes == 0) || bytes < 0 ||
		    bytes > fs->fs_bsize || bytes % fs->fs_fsize != 0)
			return (EIO);
		snapshot->fms_blocks[i].fmb_bn = bn;
		snapshot->fms_blocks[i].fmb_bytes = bytes;
	}
	rw_enter(win->uw_uobj->vmobjlock, RW_WRITE);
	for (i = 0; i < win->uw_npages; i++) {
		pg = win->uw_pages[i];
		KASSERT(pg->uobject == win->uw_uobj);
		KASSERT((pg->pg_flags & (PG_BUSY | PG_RELEASED)) == PG_BUSY);
		KASSERT(pg->offset == win->uw_start + ptoa(i));
		KASSERT(win->uw_maps[i] != NULL || pg->pg_filemap != NULL);
		if (pg->offset < DIP(ip, size) &&
		    ((pg->pg_flags & PG_DIRTYCHARGED) ||
		    !(pg->pg_flags & PG_CLEAN) || pmap_is_modified(pg)) &&
		    !ffs_blockmap_compose(snapshot, pg->offset,
		    DIP(ip, size), &map)) {
			error = EIO;
			break;
		}
	}
	rw_exit(win->uw_uobj->vmobjlock);
	return (error);
}

/* Replace only the block whose allocated disk pointer was installed. */
static void
ffs_blockmap_replace(struct ffs_blockmap_snapshot *snapshot, off_t offset,
    daddr_t bn, size_t bytes)
{
	unsigned int block;

	KASSERT(offset >= snapshot->fms_start);
	KASSERT((offset - snapshot->fms_start) % snapshot->fms_bsize == 0);

	block = (offset - snapshot->fms_start) / snapshot->fms_bsize;
	KASSERT(block < snapshot->fms_nblocks);
	KASSERT(bn >= 0 && bytes > 0 && bytes <= snapshot->fms_bsize);
	KASSERT(bytes % snapshot->fms_fsize == 0);
	snapshot->fms_blocks[block].fmb_bn = bn;
	snapshot->fms_blocks[block].fmb_bytes = bytes;
}

/*
 * The reserved maps can be reattached to charged pages without another
 * allocation or lookup.
 */
static void
ffs_blockmap_install(struct uvm_pc_window *win,
    const struct ffs_blockmap_snapshot *snapshot, off_t size)
{
	struct uvm_pc_map *map;
	struct vm_page *pg;
	int i;

	rw_enter(win->uw_uobj->vmobjlock, RW_WRITE);
	for (i = 0; i < win->uw_npages; i++) {
		pg = win->uw_pages[i];
		map = win->uw_maps[i];
		KASSERT((pg->pg_flags & (PG_BUSY | PG_RELEASED)) == PG_BUSY);
		KASSERT(pg->offset == win->uw_start + ptoa(i));
		KASSERT(map != NULL && pg->pg_filemap == NULL);
		if (ffs_blockmap_compose(snapshot, pg->offset, size, map))
			win->uw_maps[i] = uvm_pc_map_swap(pg, map);
		else {
			/*
			 * Resize will dispose of charges
			 * wholly beyond the new EOF.
			 */
			KASSERT(pg->offset >= size ||
			    (!(pg->pg_flags & PG_DIRTYCHARGED) &&
			    (pg->pg_flags & PG_CLEAN) && !pmap_is_modified(pg)));
		}
	}
	rw_exit(win->uw_uobj->vmobjlock);
}

/* Reuse initialized EOF padding without a block lookup or spare maps. */
static int
ffs_write_append_resident(struct vnode *vp, struct uio *uio, size_t len,
    size_t bytes, struct ucred *cred, struct uvm_object *token, int *errorp)
{
	struct inode *ip = VTOI(vp);
	struct fs *fs = ip->i_fs;
	struct uvm_pc_window win;
	off_t off = uio->uio_offset, base;
	size_t resid = uio->uio_resid;
	int error, copyerror, puterror;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT(off == DIP(ip, size) && len != 0);
	ffs_assert_write_locked(vp);

	base = lblktosize(fs, lblkno(fs, off));
	KASSERT(off + len <= base + bytes);
	if (!uvm_pc_getrange_append_resident(vp, uio, len, base + bytes,
	    token, &win))
		return (0);

	error = copyerror = uvm_pc_window_append(&win, uio, len);
	if (resid != uio->uio_resid) {
		UFS_SET_SIZE(ip, uio->uio_offset);
		uvm_vnp_setsize(vp, uio->uio_offset);
		UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
	}
	puterror = uvm_pc_putrange(&win, 0);
	if (puterror != 0)
		error = puterror;
	if (copyerror == UVM_PC_RETRYUSER) {
		if (cred && cred->cr_uid != 0 && !vnoperm(vp))
			DIP_ASSIGN(ip, mode, DIP(ip, mode) & ~(ISUID | ISGID));
		VN_KNOTE(vp, NOTE_WRITE);
	}
	*errorp = error;
	return (1);
}

/* Append within existing backing without changing the block's other pages. */
static int
ffs_write_append(struct vnode *vp, struct uio *uio, size_t len, daddr_t bn,
    size_t bytes, struct ucred *cred)
{
	struct inode *ip = VTOI(vp);
	struct fs *fs = ip->i_fs;
	struct uvm_pc_window win;
	struct uvm_pc_image image = { 0 };
	struct uvm_pc_map *map;
	struct bio_provider *provider;
	struct vm_page *pg;
	off_t off = uio->uio_offset, base, start, end;
	size_t resid = uio->uio_resid, prefix, mapped;
	unsigned int class;
	int i, error, copyerror = 0, puterror, flags, held, unmapped;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT(off == DIP(ip, size) && bn >= 0 && len != 0);
	ffs_assert_write_locked(vp);

	base = lblktosize(fs, lblkno(fs, off));
	start = trunc_page(off);
	end = round_page(off + len);
	KASSERT(off + len <= base + bytes);
	class = ffs_pageio_class(vp);
	if (class >= UVM_PC_IO_CLASSES)
		return (EIO);
	flags = UVM_PC_WRITE | UVM_PC_DIRECT | UVM_PC_OVERWRITE |
	    UVM_PC_APPEND;
again:
	error = uvm_pc_getrange(vp, start, end - start, flags, &win);
	if (error != 0)
		goto outimage;

	/* A map needing more coverage must first finish its old output. */
	rw_enter(win.uw_uobj->vmobjlock, RW_WRITE);
	for (i = 0; i < win.uw_npages; i++) {
		pg = win.uw_pages[i];
		map = pg->pg_filemap;
		mapped = MIN(PAGE_SIZE, base + bytes - pg->offset);
		if (map != NULL && map->um_segs[0].us_len != mapped &&
		    (pg->pg_flags & PG_WRITEIMAGE))
			break;
	}
	rw_exit(win.uw_uobj->vmobjlock);
	if (i != win.uw_npages) {
		error = uvm_pc_putrange(&win, 0);
		if (error != 0)
			goto outimage;
		flags &= ~UVM_PC_APPEND;
		goto again;
	}

	/* Only a missing partial EOF page has old bytes to read. */
	pg = win.uw_pages[0];
	if ((pg->pg_flags & PG_FAKE) && start < off) {
		prefix = MIN(PAGE_SIZE, base + bytes - start);
		provider = ffs_pageio_provider(vp);
		if (provider != NULL)
			unmapped = bio_pageio_provider_unmapped(provider);
		else {
			held = vfs_kernel_enter();
			unmapped = bio_pageio_unmapped(ip->i_ump->um_devvp);
			if (held)
				KERNEL_UNLOCK();
		}
		if (!unmapped && image.ui_va == 0) {
			/* Reserve the read buffer without busy pages. */
			error = uvm_pc_putrange(&win, 0);
			if (error != 0)
				goto outimage;
			error = uvm_pc_alloc_image_get(&image, PAGE_SIZE, 1);
			if (error != 0)
				goto outimage;
			goto again;
		}
		if (unmapped)
			error = ffs_pageio_phys_pages(ip,
			    bn + btodb(start - base), start, win.uw_pages,
			    1, 0, prefix);
		else {
			error = ffs_pageio_phys(ip, bn + btodb(start - base),
			    start, (caddr_t)image.ui_va, prefix, UIO_READ);
			if (error == 0)
				uvm_pc_window_copy(&win, start,
				    (void *)image.ui_va, off - start,
				    UIO_WRITE);
		}
		if (error != 0)
			goto out;
	}

	/* Existing maps also belong to any immutable output still in flight. */
	rw_enter(win.uw_uobj->vmobjlock, RW_WRITE);
	for (i = 0; i < win.uw_npages; i++) {
		pg = win.uw_pages[i];
		mapped = MIN(PAGE_SIZE, base + bytes - pg->offset);
		if (pg->pg_filemap != NULL) {
			map = pg->pg_filemap;
			KASSERT(map->um_nsegs == 1 &&
			    map->um_segs[0].us_offset == 0 &&
			    map->um_segs[0].us_block ==
			    bn + btodb(pg->offset - base));
			if (map->um_segs[0].us_len == mapped)
				continue;
		}
		map = win.uw_maps[i];
		KASSERT(map != NULL && !(pg->pg_flags & PG_WRITEIMAGE));
		map->um_devvp = ip->i_ump->um_devvp;
		map->um_class = class;
		map->um_iosize = MIN(fs->fs_fsize, PAGE_SIZE);
		map->um_nsegs = 1;
		map->um_segs[0].us_block = bn + btodb(pg->offset - base);
		map->um_segs[0].us_offset = 0;
		map->um_segs[0].us_len = mapped;
		win.uw_maps[i] = uvm_pc_map_swap(pg, map);
	}
	rw_exit(win.uw_uobj->vmobjlock);

	error = copyerror = uvm_pc_window_append(&win, uio, len);
	if (resid != uio->uio_resid) {
		UFS_SET_SIZE(ip, uio->uio_offset);
		uvm_vnp_setsize(vp, uio->uio_offset);
		UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
	}
out:
	puterror = uvm_pc_putrange(&win, 0);
	if (puterror != 0)
		error = puterror;
outimage:
	if (image.ui_va != 0)
		uvm_pc_image_put(&image);
	if (copyerror == UVM_PC_RETRYUSER) {
		if (cred && cred->cr_uid != 0 && !vnoperm(vp))
			DIP_ASSIGN(ip, mode, DIP(ip, mode) & ~(ISUID | ISGID));
		VN_KNOTE(vp, NOTE_WRITE);
	}
	return (error);
}

/*
 * Keep the allocation and payload in one busy window. New blocks have no
 * bytes to read. A fragment being enlarged keeps its old bytes in these
 * pages until the replacement disk map is installed.
 */
static int
ffs_write_user_pages(struct vnode *vp, struct uio *uio, off_t off,
    size_t len, daddr_t oldbn, struct ucred *cred)
{
	struct inode *ip = VTOI(vp);
	struct fs *fs = ip->i_fs;
	struct uvm_pc_window win;
	struct ffs_pagealloc pa;
	off_t osize = DIP(ip, size), base, end, zero;
	size_t allocate, bytes, copied = 0, resid = 0;
	daddr_t bn;
	unsigned int class;
	int error, copyerror = 0, puterror, usable, oldspace;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT(fs->fs_bsize >= PAGE_SIZE && !(fs->fs_bsize & PAGE_MASK));

	base = lblktosize(fs, lblkno(fs, off));
	end = off + len;
	oldspace = oldbn == -1 ? 0 : blksize(fs, ip, lblkno(fs, off));
	class = ffs_pageio_class(vp);
	if (class >= UVM_PC_IO_CLASSES)
		return (EIO);
	if (oldbn == -1) {
		error = uvm_pc_getrange_new(vp, base, fs->fs_bsize, &win,
		    &usable);
		if (error != 0)
			return (error);
		if (!usable) {
			(void)uvm_pc_putrange(&win, 0);
			return (EIO);
		}
	} else {
		error = uvm_pc_getrange(vp, base, fs->fs_bsize,
		    UVM_PC_WRITE | UVM_PC_DIRECT | UVM_PC_ALLOCPAGES, &win);
		if (error != 0)
			return (error);
	}

	ffs_assert_write_locked(vp);
	ffs_page_init_begin(&win);
	memset(&pa, 0, sizeof(pa));
	pa.fpa_object = win.uw_uobj;
	pa.fpa_target_off = base;
	pa.fpa_target_len = fs->fs_bsize;
	pa.fpa_flags = FFS_PA_PAGES;
	allocate = base < osize ? MIN(fs->fs_bsize, osize - base) : 0;
	allocate = MAX(allocate, end - base);

	/* A relocating fragment must not retain its old disk map. */
	ffs_clear_pagemaps(&win);
	error = ffs_pagealloc(ip, base, allocate, cred, 0, &pa);
	bn = pa.fpa_published != -1 ? pa.fpa_published : oldbn;
	bytes = pa.fpa_published != -1 ? pa.fpa_allocated : oldspace;
	if (error != 0 && pa.fpa_published == -1) {
		ffs_page_init_end(&win);
		ffs_page_map_block(vp, &win, bn, bytes, class);
		goto release;
	}
	KASSERT(bn >= 0 && bytes >= allocate);

	/* An allocation error must not consume any of the user buffer. */
	if (error == 0 && uio != NULL)
		resid = uio->uio_resid;
	if (oldbn == -1)
		copyerror = uvm_pc_window_initialize(&win, base, fs->fs_bsize,
		    error == 0 ? uio : NULL,
		    error == 0 && uio != NULL ? len : 0);
	else {
		if (off > osize)
			uvm_pc_window_zero(&win, osize, off - osize);
		if (error == 0 && uio != NULL)
			copyerror = uvm_pc_window_move(&win, uio, len);
		if (error == 0 && uio != NULL)
			copied = resid - uio->uio_resid;
		zero = MAX(osize, off + copied);
		uvm_pc_window_zero(&win, zero, base + fs->fs_bsize - zero);
	}

	/*
	 * Keep the requested size until short-write cleanup has freed any
	 * unused fragments. The inode size determines their allocated length.
	 */
	if (end > DIP(ip, size)) {
		UFS_SET_SIZE(ip, end);
		uvm_vnp_setsize(vp, end);
	}
	ffs_page_init_end(&win);
	ffs_page_map_block(vp, &win, bn, bytes, class);
	if (pa.fpa_published != -1)
		ffs_dirty_initialized_pages(&win, base, base + bytes);
	else
		ffs_dirty_initialized_pages(&win, MAX(base, osize),
		    base + bytes);
	UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
	if (error == 0)
		error = copyerror;

release:
	puterror = uvm_pc_putrange(&win, 0);
	if (puterror != 0)
		error = puterror;
	if (copyerror == UVM_PC_RETRYUSER) {
		if (cred && cred->cr_uid != 0 && !vnoperm(vp))
			DIP_ASSIGN(ip, mode, DIP(ip, mode) & ~(ISUID | ISGID));
		VN_KNOTE(vp, NOTE_WRITE);
	}
	return (error);
}

/*
 * A block-aligned EOF has no backing beyond it. Keep one window across
 * successive allocations, but finish each block before allocating the next
 * one. A later allocation failure must not hide an earlier source fault.
 * WRITE_BEGIN excludes new write faults and wires in the growing range.
 * Pages in the final block's padding stay busy until they are initialized.
 */
static int
ffs_write_new_run(struct vnode *vp, struct uio *uio, size_t len,
    struct ucred *cred)
{
	struct inode *ip = VTOI(vp);
	struct fs *fs = ip->i_fs;
	struct uvm_pc_window win;
	struct ffs_pagealloc pa;
	off_t off = uio->uio_offset;
	size_t left = MIN(len, uio->uio_resid), payload;
	unsigned int class;
	int error, copyerror = 0, puterror, usable, kernel;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT(off == DIP(ip, size) && blkoff(fs, off) == 0);
	KASSERT(left != 0 && left <= MAXBSIZE);
	KASSERT(vp->v_writeflags & VN_IO_WRITE_ACTIVE);

	class = ffs_pageio_class(vp);
	if (class >= UVM_PC_IO_CLASSES)
		return (EIO);
	error = getinoquota(ip);
	if (error != 0)
		return (error);
	error = uvm_pc_getrange_new(vp, off, roundup(left, fs->fs_bsize),
	    &win, &usable);
	if (error != 0)
		return (error);
	if (!usable) {
		(void)uvm_pc_putrange(&win, 0);
		return (EIO);
	}

	ffs_assert_write_locked(vp);
	/* The window keeps any kernel lock required by the pmap. */
	while (left != 0) {
		payload = MIN(left, fs->fs_bsize);
		memset(&pa, 0, sizeof(pa));
		pa.fpa_object = win.uw_uobj;
		pa.fpa_target_off = off;
		pa.fpa_target_len = fs->fs_bsize;
		pa.fpa_flags = FFS_PA_PAGES;
		kernel = vfs_kernel_enter();
		error = ffs_pagealloc(ip, off, payload, cred, 0, &pa);
		if (kernel)
			KERNEL_UNLOCK();
		if (pa.fpa_published == -1) {
			KASSERT(error != 0);
			break;
		}
		KASSERT(pa.fpa_allocated >= payload);

		/* Metadata errors still need valid bytes in the new block. */
		copyerror = uvm_pc_window_initialize_data(&win, off,
		    round_page(pa.fpa_allocated), error == 0 ? uio : NULL,
		    error == 0 ? payload : 0);
		UFS_SET_SIZE(ip, off + payload);
		ffs_page_set_new_block(vp, &win, off, pa.fpa_published,
		    pa.fpa_allocated, off + payload, class);
		UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
		if (error == 0)
			error = copyerror;
		if (error != 0)
			break;
		off += payload;
		left -= payload;
	}
	puterror = uvm_pc_putrange(&win, 0);
	if (puterror != 0)
		error = puterror;
	if (copyerror == UVM_PC_RETRYUSER) {
		if (cred && cred->cr_uid != 0 && !vnoperm(vp))
			DIP_ASSIGN(ip, mode, DIP(ip, mode) & ~(ISUID | ISGID));
		VN_KNOTE(vp, NOTE_WRITE);
	}
	return (error);
}

/* Copy asynchronous writes into new or existing backing. */
int
ffs_write_user_block(struct vnode *vp, struct uio *uio, size_t len,
    struct ucred *cred, int flags, size_t *consumed, struct ffs_bmap_hint *hint,
    int *resizing, struct uvm_object *token)
{
	struct inode *ip = VTOI(vp);
	struct fs *fs = ip->i_fs;
	off_t off = uio->uio_offset, osize = DIP(ip, size), base;
	size_t payload, resid = uio->uio_resid;
	daddr_t bn, previous;
	int error, kernel;

	*consumed = 0;
	memset(hint, 0, sizeof(*hint));
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT(uio->uio_rw == UIO_WRITE);

	if ((uio->uio_segflg != UIO_USERSPACE &&
	    uio->uio_segflg != UIO_SYSSPACE) || (flags & B_SYNC) ||
	    (vp->v_mount->mnt_flag & MNT_SYNCHRONOUS) ||
	    fs->fs_bsize < PAGE_SIZE || (fs->fs_bsize & PAGE_MASK) ||
	    len == 0 || resid == 0 || uio->uio_iovcnt == 0)
		return (0);
	base = lblktosize(fs, lblkno(fs, off));
	if (off == osize && off == base &&
	    (vp->v_writeflags & VN_IO_WRITE_ACTIVE)) {
		error = ffs_write_new_run(vp, uio, len, cred);
		*consumed = resid - uio->uio_resid;
		return (error);
	}
	payload = MIN(MIN(len, resid), fs->fs_bsize - blkoff(fs, off));
	if (off == osize && off != base && off + payload <=
	    base + blksize(fs, ip, lblkno(fs, off)) &&
	    ffs_write_append_resident(vp, uio, payload,
	    blksize(fs, ip, lblkno(fs, off)), cred, token, &error)) {
		*consumed = resid - uio->uio_resid;
		return (error);
	}
	kernel = vfs_kernel_enter();
	error = VOP_BMAP(vp, lblkno(fs, off), NULL, &bn, NULL);
	if (kernel)
		KERNEL_UNLOCK();
	if (error != 0)
		return (error);
	if (bn != -1 && off + payload <= osize) {
		hint->ub_lbn = lblkno(fs, off);
		hint->ub_bn = bn;
		hint->ub_valid = 1;
		return (0);
	}
	if (bn != -1 && off == osize && off + payload <=
	    base + blksize(fs, ip, lblkno(fs, off))) {
		error = ffs_write_append(vp, uio, payload, bn,
		    blksize(fs, ip, lblkno(fs, off)), cred);
		*consumed = resid - uio->uio_resid;
		return (error);
	}
	kernel = vfs_kernel_enter();
	if (off + payload > osize && !*resizing) {
		error = uvm_pc_resize_begin(vp, off + payload,
		    lblktosize(fs, lblkno(fs, osize)));
		if (error != 0)
			goto out;
		*resizing = 1;
	}
	if ((error = getinoquota(ip)) != 0)
		goto out;

	/* Finish the old EOF block before acquiring the new target block. */
	if (base > osize && blkoff(fs, osize) != 0) {
		error = VOP_BMAP(vp, lblkno(fs, osize), NULL, &previous, NULL);
		if (error != 0)
			goto out;
		error = ffs_write_user_pages(vp, NULL, osize,
		    fs->fs_bsize - blkoff(fs, osize), previous, cred);
		if (error != 0)
			goto out;
	}
	error = ffs_write_user_pages(vp, uio, off, payload, bn, cred);
	*consumed = resid - uio->uio_resid;
out:
	if (kernel)
		KERNEL_UNLOCK();
	return (error);
}

/*
 * The saved kernel iovecs can initialize at most one block per call. A partial
 * asynchronous write, including a new EOF fragment, supplies the payload and
 * leaves the initializer to zero the prefix and suffix. Ineligible input
 * leaves the uio untouched for the caller's prepare and copy path.
 *
 * Partial synchronous writes, synchronous mounts with a partial payload,
 * blocks smaller than a page, fragment relocation and old EOF promotion take
 * the generic path. B_SYNC needs contiguous input to write the payload during
 * allocation. Otherwise the initialized pages stay dirty for writeback. Only
 * an installed block can advance the uio or EOF, and only by the accepted
 * payload. Padding never extends the file.
 */
int
ffs_write_new_block(struct vnode *vp, struct uio *uio, size_t len,
    struct ucred *cred, int flags, size_t *consumed, struct ffs_bmap_hint *hint)
{
	struct inode *ip = VTOI(vp);
	struct fs *fs = ip->i_fs;
	struct uvm_pc_window win;
	struct ffs_pagealloc pa;
	struct iovec *iov;
	off_t off = uio->uio_offset, osize = DIP(ip, size), base;
	size_t left, n, payload, allocate;
	daddr_t bn;
	unsigned int class;
	int error, puterror, i, overwritten, partial;

	*consumed = 0;
	memset(hint, 0, sizeof(*hint));
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT(uio->uio_rw == UIO_WRITE);

	/* User payload is copied only after its backing has been installed. */
	if (uio->uio_segflg != UIO_SYSSPACE)
		return 0;
	if (fs->fs_bsize < PAGE_SIZE || (fs->fs_bsize & PAGE_MASK) ||
	    uio->uio_iovcnt == 0 || len == 0 || uio->uio_resid == 0)
		return (0);
	base = lblktosize(fs, lblkno(fs, off));
	payload = MIN(MIN(len, uio->uio_resid), fs->fs_bsize - blkoff(fs, off));
	partial = off != base || payload != fs->fs_bsize;
	if (partial) {
		if ((flags & B_SYNC) || (vp->v_mount->mnt_flag & MNT_SYNCHRONOUS))
			return (0);
		/*
		 * resize_commit cannot retain padding pages wholly beyond EOF.
		 */
		if (fs->fs_fsize > PAGE_SIZE)
			return (0);
		/*
		 * The generic allocator handles promotion of the old EOF
		 * fragment.
		 */
		if (base > osize && blkoff(fs, osize) != 0)
			return (0);
	} else if (((flags & B_SYNC) &&
	    uio->uio_iov->iov_len < fs->fs_bsize) ||
	    (off >= osize && blkoff(fs, osize) != 0))
		return (0);
	for (left = payload, i = 0;
	    left != 0 && i < uio->uio_iovcnt; i++)
		left -= MIN(left, uio->uio_iov[i].iov_len);
	if (left != 0)
		return (0);
	class = ffs_pageio_class(vp);
	if (class >= UVM_PC_IO_CLASSES)
		return (EIO);

	error = VOP_BMAP(vp, lblkno(fs, base), NULL, &bn, NULL);
	if (error == 0 && base <= osize && fs->fs_bsize <= osize - base) {
		/*
		 * This lookup remains valid only until the vnode is unlocked
		 * or a block is allocated.
		 */
		hint->ub_lbn = lblkno(fs, base);
		hint->ub_bn = bn;
		hint->ub_valid = 1;
	}
	if (error != 0 || bn != -1)
		return (error);

	if ((error = getinoquota(ip)) != 0)
		goto failed;

	/*
	 * A payload changes the logical hole.
	 * Fault preparation supplies none.
	 */
	ffs_assert_write_locked(vp);
	error = uvm_pc_getrange_initialize(vp, base, fs->fs_bsize, uio,
	    payload, &win, &overwritten);
	if (error != 0)
		goto failed;

	/* A hole cannot have a writable grant or pre-existing dirty charge. */
	if (!overwritten) {
		error = uvm_pc_putrange(&win, 0);
		if (error != 0)
			goto failed;
		return (0);
	}

	memset(&pa, 0, sizeof(pa));
	pa.fpa_object = win.uw_uobj;
	if (flags & B_SYNC)
		pa.fpa_target = uio->uio_iov->iov_base;
	pa.fpa_target_off = base;
	pa.fpa_target_len = fs->fs_bsize;
	pa.fpa_flags = FFS_PA_PAYLOAD;
	pa.fpa_published = -1;
	hint->ub_valid = 0;

	/*
	 * Existing in-file holes need the whole block, EOF needs only its tail.
	 */
	allocate = base < osize ? MIN(fs->fs_bsize, osize - base) : 0;
	allocate = MAX(allocate, off - base + payload);
	error = ffs_pagealloc(ip, base, allocate, cred, flags, &pa);
	if (pa.fpa_published != -1) {
		/*
		 * A metadata write can install the block pointer before
		 * returning an error. Its block still needs initialization.
		 */
		if (off + payload > DIP(ip, size)) {
			UFS_SET_SIZE(ip, off + payload);
			uvm_vnp_setsize(vp, DIP(ip, size));
		}
		ffs_page_set_block(vp, &win, base, pa.fpa_published,
		    pa.fpa_allocated, flags & B_SYNC, class);
		left = payload;
		while (left != 0) {
			iov = uio->uio_iov;
			if (iov->iov_len == 0) {
				KASSERT(uio->uio_iovcnt > 1);
				uio->uio_iov++;
				uio->uio_iovcnt--;
				continue;
			}
			n = MIN(left, iov->iov_len);
			iov->iov_base = (char *)iov->iov_base + n;
			iov->iov_len -= n;
			left -= n;
		}
		uio->uio_offset += payload;
		uio->uio_resid -= payload;
		*consumed = payload;
		uvm_pc_window_access(&win, off, payload);
		UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
	} else {
		/*
		 * After allocation failure the cached hole must still read as
		 * zeroes.
		 */
		uvm_pc_window_zero(&win, base, fs->fs_bsize);
		KASSERT(error != 0);
	}
	ffs_page_init_end(&win);
	puterror = uvm_pc_putrange(&win, 0);
	if (puterror != 0)
		error = puterror;
failed:
	if (error != 0) {
		hint->ub_valid = 0;
	}
	return (error);
}

/*
 * A fault into a complete in-file hole has no user payload yet. Retain a
 * complete zero image, and install maps and dirty charges for every page,
 * before letting the fault restart. This is mandatory allocation
 * initialization, not a writable PTE grant or speculative fault-ahead dirty
 * charge. An intervening worker may write the zeroes before the eventual
 * user store.
 */
static int
ffs_balloc_fault(struct inode *ip, off_t base, struct ucred *cred,
    int *prepared)
{
	struct vnode *vp = ITOV(ip);
	struct uvm_pc_window win;
	struct ffs_pagealloc pa;
	unsigned int class;
	int error, puterror, initialized;

	*prepared = 0;

	/* OVERWRITE skips PAGEMAP. Check its provider precondition first. */
	class = ffs_pageio_class(vp);
	if (class >= UVM_PC_IO_CLASSES) {
		error = EIO;
		goto out;
	}
	error = uvm_pc_getrange_initialize(vp, base, ip->i_fs->fs_bsize,
	    NULL, 0, &win, &initialized);
	if (error != 0)
		goto out;
	if (!initialized) {
		error = uvm_pc_putrange(&win, 0);
		goto out;
	}
	memset(&pa, 0, sizeof(pa));
	pa.fpa_object = win.uw_uobj;
	pa.fpa_target_off = base;
	pa.fpa_target_len = ip->i_fs->fs_bsize;
	pa.fpa_flags = FFS_PA_PAYLOAD;
	pa.fpa_published = -1;
	error = ffs_pagealloc(ip, base, ip->i_fs->fs_bsize, cred, 0, &pa);
	if (pa.fpa_published != -1) {
		/*
		 * A block whose pointer was installed before an error still
		 * needs its zero-filled data.
		 */
		ffs_page_set_block(vp, &win, base, pa.fpa_published,
		    pa.fpa_allocated, 0, class);
		win.uw_flags |= UVM_PC_KEEPMAP;
		*prepared = 1;
	} else
		KASSERT(error != 0);
	ffs_page_init_end(&win);
	puterror = uvm_pc_putrange(&win, 0);
	if (puterror != 0)
		error = puterror;
out:

	return (error);
}

/*
 * The existing allocation covers the extension. The caller holds the vnode
 * exclusively from BMAP through this call, so the disk address and allocated
 * length remain valid. This routine acquires all pages and replacement maps
 * before changing the file. A fill or resource failure leaves the original
 * size and bytes intact.
 *
 * With the pages BUSY, it installs their maps, clears bytes after the old EOF,
 * then updates the size and charges the newly visible zeroes. This needs no
 * copy buffer, block allocation or subsequent metadata lookup. The caller
 * still drains synchronous writes. New or relocated storage must be
 * initialized before it becomes accessible.
 */
static int
ffs_extend_allocated(struct inode *ip, off_t off, int len, daddr_t bn,
    int space)
{
	struct vnode *vp = ITOV(ip);
	struct fs *fs = ip->i_fs;
	struct uvm_pc_window win;
	struct uvm_pc_map *map;
	struct vm_page *pg;
	off_t base = lblktosize(fs, lblkno(fs, off));
	off_t osize = DIP(ip, size), newsize = off + len, end;
	unsigned int class;
	int error, i;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT(bn >= 0 && base <= osize && newsize > osize);
	KASSERT(newsize - base <= space && space <= fs->fs_bsize);
	KASSERT(fs->fs_bsize >= PAGE_SIZE && !(fs->fs_bsize & PAGE_MASK));

	error = uvm_pc_getrange(vp, base, space,
	    UVM_PC_WRITE | UVM_PC_DIRECT, &win);
	if (error != 0)
		goto out;
	class = ffs_pageio_class(vp);
	if (class >= UVM_PC_IO_CLASSES) {
		error = EIO;
		(void)uvm_pc_putrange(&win, 0);
		goto out;
	}
	ffs_page_init_begin(&win);

	/*
	 * PAGEMAP may have consumed the spare descriptor needed for
	 * replacement.
	 */
	ffs_clear_pagemaps(&win);
	rw_enter(win.uw_uobj->vmobjlock, RW_WRITE);
	for (i = 0; i < win.uw_npages; i++) {
		pg = win.uw_pages[i];
		map = win.uw_maps[i];
		KASSERT(pg->pg_flags & PG_BUSY);
		KASSERT(map != NULL);
		if (pg->offset >= newsize && !(pg->pg_flags & PG_INITINMEM))
			continue;
		end = MIN(pg->offset + PAGE_SIZE,
		    (pg->pg_flags & PG_INITINMEM) ? base + space : newsize);
		if (fragoff(fs, end) != 0)
			end += MIN(pg->offset + PAGE_SIZE - end,
			    fs->fs_fsize - fragoff(fs, end));
		KASSERT(end <= base + space);
		map->um_devvp = ip->i_ump->um_devvp;
		map->um_class = class;
		map->um_iosize = MIN(fs->fs_fsize, PAGE_SIZE);
		map->um_nsegs = 1;
		map->um_segs[0].us_block = bn + btodb(pg->offset - base);
		map->um_segs[0].us_offset = 0;
		map->um_segs[0].us_len = end - pg->offset;
		win.uw_maps[i] = uvm_pc_map_swap(pg, map);
	}
	rw_exit(win.uw_uobj->vmobjlock);

	/*
	 * Clearing the old tail excludes mmap stores beyond EOF from the
	 * extension.
	 */
	uvm_pc_window_zero(&win, osize, base + space - osize);
	UFS_SET_SIZE(ip, newsize);
	uvm_vnp_setsize(vp, newsize);
	UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
	ffs_page_init_end(&win);
	ffs_dirty_initialized_pages(&win, osize, newsize);

	error = uvm_pc_putrange(&win, 0);
out:

	return error;
}

/*
 * ffs_balloc_busy_pages acquires the file pages before balloc can take an indirect
 * buffer. Page fill never enters this routine. When fs_bsize is smaller than a
 * page the two filesystem blocks can share a page. One combined range avoids
 * waiting for the same BUSY page twice.
 */
static int
ffs_balloc_busy_pages(struct inode *ip, off_t off, int len, struct ucred *cred,
    int flags, int keepmap, struct ffs_bmap_hint *hint, int *recorded)
{
	struct vnode *vp = ITOV(ip);
	struct fs *fs = ip->i_fs;
	struct uvm_pc_window previous, target;
	struct uvm_pc_image previous_image, target_image;
	struct ffs_blockmap_snapshot *snapshots = NULL;
	struct ffs_blockmap_snapshot *previousmap = NULL, *targetmap = NULL;
	struct ffs_blockmap_snapshot *prevmap;
	struct ffs_pagealloc pa;
	off_t osize, base, prevbase;
	daddr_t lbn, lastlbn, oldbn, prevbn = -1;
	int error, hasprevious, hastarget, merged, needprevious, oldspace;
	int prepared, known, defer, prevspace = 0;
	unsigned int class = UVM_PC_IO_CLASSES;
	int windowflags = UVM_PC_WRITE;
	int zeroprevious = 0, zerotarget = 0, error_recorded = 0;

	if (recorded != NULL)
		*recorded = 0;
	osize = DIP(ip, size);
	lbn = lblkno(fs, off);
	lastlbn = lblkno(fs, osize);
	base = lblktosize(fs, lbn);
	prevbase = lblktosize(fs, lastlbn);
	needprevious = off + len > osize && lastlbn < lbn &&
	    blkoff(fs, osize) != 0;

	/* The caller has held the vnode lock exclusively since the lookup. */
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	/*
	 * The hint is used once, before this call can change a block pointer.
	 */
	if (hint != NULL && hint->ub_valid && hint->ub_lbn == lbn) {
		oldbn = hint->ub_bn;
		error = 0;
	} else
		error = VOP_BMAP(vp, lbn, NULL, &oldbn, NULL);
	if (hint != NULL)
		hint->ub_valid = 0;
	if (error != 0)
		return (error);

	/* An already backed in-file range requires no content mutation. */
	if (off + len <= osize && oldbn != -1)
		return (0);

	/* A same-block EOF extension can fit in the existing allocation. */
	oldspace = blksize(fs, ip, lbn);
	if (oldbn != -1 && !needprevious && off + len > osize &&
	    base <= osize && off + len - base <= oldspace &&
	    fs->fs_bsize >= PAGE_SIZE && (fs->fs_bsize & PAGE_MASK) == 0)
		return ffs_extend_allocated(ip, off, len, oldbn, oldspace);

	/* Faults prepare existing in-file holes. They cannot grow the file. */
	KASSERT(!keepmap ||
	    (oldbn == -1 && off + len <= osize && !needprevious));

	if (keepmap && oldbn == -1 && !(flags & B_SYNC) &&
	    !(vp->v_mount->mnt_flag & MNT_SYNCHRONOUS) &&
	    fs->fs_bsize >= PAGE_SIZE && (fs->fs_bsize & PAGE_MASK) == 0 &&
	    base <= osize && fs->fs_bsize <= osize - base) {
		error = ffs_balloc_fault(ip, base, cred, &prepared);
		if (error != 0 || prepared)
			return (error);
	}

	memset(&pa, 0, sizeof(pa));
	pa.fpa_published = pa.fpa_previous_published = -1;
	known = fs->fs_bsize >= PAGE_SIZE && !(fs->fs_bsize & PAGE_MASK);
	defer = known && !(flags & B_SYNC) &&
	    !(vp->v_mount->mnt_flag & MNT_SYNCHRONOUS) &&
	    fs->fs_fsize <= PAGE_SIZE;
	class = ffs_pageio_class(vp);
	if (class >= UVM_PC_IO_CLASSES)
		return (EIO);
	if (known) {
		if (needprevious) {
			error = VOP_BMAP(vp, lastlbn, NULL, &prevbn, NULL);
			if (error != 0)
				return (error);
			prevspace = blksize(fs, ip, lastlbn);
		}
		if (defer)
			pa.fpa_flags = FFS_PA_DEFER;
	}

	/*
	 * Subpage geometry needs snapshots before acquiring any BUSY windows.
	 */
	if (!known) {
		KERNEL_LOCK();
		snapshots = mallocarray(2, sizeof(*snapshots), M_TEMP, M_NOWAIT);
		KERNEL_UNLOCK();
		if (snapshots == NULL)
			return EAGAIN;
		previousmap = &snapshots[0];
		targetmap = &snapshots[1];
	}
	memset(&previous_image, 0, sizeof(previous_image));
	memset(&target_image, 0, sizeof(target_image));
	hasprevious = hastarget = merged = 0;

	/*
	 * The allocator needs complete block images while it changes backing.
	 * Reserve both before acquiring local busy pages. A fault into a wired
	 * hole preserves the cached bytes and changes only its backing.
	 */
	error = uvm_pc_alloc_image_get(&target_image, fs->fs_bsize, 1);
	if (error == 0 && needprevious)
		error = uvm_pc_alloc_image_get(&previous_image, fs->fs_bsize, 1);
	if (error != 0)
		goto release_images;
	if (keepmap)
		windowflags = UVM_PC_DIRECT;
	if (needprevious && round_page(prevbase + fs->fs_bsize) >
	    trunc_page(base)) {
		error = uvm_pc_getrange(vp, prevbase,
		    base + fs->fs_bsize - prevbase, windowflags, &target);
		if (error != 0)
			goto release_images;
		hastarget = merged = 1;
	} else if (needprevious) {
		/*
		 * Both windows must be released before waiting for free
		 * resources.
		 */
		error = uvm_pc_getrange_pair(vp, prevbase, fs->fs_bsize,
		    base, fs->fs_bsize, windowflags, &previous, &target);
		if (error != 0)
			goto release_images;
		hasprevious = hastarget = 1;
	} else {
		error = uvm_pc_getrange(vp, base, fs->fs_bsize,
		    windowflags, &target);
		if (error != 0)
			goto release_images;
		hastarget = 1;
	}
	if (!known) {
		error = ffs_blockmap_save(vp, &target, class, targetmap);
		if (error != 0)
			goto release;
		if (hasprevious) {
			error = ffs_blockmap_save(vp, &previous, class, previousmap);
			if (error != 0)
				goto release;
		}
		if (needprevious) {
			prevmap = merged ? targetmap : previousmap;
			prevbn = prevmap->fms_blocks[(prevbase -
			    prevmap->fms_start) / fs->fs_bsize].fmb_bn;
			if (prevbn == -1 && (lastlbn >= NDADDR ||
			    fragroundup(fs, blkoff(fs, osize)) == fs->fs_bsize)) {
				error = EIO;
				goto release;
			}
		}
	}

	/* The first window also attaches a previously unmapped vnode object. */
	pa.fpa_object = target.uw_uobj;
	pa.fpa_target_off = base;
	pa.fpa_target_len = fs->fs_bsize;
	if (needprevious) {
		pa.fpa_previous_off = prevbase;
		pa.fpa_previous_len = fs->fs_bsize;
	}
	pa.fpa_target = (caddr_t)target_image.ui_va;
	uvm_pc_window_copy(&target, base, pa.fpa_target,
	    fs->fs_bsize, UIO_READ);
	if (needprevious) {
		pa.fpa_previous = (caddr_t)previous_image.ui_va;
		uvm_pc_window_copy(merged ? &target : &previous,
		    prevbase, pa.fpa_previous, fs->fs_bsize, UIO_READ);
	}
	ffs_page_init_begin(&target);
	if (hasprevious)
		ffs_page_init_begin(&previous);
	oldspace = blksize(fs, ip, lbn);

	/*
	 * balloc and realloccg zero new or enlarged blocks. A buffered write
	 * can defer this output by keeping the pages dirty and recording the
	 * exact disk address and length installed by allocation. Synchronous
	 * writes and blocks smaller than a page still initialize the disk
	 * here. An existing allocation needs only the bytes past the old EOF
	 * cleared in the file pages.
	 */
	if (needprevious && (lastlbn >= NDADDR ||
	    fragroundup(fs, blkoff(fs, osize)) == fs->fs_bsize)) {
		memset(pa.fpa_previous + blkoff(fs, osize), 0,
		    fs->fs_bsize - blkoff(fs, osize));
		zeroprevious = 1;
		/* Subpage blocks can share a page with an unallocated hole. */
		if (fs->fs_bsize < PAGE_SIZE) {
			error = ffs_pageio_phys_report(ip, prevbn, prevbase,
			    pa.fpa_previous, fs->fs_bsize, UIO_WRITE, &error_recorded);
			if (error != 0)
				goto out;
			zeroprevious = 0;
		}
	}
	if (off + len > osize && oldbn != -1 && (lbn >= NDADDR ||
	    fragroundup(fs, blkoff(fs, off) + len) <= oldspace)) {
		if (base >= osize)
			memset(pa.fpa_target, 0, fs->fs_bsize);
		else
			memset(pa.fpa_target + osize - base, 0,
			    fs->fs_bsize - (osize - base));
		zerotarget = 1;
		if (fs->fs_bsize < PAGE_SIZE) {
			error = ffs_pageio_phys_report(ip, oldbn, base, pa.fpa_target,
			    oldspace, UIO_WRITE, &error_recorded);
			if (error != 0)
				goto out;
			zerotarget = 0;
		}
	}

	/*
	 * The old disk map must be removed before a fragment moves or is
	 * freed.
	 */
	ffs_clear_pagemaps(&target);
	if (hasprevious)
		ffs_clear_pagemaps(&previous);
	error = ffs_pagealloc(ip, off, len, cred, flags, &pa);
	error_recorded = pa.fpa_wb_error;

	/*
	 * The allocator may have zeroed a range even when it returns an error.
	 * Fault allocation changes only backing. Its cache bytes stay intact.
	 */
	if (!keepmap) {
		uvm_pc_window_copy(&target, base, pa.fpa_target,
		    fs->fs_bsize, UIO_WRITE);
		if (needprevious)
			uvm_pc_window_copy(merged ? &target : &previous,
			    prevbase, pa.fpa_previous, fs->fs_bsize, UIO_WRITE);
	}
	if ((error == 0 || (defer && pa.fpa_published != -1)) &&
	    off + len > DIP(ip, size)) {
		UFS_SET_SIZE(ip, off + len);
		uvm_vnp_setsize(vp, off + len);
		UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
	}
	ffs_page_init_end(&target);
	if (hasprevious)
		ffs_page_init_end(&previous);
	if (known) {
		KASSERT(!merged && hasprevious == needprevious);
		/*
		 * The old EOF fragment may already have grown even if
		 * allocating the target block fails.
		 */
		if (pa.fpa_published != -1) {
			ffs_page_map_block(vp, &target, pa.fpa_published,
			    pa.fpa_allocated, class);
			if (defer)
				ffs_dirty_initialized_pages(&target, base,
				    base + pa.fpa_allocated);
		} else
			ffs_page_map_block(vp, &target, oldbn,
			    oldbn == -1 ? 0 : oldspace, class);
		if (hasprevious) {
			if (pa.fpa_previous_published != -1) {
				ffs_page_map_block(vp, &previous,
				    pa.fpa_previous_published,
				    pa.fpa_previous_allocated, class);
				if (defer)
					ffs_dirty_initialized_pages(&previous, prevbase,
					    prevbase + pa.fpa_previous_allocated);
			} else
				ffs_page_map_block(vp, &previous, prevbn,
				    prevbn == -1 ? 0 : prevspace, class);
		}
	} else {
		if (pa.fpa_published != -1)
			ffs_blockmap_replace(targetmap, base, pa.fpa_published,
			    pa.fpa_allocated);
		if (pa.fpa_previous_published != -1)
			ffs_blockmap_replace(merged ? targetmap : previousmap,
			    prevbase, pa.fpa_previous_published,
			    pa.fpa_previous_allocated);
		ffs_blockmap_install(&target, targetmap, DIP(ip, size));
		if (hasprevious)
			ffs_blockmap_install(&previous, previousmap,
			    DIP(ip, size));
	}

	/*
	 * Only newly exposed in-file zeroes need delayed output. A failed
	 * target allocation may still have advanced EOF past the old block.
	 */
	if (zeroprevious)
		ffs_dirty_initialized_pages(merged ? &target : &previous, osize,
		    MIN(DIP(ip, size), prevbase + fs->fs_bsize));
	if (zerotarget)
		ffs_dirty_initialized_pages(&target, MAX(osize, base),
		    MIN(DIP(ip, size), base + oldspace));

	/*
	 * Only an initialized fault block with its block pointer installed can
	 * keep its backing.
	 */
	if (keepmap && error == 0)
		target.uw_flags |= UVM_PC_KEEPMAP;
	goto release;
out:
	/*
	 * Old dirty bytes and newly visible zeroes must survive both success
	 * and error. In-file fault allocation has preserved those bytes.
	 */
	if (!keepmap) {
		uvm_pc_window_copy(&target, base, pa.fpa_target,
		    fs->fs_bsize, UIO_WRITE);
		if (needprevious)
			uvm_pc_window_copy(merged ? &target : &previous,
			    prevbase, pa.fpa_previous, fs->fs_bsize, UIO_WRITE);
	}
	ffs_page_init_end(&target);
	if (hasprevious)
		ffs_page_init_end(&previous);
release:
	if (hastarget)
		uvm_pc_putrange(&target, 0);
	if (hasprevious && !merged)
		uvm_pc_putrange(&previous, 0);
release_images:
	if (target_image.ui_va != 0 || previous_image.ui_va != 0) {
		if (target_image.ui_va != 0)
			uvm_pc_image_put(&target_image);
		if (previous_image.ui_va != 0)
			uvm_pc_image_put(&previous_image);
	}
	if (snapshots != NULL) {
		KERNEL_LOCK();
		free(snapshots, M_TEMP, 2 * sizeof(*snapshots));
		KERNEL_UNLOCK();
	}
	if (recorded != NULL)
		*recorded = error != 0 && error_recorded;
	return (error);
}

/*
 * Each page the caller will dirty needs backing for its entire in-file range.
 * newsize can exceed the current size during resize. Installing each
 * initialized extent before the next allocation lets blksize() see the updated
 * size.
 */
static int
ffs_prepare_block_range(struct vnode *vp, off_t off, size_t len, off_t newsize,
    struct ucred *cred, int flags, size_t *prepared, int keepmap,
    struct ffs_bmap_hint *hint)
{
	struct inode *ip = VTOI(vp);
	struct fs *fs = ip->i_fs;
	off_t start = off, end, backed;
	int error, n;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	if (prepared != NULL)
		*prepared = 0;
	if (vp->v_type != VREG || off < 0 || len == 0 ||
	    off > LLONG_MAX - len || newsize < DIP(ip, size) ||
	    newsize > fs->fs_maxfilesize)
		return (EINVAL);
	if (fs->fs_ronly)
		return (EROFS);

	/*
	 * A distant growth can expose more filesystem blocks in the old
	 * partial VM page. Back that page before retaining its dirty data
	 * or granting it writable again under the larger EOF.
	 */
	if (newsize > DIP(ip, size) && (DIP(ip, size) & PAGE_MASK) &&
	    trunc_page(off) > trunc_page(DIP(ip, size))) {
		end = DIP(ip, size) + MIN(newsize - DIP(ip, size),
		    PAGE_SIZE - (DIP(ip, size) & PAGE_MASK));
		error = ffs_prepare_page_backing(vp, DIP(ip, size),
		    end - DIP(ip, size), end, cred, flags);
		if (error != 0)
			return (error);
	}

	end = MIN(off + len, newsize);
	if (end & PAGE_MASK)
		end += MIN(newsize - end, PAGE_SIZE - (end & PAGE_MASK));
	off = trunc_page(off);
	if ((error = getinoquota(ip)) != 0)
		return (error);

	while (off < end) {
		n = MIN(end - off, fs->fs_bsize - blkoff(fs, off));
		error = ffs_balloc_busy_pages(ip, off, n, cred, flags, keepmap, hint, NULL);
		if (error != 0)
			return (error);
		off += n;
		if (off > DIP(ip, size)) {
			UFS_SET_SIZE(ip, off);
			uvm_vnp_setsize(vp, off);
			UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
		}
		if (prepared != NULL) {
			/*
			 * A later allocation can fail after this block commits.
			 * Only complete in-file pages may then be dirtied. A
			 * filesystem block can be smaller than a VM page.
			 */
			backed = off;
			if (backed < DIP(ip, size))
				backed = trunc_page(backed);
			if (backed > start)
				*prepared = MIN(len, backed - start);
		}
	}

	if (prepared != NULL)
		*prepared = len;
	return (0);
}

int
ffs_prepare_page_backing(struct vnode *vp, off_t off, size_t len, off_t newsize,
    struct ucred *cred, int flags)
{
	return (ffs_prepare_block_range(vp, off, len, newsize, cred, flags,
	    NULL, 0, NULL));
}

/* Return a backed prefix even if a later block could not be allocated. */
int
ffs_prepare_write_backing(struct vnode *vp, off_t off, size_t len,
    struct ucred *cred, int flags, size_t *prepared, struct ffs_bmap_hint *hint)
{
	struct inode *ip = VTOI(vp);

	/* A first-block hint must not cross iterations or a vnode unlock. */
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	return (ffs_prepare_block_range(vp, off, len,
	    MAX(DIP(ip, size), off + len), cred, flags, prepared, 0, hint));
}

int
ffs_vop_pageio(void *v)
{
	struct vop_pageio_args *ap = v;
	struct bio_provider *provider;
	int held, unmapped;

	if (ap->a_pages != NULL) {
		/* Decide before any BMAP, zeroing or I/O changes the run. */
		provider = ffs_pageio_provider(ap->a_vp);
		if (provider != NULL)
			unmapped = bio_pageio_provider_unmapped(provider);
		else {
			held = vfs_kernel_enter();
			unmapped = bio_pageio_unmapped(VTOI(ap->a_vp)->i_devvp);
			if (held)
				KERNEL_UNLOCK();
		}
		if (!unmapped)
			return EOPNOTSUPP;
		ap->a_accepted = 1;
	}
	return ffs_pageio_read(ap->a_vp, ap->a_data, ap->a_pages,
	    ap->a_npages, ap->a_offset, ap->a_len, ap->a_rw, ap->a_flags);
}

int
ffs_vop_pageprepare(void *v)
{
	struct vop_pageprepare_args *ap = v;
	struct inode *ip = VTOI(ap->a_vp);

	if (ap->a_vp->v_type != VREG || ap->a_offset < 0 ||
	    ap->a_len == 0 || ap->a_offset >= DIP(ip, size) ||
	    ap->a_offset > LLONG_MAX - ap->a_len)
		return (EINVAL);

	/*
	 * Synchronous initialization leaves the disk map clean. Deferred
	 * initialization keeps dirty zeroes and backing for the complete
	 * block. Neither case records a writable PTE or charges speculative
	 * faults. The next getrange holds the faulting page. The restarted
	 * fault rechecks the mappings and permissions even after a failed PTE
	 * installation.
	 */
	return (ffs_prepare_block_range(ap->a_vp, ap->a_offset, ap->a_len,
	    DIP(ip, size), ap->a_cred, 0, NULL, 1, NULL));
}

/*
 * The resize barrier is already held. An acquisition/allocation failure
 * leaves EOF unchanged. Once EOF is shortened, a physical error is returned
 * separately so classic inode-first truncation can still release storage.
 */
int
ffs_truncate_page_tail(struct inode *ip, off_t length, struct ucred *cred,
    int flags, int *ioerror, int *recorded)
{
	struct vnode *vp = ITOV(ip);
	struct fs *fs = ip->i_fs;
	struct uvm_pc_window win;
	struct uvm_pc_image image = { 0 };
	struct ffs_blockmap_snapshot snapshot;
	caddr_t data;
	off_t base;
	daddr_t lbn, bn;
	unsigned int class = UVM_PC_IO_CLASSES;
	int error, offset, size = 0, known, defer;

	KASSERT(length >= 0 && length < DIP(ip, size));

	*ioerror = 0;
	if (recorded != NULL)
		*recorded = 0;
	offset = blkoff(fs, length);
	if (offset == 0 && (length & PAGE_MASK) == 0) {
		UFS_SET_SIZE(ip, length);
		return (0);
	}

	/* Even a sparse nonaligned EOF must be allocated, as in classic FFS. */
	if (offset != 0) {
		error = ffs_balloc_busy_pages(ip, length - 1, 1, cred,
		    B_CLRBUF | ((flags & IO_SYNC) ? B_SYNC : 0), 0, NULL,
		    recorded);
		if (error != 0)
			return (error);
	}

	lbn = lblkno(fs, length - 1);
	base = lblktosize(fs, lbn);

	/* blksize for the proposed EOF, before changing the inode size. */
	if (offset != 0)
		size = lbn < NDADDR ? fragroundup(fs, offset) : fs->fs_bsize;
	known = fs->fs_bsize >= PAGE_SIZE && !(fs->fs_bsize & PAGE_MASK) &&
	    offset != 0;
	defer = known && !(flags & IO_SYNC) &&
	    !(vp->v_mount->mnt_flag & MNT_SYNCHRONOUS) &&
	    ((fs->fs_fsize <= PAGE_SIZE &&
	    base + size <= round_page(length)) ||
	    (vp->v_writeflags & VN_IO_WRITE_ACTIVE));
	class = ffs_pageio_class(vp);
	if (class >= UVM_PC_IO_CLASSES)
		return (EIO);
	if (known) {
		/*
		 * Nothing fallible may remain after the shortened EOF commits.
		 */
		error = VOP_BMAP(vp, lbn, NULL, &bn, NULL);
		if (error != 0 || bn == -1)
			return (error != 0 ? error : EIO);
	}
	if (!defer && offset != 0) {
		error = uvm_pc_alloc_image_get(&image, fs->fs_bsize, 1);
		if (error != 0)
			return error;
	}

	error = uvm_pc_getrange(vp, base, fs->fs_bsize, UVM_PC_WRITE, &win);
	if (error != 0)
		goto failimage;
	if (!known) {
		error = ffs_blockmap_save(vp, &win, class, &snapshot);
		if (error == 0 && offset != 0) {
			bn = snapshot.fms_blocks[(base - snapshot.fms_start) /
			    fs->fs_bsize].fmb_bn;
			if (bn == -1)
				error = EIO;
		}
		if (error != 0) {
			uvm_pc_putrange(&win, 0);
			goto failimage;
		}
	}

	data = NULL;
	ffs_page_init_begin(&win);

	/* The replacement map is reserved before the inode size is reduced. */
	ffs_clear_pagemaps(&win);
	UFS_SET_SIZE(ip, length);
	UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);

	/* Includes a partial VM page when filesystem blocks are smaller. */
	uvm_pc_window_zero(&win, length, win.uw_start + win.uw_len - length);
	if (image.ui_va != 0) {
		data = (caddr_t)image.ui_va;
		uvm_pc_window_copy(&win, base, data, size, UIO_READ);
	}
	ffs_page_init_end(&win);

	/*
	 * Maps for retained extents are installed before the old suffix is
	 * freed.
	 */
	if (known) {
		ffs_page_map_block(vp, &win, bn,
		    defer ? size : MIN(size, round_page(length) - base), class);
		/*
		 * Short-write cleanup retains the initialized allocation,
		 * including complete padding pages beyond EOF. Maps stop at
		 * the retained fragment, so no freed suffix can be written.
		 * At a fragment boundary the zeroed storage will be freed.
		 */
		if (defer) {
			ffs_dirty_initialized_pages(&win, length, base + size);
			error = 0;
		} else
			error = ffs_pageio_phys_report(ip, bn, base, data, size,
			    UIO_WRITE, recorded);
	} else {
		ffs_blockmap_install(&win, &snapshot, length);
		error = 0;
		if (offset != 0)
			error = ffs_pageio_phys_report(ip, bn, base, data,
			    size, UIO_WRITE, recorded);
	}
	if (error != 0 && offset != 0)
		ffs_dirty_initialized_pages(&win, length, base + size);

	/*
	 * Existing dirty bytes keep their charge. Deferred zero padding is
	 * also charged.
	 */
	uvm_pc_putrange(&win, 0);
	if (image.ui_va != 0)
		uvm_pc_image_put(&image);
	*ioerror = error;
	return (0);

failimage:
	if (image.ui_va != 0)
		uvm_pc_image_put(&image);
	return error;
}
