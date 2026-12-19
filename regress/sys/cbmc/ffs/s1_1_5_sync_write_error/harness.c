/*
 * Harness: ffs_write() of sys/ufs/ffs/ffs_vnops.c (#included), patch 1.05.
 *
 * Properties, for a write on an FFS vnode (UFS1, regular file):
 *  - with IO_SYNC, a failed bwrite() of a block whose uiomove() succeeded
 *    is returned by ffs_write (the stock code dropped it: silent loss of
 *    data the caller was told had been written);
 *  - an earlier uiomove() error is kept (EFAULT is not replaced by the
 *    bwrite status);
 *  - after a successful copy of a non-empty piece the inode carries
 *    IN_CHANGE|IN_UPDATE (the flag is now set before the loop can stop);
 *  - no buffer is held on return.
 * Model: fs_bsize = fs_fsize = 4, di_size 0..7, uio offset 0..3, resid 1..4
 * (up to two blocks), ioflag any of IO_SYNC/IO_APPEND/IO_UNIT/IO_NOCACHE;
 * UFS_BUF_ALLOC gives a buffer or fails, b_resid is 0; uiomove copies
 * or fails with EFAULT; bwrite fails with EIO or succeeds, bawrite and
 * bdwrite consume the buffer; vn_fsizechk no clamp; UFS_TRUNCATE and
 * UFS_UPDATE succeed.
 * Not covered: the device and the buffer cache (the write status is an
 * arbitrary value), soft updates, vn_fsizechk clamping, other file
 * types, the effect of IO_UNIT truncation on file contents.
 */
#include "cbmc_harness.h"
#include "ffs_vnops.c"

#define BSIZE	4

static int g_live, g_wfail, g_uiofail, g_copied;
static struct buf *g_cur;
static struct fs *g_fs;
static struct inode *g_ip;

static struct buf *
newbuf(daddr_t lbn, int size)
{
	struct buf *bp = CBMC_NEW(struct buf);

	bp->b_data = CBMC_NEW_ARRAY(char, BSIZE);
	bp->b_bufsize = size;
	bp->b_lblkno = lbn;
	g_cur = bp;
	g_live++;
	return (bp);
}

void
model_brelse(struct buf *bp)
{
	__CPROVER_assert(g_live > 0, "brelse of a held buffer");
	g_live--;
}

int
model_bwrite(struct buf *bp)
{
	g_live--;
	if (nondet_int()) {
		/* the data of this block did not reach the device */
		if (!g_uiofail)
			g_wfail = 1;
		return (EIO);
	}
	return (0);
}

void
model_bawrite(struct buf *bp)
{
	g_live--;
}

void
model_bdwrite(struct buf *bp)
{
	g_live--;
}

int
model_bread(struct vnode *vp, daddr_t lbn, int size, struct buf **bpp)
{
	return (EIO);
}

int
model_bread_cluster(struct vnode *vp, daddr_t lbn, int size, struct buf **bpp)
{
	return (EIO);
}

int
model_fsizechk(struct vnode *vp, struct uio *uio, int ioflag, ssize_t *overrun)
{
	*overrun = 0;
	return (0);
}

int
model_uiomove(void *addr, size_t n, struct uio *uio)
{
	__CPROVER_assert(n <= uio->uio_resid, "uiomove: n <= uio_resid");
	if (nondet_int()) {
		g_uiofail = 1;
		return (EFAULT);
	}
	if (n > 0)
		g_copied = 1;
	uio->uio_resid -= n;
	uio->uio_offset += n;
	return (0);
}

static int
model_buf_alloc(struct inode *ip, off_t off, int size, struct ucred *cred,
    int flags, struct buf **bpp)
{
	if (nondet_int())
		return (EIO);
	*bpp = newbuf(lblkno(ip->i_fs, off), BSIZE);
	return (0);
}

static int
model_truncate(struct inode *ip, off_t off, int flags, struct ucred *cred)
{
	return (0);
}

static int
model_update(struct inode *ip, int waitfor)
{
	return (0);
}

int
main(void)
{
	static struct vnode vn;
	static struct inode ino;
	static struct ufs1_dinode din;
	static struct ufsmount ump;
	static struct fs fs;
	static struct mount mnt;
	static struct inode_vtbl vtbl;
	static struct uio uio;
	static struct iovec iov;
	static struct vop_write_args wa;
	long off, resid;
	int error, ioflag;

	fs.fs_bsize = BSIZE;
	fs.fs_bshift = 2;
	fs.fs_bmask = ~3;
	fs.fs_qbmask = 3;
	fs.fs_fsize = BSIZE;
	fs.fs_fshift = 2;
	fs.fs_fmask = ~3;
	fs.fs_qfmask = 3;
	fs.fs_frag = 1;
	fs.fs_maxfilesize = 1000;
	vtbl.iv_buf_alloc = model_buf_alloc;
	vtbl.iv_truncate = model_truncate;
	vtbl.iv_update = model_update;
	ump.um_fstype = UM_UFS1;
	ino.i_ump = &ump;
	ino.i_fs = &fs;
	ino.i_din1 = &din;
	ino.i_vtbl = &vtbl;
	ino.i_vnode = &vn;
	din.di_size = nondet_uint() & 7;
	mnt.mnt_flag = nondet_int();
	vn.v_mount = &mnt;
	vn.v_data = &ino;
	vn.v_type = VREG;
	g_fs = &fs;
	g_ip = &ino;

	off = nondet_uint() & 3;
	resid = (nondet_uint() & 3) + 1;
	uio.uio_offset = off;
	uio.uio_resid = resid;
	uio.uio_iov = &iov;
	uio.uio_iovcnt = 1;
	uio.uio_segflg = UIO_SYSSPACE;
	uio.uio_rw = UIO_WRITE;
	wa.a_vp = &vn;
	wa.a_uio = &uio;
	ioflag = nondet_int() & (IO_SYNC | IO_APPEND | IO_UNIT | IO_NOCACHE);
	wa.a_ioflag = ioflag;
	wa.a_cred = NULL;

	error = ffs_write(&wa);

	if (g_wfail)
		__CPROVER_assert(error != 0,
		    "a failed synchronous data write is returned");
	if (g_uiofail)
		__CPROVER_assert(error == EFAULT,
		    "an earlier copy error is kept");
	if (g_copied)
		__CPROVER_assert((ino.i_flag & (IN_CHANGE | IN_UPDATE)) ==
		    (IN_CHANGE | IN_UPDATE),
		    "inode marked changed after a copy");
	__CPROVER_assert(g_live == 0, "no buffer held on return");
	return (0);
}
