/*
 * Harness: ffs_update() (ffs_inode.c #included) on a UFS1 or UFS2 inode
 * with IN_MODIFIED set, any waitfor, sync or MNT_ASYNC mount, and the
 * inode block read (bread) failing, coming back short (b_resid != 0
 * without an error) or fine, and a synchronous write (bwrite) failing.
 * Properties:
 *  - when ffs_update returns an error, the inode is still marked
 *    IN_MODIFIED, so that a later sync retries the update;
 *  - a buffer whose read was incomplete (b_resid != 0) never has an inode
 *    copied into it and is never written (bwrite/bdwrite): uninitialised
 *    bytes would reach the disk;
 *  - every buffer bread returns is released or consumed exactly once.
 * Model: one block of 1024 bytes holds INOPB inodes (8 UFS1 dinodes of
 * 128 bytes or 4 UFS2 dinodes of 256), inode numbers 0..15 in a group
 * of 16 inodes; the buffer is a static singleton filled with a marker
 * byte, so a copy into it shows in the bytes.  bread sets *bpp also on
 * error (vfs_bio.c does) with an arbitrary b_resid; bwrite may fail with
 * EIO; bdwrite cannot fail.  ufs_itimes has no body (times not set).
 * The dinode pointer is a union of two pointers in struct inode; CBMC 6.8
 * misreads its second member through a struct pointer (diffblue/cbmc#9447),
 * so union is defined as struct around ffs_inode.c and its inode.h.
 * Not covered: the buffer cache, B_INVAL handling inside brelse, other
 * callers' use of the return value, fs_inodefmt < FS_44INODEFMT (the uid
 * fix-up branch) and the content of the copied inode.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/mount.h>
#include <sys/proc.h>
#include <sys/buf.h>
#include <sys/vnode.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/resourcevar.h>
#include "cbmc_harness.h"

/*
 * CBMC 6.8 union-of-pointers bug, see the comment above.  Headers whose
 * unions do alias (the dinodes) are included first; only inode.h is left
 * to be affected.
 */
#include <sys/pool.h>
#include <uvm/uvm_extern.h>
#include <ufs/ufs/quota.h>
#include <ufs/ufs/dinode.h>
#define union struct
#include "ffs_inode.c"
#undef union

unsigned int nondet_uint(void);
int nondet_int(void);

#define BLK 1024
static struct buf g_buf;
static char g_data[BLK];
static int g_held, g_ulen;

int
model_bread(struct vnode *vp, daddr_t blkno, int size, struct buf **bpp)
{
	__CPROVER_assert(size == BLK, "bread: one block");
	__CPROVER_assert(!g_held, "bread: previous buffer released");
	g_held = 1;
	memset(&g_buf, 0, sizeof(g_buf));
	g_buf.b_data = g_data;
	g_buf.b_bcount = size;
	g_buf.b_bufsize = size;
	g_buf.b_resid = nondet_bool() ? 0 : 1 + nondet_uint() % BLK;
	*bpp = &g_buf;
	return (nondet_bool() ? EIO : 0);
}

void
model_brelse(struct buf *bp)
{
	__CPROVER_assert(bp == &g_buf && g_held, "brelse of the held buffer");
	g_held = 0;
}

static void
model_check_write(struct buf *bp)
{
	__CPROVER_assert(bp == &g_buf && g_held, "write of the held buffer");
	__CPROVER_assert(bp->b_resid == 0 && !ISSET(bp->b_flags, B_INVAL),
	    "incomplete inode block written back");
	g_held = 0;
}

int
model_bwrite(struct buf *bp)
{
	model_check_write(bp);
	return (nondet_bool() ? EIO : 0);
}

void
model_bdwrite(struct buf *bp)
{
	model_check_write(bp);
}

int
main(void)
{
	static struct inode ip;
	static struct ufsmount ump;
	static struct fs fs;
	static struct ufs1_dinode din1;
	static struct ufs2_dinode din2;
	static struct mount mnt;
	static struct vnode vn;
	int error, waitfor, ufs2;

	ufs2 = nondet_bool();
	fs.fs_magic = ufs2 ? FS_UFS2_MAGIC : FS_UFS1_MAGIC;
	fs.fs_inodefmt = FS_44INODEFMT;
	fs.fs_bsize = BLK;
	fs.fs_fsize = BLK;
	fs.fs_frag = 1;
	fs.fs_fsbtodb = 0;
	fs.fs_ipg = 16;
	fs.fs_fpg = 64;
	fs.fs_inopb = ufs2 ? 4 : 8;
	ump.um_fstype = ufs2 ? UM_UFS2 : UM_UFS1;
	mnt.mnt_flag = nondet_bool() ? MNT_ASYNC : 0;
	vn.v_type = VREG;
	vn.v_mount = &mnt;
	vn.v_data = &ip;
	ip.i_fs = &fs;
	ip.i_ump = &ump;
	ip.i_vnode = &vn;
	ip.i_din1 = &din1;
	ip.i_din2 = &din2;
	ip.i_number = nondet_uint() % 16;
	ip.i_flag = IN_MODIFIED;
	ip.i_effnlink = 1;
	din1.di_nlink = 1;
	din2.di_nlink = 1;
	waitfor = nondet_bool();
	memset(g_data, 0xbe, sizeof(g_data));

	error = ffs_update(&ip, waitfor);

	if (error != 0)
		__CPROVER_assert((ip.i_flag & IN_MODIFIED) != 0,
		    "failed inode update keeps IN_MODIFIED");
	__CPROVER_assert(!g_held, "no buffer left held");
	return (0);
}
