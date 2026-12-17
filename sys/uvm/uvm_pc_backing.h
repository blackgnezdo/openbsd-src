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

/* VM pages and temporary kernel views for metadata groups. */
#ifndef _UVM_UVM_PC_BACKING_H_
#define _UVM_UVM_PC_BACKING_H_

#ifdef UPC
struct bio_provider;
struct vnode;
struct rwlock;
struct uvm_pagerops;
struct vm_page;
struct uvm_pc_backing;

/*
 * A view borrows bytes, never the lifetime of their pages or KVA. The caller
 * must retain the backing object's write lock from get through put.
 *
 * [p] private to the caller while the backing object is write locked.
 */
struct uvm_pc_view {
	struct uvm_pc_backing *uv_backing;	/* [p] backing object */
	void		*uv_data;	/* [p] mapped bytes */
	size_t		uv_offset;	/* [p] offset in backing object */
	size_t		uv_size;	/* [p] length of view */
	int		uv_snapshot;	/* [p] immutable I/O image */
};

extern const struct uvm_pagerops uvm_pc_backing_pager;
#define UVM_OBJ_IS_PC_BACKING(obj) \
	((obj)->pgops == &uvm_pc_backing_pager)

/*
 * Capacity is at most MAXBSIZE bytes. Frames may be discontiguous. Account
 * for the rounded data size and descriptor even after reclaim frees clean
 * pages. Allocation and destruction also require the kernel lock. The
 * supplied lock must outlive the backing object and its pages. All calls
 * require it exclusively except valid, which also accepts a shared lock,
 * and I/O on a held group. Allocation returns wired storage without
 * waiting. Import copies an entire image. The first hold on a new
 * group initializes it to zero instead.
 */
size_t	uvm_pc_backing_charge(size_t);
struct uvm_pc_backing *uvm_pc_backing_alloc(size_t, struct rwlock *);
/*
 * Same as above and the caller may sleep for the kernel_map lock.
 * In the page daemon, reclaim workers and the syncer the pages may come
 * from the reserve.
 */
struct uvm_pc_backing *uvm_pc_backing_alloc_wait(size_t, struct rwlock *);

void	uvm_pc_backing_import(struct uvm_pc_backing *, const void *, int);

/*
 * A single hold keeps the whole mapping wired across lock drops.
 * Hold returns NULL for a partially reclaimed group. The caller must
 * serialize access to the bytes and join all users and I/O before
 * dropping the hold. Pass a nonzero flag to drop if changes still
 * need writing. A clean drop makes the pages available to reclaim.
 */
void	*uvm_pc_backing_hold(struct uvm_pc_backing *);
void	uvm_pc_backing_drop(struct uvm_pc_backing *, int);
/*
 * Transfer a held group at a device sector. Keep the device and any
 * provider referenced until return. A nonzero flag selects a write.
 * Supply the maximum transfer length in bytes aligned to the device
 * sector size. Discard or refill the image after a read error.
 */
int	uvm_pc_backing_io(struct uvm_pc_backing *, struct vnode *, daddr_t,
	    int, struct bio_provider *, size_t);

/*
 * Only missing runs in an imported clean group need filling. Zero means that
 * every requested byte was read. The callback returns with all pointers and I/O
 * resources released. The kernel lock and backing write lock span the
 * operation. An error releases only new pages and mappings and leaves the group
 * incomplete.
 */
int	uvm_pc_backing_refill(struct uvm_pc_backing *,
	    int (*)(void *, size_t, void *, size_t), void *);
int	uvm_pc_backing_valid(struct uvm_pc_backing *);
/* get returns one on success, zero for an incomplete or out-of-range view. */
int	uvm_pc_backing_get(struct uvm_pc_backing *, size_t, size_t,
	    struct uvm_pc_view *);
/* Immutable I/O capture borrows a view without recording a metadata use. */
int	uvm_pc_backing_snapshot(struct uvm_pc_backing *, size_t, size_t,
	    struct uvm_pc_view *);
void	uvm_pc_backing_put(struct uvm_pc_view *, int);
/* Caller checks a successful immutable snapshot covers the current epoch. */
void	uvm_pc_backing_clean(struct uvm_pc_backing *);
/* discard is reserved for the consumer's joined, explicit forced teardown. */
void	uvm_pc_backing_free(struct uvm_pc_backing *, int discard);
/*
 * Before reclaim detaches a page from its object, this hook removes that page
 * from the group.
 */
void	uvm_pc_backing_page_remove(struct vm_page *);
/*
 * The backing object lock protects software reference bits. Metadata access
 * does not fault.
 */
int	uvm_pc_backing_page_referenced(struct vm_page *, int clear);
#endif /* UPC */

#endif /* _UVM_UVM_PC_BACKING_H_ */
