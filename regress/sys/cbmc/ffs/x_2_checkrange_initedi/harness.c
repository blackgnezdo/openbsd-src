/*
 * Harness: ffs_checkrange() accepts exactly the initialized inodes
 * (ffs_fhtovp -> NFS file handles).  On UFS2 inodes are initialized lazily:
 * cg_initediblk counts the initialized inodes of a cylinder group, so only
 * indices 0 .. cg_initediblk - 1 within the group exist on disk.
 * Properties:
 *  - return 0 only for ROOTINO <= ino < ncg * ipg;
 *  - on UFS2, return 0 only if ino - cg * ipg < cg_initediblk of the cg
 *    block read (the one of ino's group, with a good magic);
 *  - every in-range initialized inode is accepted (UFS2: bread succeeds,
 *    good magic, cg_initediblk <= ipg; UFS1: any in-range inode);
 *  - the cg buffer is released.
 * Model: bread() always sets *bpp, also on error; the block content is
 * arbitrary.  ncg 1..4, ipg 1..1024 (both symbolic).
 * Not covered: larger geometry; cg_initediblk > ipg for the acceptance
 * property only (the kernel does not validate it, and cg * ipg +
 * cg_initediblk may then wrap and reject; the rejection property is checked
 * for any value); fs_cgoffset/fs_cgmask other than 0; the real buffer cache;
 * ffs_vget()/ufs_fhtovp() after the check.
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

static int held, reads, bread_failed, magic_ok;
static u_int32_t initediblk;
static daddr_t read_blkno;

int
model_bread(struct vnode *vp, daddr_t blkno, int size, struct buf **bpp)
{
	struct buf *b;
	struct cg *cgp;

	__CPROVER_assert(size >= (int)sizeof(struct ocg) && size <= MAXBSIZE,
	    "bread called with a valid size");
	b = malloc(sizeof(*b), M_TEMP, M_WAITOK | M_ZERO);
	b->b_data = malloc(size, M_TEMP, M_WAITOK);	/* arbitrary content */
	cgp = (struct cg *)b->b_data;
	magic_ok = cg_chkmagic(cgp);
	initediblk = cgp->cg_initediblk;
	read_blkno = blkno;
	reads++;
	held++;
	*bpp = b;
	bread_failed = nondet_bool();
	return (bread_failed ? EIO : 0);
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
	uint32_t ino, cg, idx;
	int error, inrange, ufs2;

	ufs2 = nondet_bool();
	fs.fs_magic = ufs2 ? FS_UFS2_MAGIC : FS_UFS1_MAGIC;
	fs.fs_ncg = 1 + nondet_uint() % 4;
	fs.fs_ipg = 1 + nondet_uint() % 1024;
	fs.fs_cgsize = sizeof(struct ocg) > sizeof(struct cg) ?
	    sizeof(struct ocg) : sizeof(struct cg);
	fs.fs_fpg = nondet_uint() % 1024;
	fs.fs_cblkno = nondet_uint() % 64;
	fs.fs_fsbtodb = nondet_uint() % 4;
	ump.um_fs = &fs;
	ump.um_devvp = &devvp;
	mnt.mnt_data = &ump;

	ino = nondet_uint();
	error = ffs_checkrange(&mnt, ino);

	__CPROVER_assert(held == 0, "cylinder group buffer released");
	inrange = ino >= ROOTINO &&
	    ino < (uint32_t)fs.fs_ncg * (uint32_t)fs.fs_ipg;
	cg = ino / (uint32_t)fs.fs_ipg;
	idx = ino % (uint32_t)fs.fs_ipg;

	if (error == 0) {
		__CPROVER_assert(inrange, "accepted inode is in range");
		if (ufs2) {
			__CPROVER_assert(reads == 1 && !bread_failed &&
			    magic_ok, "accepted only after a good cg read");
			__CPROVER_assert(read_blkno ==
			    fsbtodb(&fs, cgtod(&fs, cg)),
			    "cg of the inode was read");
			__CPROVER_assert(idx < initediblk,
			    "accepted inode is initialized");
		}
	}
	if (inrange && !ufs2)
		__CPROVER_assert(error == 0, "UFS1 in-range inode accepted");
	if (inrange && ufs2 && !bread_failed && magic_ok &&
	    initediblk <= (u_int32_t)fs.fs_ipg && idx < initediblk)
		__CPROVER_assert(error == 0,
		    "UFS2 initialized inode accepted");
	return (0);
}
