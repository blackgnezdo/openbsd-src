/*
 * ffsmodel.h: what the uncache_range_stale, _selfwrite and _pagein targets
 * put around the real ffs_write() (ufs/ffs/ffs_vnops.c, an included file,
 * so CBMC_OVERRIDE_DIR replaces it by the patched one).  Include after
 * ffs_vnops.c, uvm_vnode.c, uvmsched.h and model.h.
 *
 * The file system is one UFS1 file of 2 pages (fs_bsize 8192 = 2 pages,
 * one block, size 8192) with the uvn of model.h (struct uvm_vnode, NPG
 * pages).  ffs_write is entered as vn_write enters it: the vnode locked
 * (the harness sets the inode's rrwlock owner for P3), ioflag IO_UNIT
 * (kern/vfs_vnops.c:396), no credentials (so the setuid clearing, which
 * needs vnoperm, is skipped), uio_rw UIO_WRITE.
 *
 * Models: vn_fsizechk (no limit hit, no overrun), the inode's iv_buf_alloc
 * (one buffer on one static 8192 byte array, b_resid 0, the block exists:
 * no extension of the file, so uvm_vnp_setsize is not reached),
 * iv_truncate (a no-op: back to the unchanged size) and iv_update (a call
 * is an assertion failure: no IO_SYNC), bwrite, bawrite and bdwrite (the buffer
 * has the new data), uiomove (below).
 *
 * uiomove is the model of copying the user's bytes into the buffer.  It
 * calls uiomove_hook(lo, n), which each target defines, with the byte range
 * of the file the copy writes; the hook returns 0, or an errno for a copy
 * that fails (the source of the copy cannot be read).  On success the model
 * does what uiomove does to the uio (kern/kern_subr.c:156-160) and sets
 * wr_lo/wr_hi; on failure it returns the error with the uio unchanged (as
 * the real uiomove does when copyin fails on its first segment).  The
 * partial copy of a copyin that fails after some bytes is not modelled.
 *
 * Ghost state of the buffer cache: buf_new[i] is set when bwrite/bawrite/
 * bdwrite release a buffer into which the written bytes were copied
 * (wr_lo..wr_hi); buf_zeroed is set when the buffer's bytes in the written
 * range were zeroed by ffs_write's own memset on a failed copy (the model
 * of memset is a call-site check on bdata: see check below).
 */
/* the headers are those ffs_vnops.c includes (inode.h has no include guard) */

static struct vnode fvp;
static struct inode fip;
static struct ufsmount fump;
static struct fs ffs_fs;
static struct ufs1_dinode fdin;
static struct inode_vtbl fvtbl;
static struct buf fbuf;
static char fbdata[8192];
static struct uio fuio;
static struct iovec fiov;
static struct vop_write_args fap;
static struct mount fmnt;

static off_t wr_lo, wr_hi;	/* what uiomove copied into the buffer */
static int buf_released;	/* bwrite/bawrite/bdwrite called */
static int uiomove_calls;

static int uiomove_hook(off_t lo, size_t n);

int
vn_fsizechk(struct vnode *vp, struct uio *uio, int ioflag, ssize_t *overrun)
{
	*overrun = 0;
	return 0;
}

static int
model_buf_alloc(struct inode *ip, off_t off, int size, struct ucred *cred,
    int flags, struct buf **bpp)
{
	__CPROVER_assert(off >= 0 && off + size <= 8192,
	    "harness: the block exists (no extension)");
	fbuf.b_data = fbdata;
	fbuf.b_resid = 0;
	*bpp = &fbuf;
	return 0;
}

static int
model_truncate(struct inode *ip, off_t off, int flags, struct ucred *cred)
{
	/*
	 * ffs_write's error path (IO_UNIT): truncate back to the size the
	 * write started with.  The file did not grow here, so nothing changes.
	 */
	__CPROVER_assert(off == 2 * PAGE_SIZE && fdin.di_size == off,
	    "harness: UFS_TRUNCATE back to the unchanged size");
	return 0;
}

