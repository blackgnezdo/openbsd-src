/*
 * Harness: ffs_checkrange() (ffs_fhtovp -> NFS file handles) on a UFS2
 * filesystem with arbitrary inode number, cg block content, and bread()
 * that may fail.
 * Properties: the cylinder group buffer is released exactly once on every
 * path (no leak after a failed bread, no double release), and cg_magic /
 * cg_initediblk are read only while it is held (brelse frees the buffer, so
 * a read after release is a bad dereference).
 * Model: bread() always sets *bpp, also on error (as the kernel's bread
 * does; the caller must brelse it).  fs geometry: 2 groups of 32 inodes,
 * fs_cgsize >= sizeof(struct ocg) (cg_chkmagic reads the old layout too).  Not modelled: the real buffer cache,
 * recycling of a released buffer by another thread.
 */
/* Same headers as ffs_vfsops.c, so that struct types match at link time. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/kernel.h>
#include <sys/vnode.h>
#include <sys/socket.h>
#include <sys/mount.h>
#include <sys/buf.h>
#include <sys/mbuf.h>
#include <sys/fcntl.h>
#include <sys/ioctl.h>
#include <sys/errno.h>
#include <sys/malloc.h>
#include <sys/sysctl.h>
#include <sys/pool.h>
#include <sys/dkio.h>
#include <sys/disk.h>
#include <sys/specdev.h>
#include <ufs/ufs/quota.h>
#include <ufs/ufs/ufsmount.h>
#include <ufs/ufs/inode.h>
#include <ufs/ufs/dir.h>
#include <ufs/ufs/ufs_extern.h>
#include <ufs/ufs/dirhash.h>
#include <ufs/ffs/fs.h>
#include <ufs/ffs/ffs_extern.h>
#include <uvm/uvm_extern.h>

_Bool nondet_bool(void);
unsigned int nondet_uint(void);

static int held;

int
model_bread(struct vnode *vp, daddr_t blkno, int size, struct buf **bpp)
{
	struct buf *b;

	__CPROVER_assert(size >= (int)sizeof(struct ocg) && size <= MAXBSIZE,
	    "bread called with a valid size");
	b = malloc(sizeof(*b), M_TEMP, M_WAITOK | M_ZERO);
	b->b_data = malloc(size, M_TEMP, M_WAITOK);	/* arbitrary content */
	held++;
	*bpp = b;
	return (nondet_bool() ? EIO : 0);
}

void
model_brelse(struct buf *bp)
{
	__CPROVER_assert(held == 1, "brelse of a held buffer, once");
	held--;
	free(bp->b_data, M_TEMP, 0);
	free(bp, M_TEMP, sizeof(*bp));
}

int ffs_checkrange(struct mount *, uint32_t);

int
main(void)
{
	static struct mount mnt;
	static struct ufsmount ump;
	static struct fs fs;
	static struct vnode devvp;
	int error;

	fs.fs_magic = nondet_bool() ? FS_UFS2_MAGIC : FS_UFS1_MAGIC;
	fs.fs_ncg = 2;
	fs.fs_ipg = 32;
	fs.fs_cgsize = sizeof(struct ocg) > sizeof(struct cg) ?
	    sizeof(struct ocg) : sizeof(struct cg);
	fs.fs_fpg = nondet_uint() % 1024;
	fs.fs_cblkno = nondet_uint() % 64;
	fs.fs_fsbtodb = nondet_uint() % 4;
	ump.um_fs = &fs;
	ump.um_devvp = &devvp;
	mnt.mnt_data = &ump;

	error = ffs_checkrange(&mnt, nondet_uint());
	__CPROVER_assert(held == 0, "cylinder group buffer released");
	return (error == 12345);
}
