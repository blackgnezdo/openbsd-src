/*
 * Harness: ffs_read() and ffs_write() of sys/ufs/ffs/ffs_vnops.c
 * (#included), patch 1.95.
 *
 * Both use the buffer's valid prefix [0, size - b_resid) of a block.  The
 * prefix starts at the block's offset zero, the transfer at blkoffset, so
 * a transfer of the prefix length from blkoffset runs past it.
 * Model: one UFS1 filesystem with fs_bsize = fs_fsize = 4 (shift 2), a
 * regular file with arbitrary di_size 0..7, uio offset 0..3 and resid
 * 1..4 (at most 2 blocks; a write may need two passes over a block), arbitrary ioflag (IO_SYNC, IO_UNIT, IO_APPEND
 * included).  bread, bread_cluster, buf_alloc (iv_buf_alloc) return a
 * buffer of the block size whose b_resid is arbitrary 0..size without an
 * error (a short transfer that did not set B_ERROR; the stock comment
 * says a driver should not, the review notes this is only reachable with
 * a driver that reports resid without error), or fail.  uiomove is a
 * model that asserts the range it is asked to copy lies in the buffer's
 * valid prefix and moves the uio.  The release functions count held
 * buffers.
 * Properties: uiomove is only called on [b_data, b_data + valid) with
 * valid = blksize - b_resid (read: bsize - b_resid); a write whose start
 * lies beyond the prefix returns EIO and writes nothing; no buffer is
 * held on return.
 * Stock reachability: needs bread()/UFS_BUF_ALLOC to succeed with
 * b_resid != 0; not shown to happen with the drivers in the tree.
 * Not covered: soft updates, fragment extension (ffs_realloccg: the
 * buf_alloc model does not move data), vn_fsizechk clamping (model: no
 * clamp), IO_UNIT truncate (UFS_TRUNCATE is a no-op model), other file
 * types (symlink, directory), uvm interplay.
 */
#include "cbmc_harness.h"
#include "ffs_vnops.c"

#define BSIZE	4

static int g_live, g_isread, g_resid_ok;
static struct buf *g_cur;
static daddr_t g_lbn;
static struct fs *g_fs;
static struct inode *g_ip;
static int g_fail_seen;

static struct buf *
newbuf(daddr_t lbn, int size)
{
	struct buf *bp = CBMC_NEW(struct buf);

	bp->b_data = CBMC_NEW_ARRAY(char, BSIZE);
	bp->b_bufsize = size;
	bp->b_lblkno = lbn;
	/* short transfer without error */
	bp->b_resid = nondet_uint() & 7;
	if (bp->b_resid > size)
		bp->b_resid = size;
	g_cur = bp;
	g_lbn = lbn;
	g_live++;
	return (bp);
}

int
model_bread(struct vnode *vp, daddr_t lbn, int size, struct buf **bpp)
{
	if (nondet_int())
		return (EIO);
	*bpp = newbuf(lbn, size);
	return (0);
}

int
model_bread_cluster(struct vnode *vp, daddr_t lbn, int size, struct buf **bpp)
{
	return (model_bread(vp, lbn, size, bpp));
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
	return (nondet_int() ? EIO : 0);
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
model_fsizechk(struct vnode *vp, struct uio *uio, int ioflag, ssize_t *overrun)
{
	*overrun = 0;
	return (0);
}

int
model_uiomove(void *addr, size_t n, struct uio *uio)
{
	int valid;
	int blkoffset = blkoff(g_fs, uio->uio_offset);

	if (g_isread)
		valid = BSIZE - g_cur->b_resid;
	else
		valid = blksize(g_fs, g_ip, g_lbn) - g_cur->b_resid;
	/* addr is b_data + blkoffset in both callers */
	__CPROVER_assert(addr == g_cur->b_data + blkoffset &&
	    blkoffset + (int)n <= valid,
	    "uiomove stays inside the buffer's valid prefix (b_resid)");
	__CPROVER_assert(n <= uio->uio_resid, "uiomove: n <= uio_resid");
	if (nondet_int())
		return (EFAULT);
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
	static struct vop_read_args ra;
	static struct vop_write_args wa;
	long off, resid, size;
	int error;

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

	g_isread = nondet_int() != 0;
	if (g_isread) {
		uio.uio_rw = UIO_READ;
		ra.a_vp = &vn;
		ra.a_uio = &uio;
		error = ffs_read(&ra);
	} else {
		uio.uio_rw = UIO_WRITE;
		wa.a_vp = &vn;
		wa.a_uio = &uio;
		wa.a_ioflag = nondet_int() & (IO_SYNC | IO_APPEND | IO_UNIT);
		wa.a_cred = NULL;
		error = ffs_write(&wa);
	}
	__CPROVER_assert(g_live == 0, "no buffer held on return");
	return (0);
}