static int
model_update(struct inode *ip, int sync)
{
	__CPROVER_assert(0, "harness: UFS_UPDATE not modelled");
	return 0;
}

static void
buf_release(struct buf *bp)
{
	int i;

	__CPROVER_assert(bp == &fbuf, "harness: the buffer is the one allocated");
	buf_released++;
	for (i = 0; i < NPG; i++)
		if (wr_hi > wr_lo && (voff_t)i * PAGE_SIZE < wr_hi &&
		    ((voff_t)i + 1) * PAGE_SIZE > wr_lo)
			blk_new[i] = 1;
}

void
bdwrite(struct buf *bp)
{
	buf_release(bp);
}

void
bawrite(struct buf *bp)
{
	buf_release(bp);
}

int
bwrite(struct buf *bp)
{
	buf_release(bp);
	return 0;
}

int
uiomove(void *cp, size_t n, struct uio *uio)
{
	int error;

	uiomove_calls++;
	__CPROVER_assert(uio->uio_rw == UIO_WRITE &&
	    uio->uio_segflg == UIO_USERSPACE, "harness: user write");
	__CPROVER_assert((char *)cp >= fbdata &&
	    (char *)cp + n <= fbdata + sizeof(fbdata),
	    "uiomove: destination inside the buffer");
	if (n > uio->uio_resid)
		n = uio->uio_resid;
	error = uiomove_hook(uio->uio_offset, n);
	if (error)
		return error;
	wr_lo = uio->uio_offset;
	wr_hi = uio->uio_offset + n;
	uio->uio_iov->iov_base = (caddr_t)uio->uio_iov->iov_base + n;
	uio->uio_iov->iov_len -= n;
	uio->uio_resid -= n;
	uio->uio_offset += n;
	return 0;
}

/* the state ffs_write is entered with; off0/n: the bytes the user writes */
static off_t off0;
static size_t n0;

static void
ffs_setup(off_t off, size_t n)
{
	/* the structures are static: zero at the start of the run */
	ffs_fs.fs_bsize = 8192;
	ffs_fs.fs_bshift = 13;
	ffs_fs.fs_bmask = ~8191;
	ffs_fs.fs_qbmask = 8191;
	ffs_fs.fs_fsize = 1024;
	ffs_fs.fs_fshift = 10;
	ffs_fs.fs_fmask = ~1023;
	ffs_fs.fs_qfmask = 1023;
	ffs_fs.fs_maxfilesize = 1ULL << 40;
	fump.um_fstype = UM_UFS1;
	fump.um_fs = &ffs_fs;
	fdin.di_size = 2 * PAGE_SIZE;
	fvtbl.iv_buf_alloc = model_buf_alloc;
	fvtbl.iv_truncate = model_truncate;
	fvtbl.iv_update = model_update;
	fip.i_vtbl = &fvtbl;
	fip.i_ump = &fump;
	fip.i_fs = &ffs_fs;
	fip.i_din1 = &fdin;
	fip.i_vnode = &fvp;
	fvp.v_type = VREG;
	fvp.v_tag = VT_UFS;	/* scratch: real ffs vnode, so uvm_vnp_uncache can take its fast path */
	fvp.v_data = &fip;
	fvp.v_mount = &fmnt;
	off0 = off;
	n0 = n;
	fiov.iov_base = (void *)0x10000;	/* a user address: never dereferenced */
	fiov.iov_len = n;
	fuio.uio_iov = &fiov;
	fuio.uio_iovcnt = 1;
	fuio.uio_offset = off;
	fuio.uio_resid = n;
	fuio.uio_segflg = UIO_USERSPACE;
	fuio.uio_rw = UIO_WRITE;
	fap.a_vp = &fvp;
	fap.a_uio = &fuio;
	fap.a_ioflag = IO_UNIT;
	fap.a_cred = NULL;
	wr_lo = wr_hi = 0;
	buf_released = 0;
	uiomove_calls = 0;
}
