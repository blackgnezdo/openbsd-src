/*
 * Harness: ffs_mountfs() on a writable mount whose superblock is a valid
 * one built here (the geometry findings of ffs/mountfs are not the subject;
 * fields ffs_mountfs and ffs_sbwrite use are set to consistent constants:
 * 1024 byte frags, 8 KB blocks, one cylinder group, one summary block).
 * Property: if ffs_mountfs returns 0 for a read-write mount, the dirty
 * superblock (fs_clean == 0) has been written through to the device
 * (committed: not left as a delayed write, which is what bwrite() makes of
 * a plain synchronous write on an MNT_ASYNC mount, and the write returned
 * success); and a failed mount releases everything it allocated
 * (__CPROVER_memory_leak == NULL: fs_csp, fs_contigdirs, ump).
 * Model: bread returns the built superblock for SBSIZE reads (UFS1 or
 * UFS2 magic, clean flag, postblformat arbitrary; other fields zero) and
 * zero bytes for the summary, may fail; getblk gives a buffer of the size asked; bwrite
 * follows vfs_bio.c: a write on an MNT_ASYNC mount without B_NOCACHE becomes
 * a delayed write and returns 0, otherwise it reaches the device and may
 * fail with EIO or EROFS; bawrite reaches the device, status unknown;
 * bdwrite is delayed.  Buffers are static singletons.
 * Not covered: the contents of the device other than the superblock and
 * summary, the real buffer cache and strategy, vfs_mountedon/VOP_OPEN
 * failures beyond arbitrary return values.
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
#include "cbmc_harness.h"


_Bool nondet_bool(void);
int nondet_int(void);

struct vnode *rootvp;

static daddr_t g_sb_blkno = -1;
static int g_dirty_on_disk;
static struct vnode devvp;
static struct mount g_mnt;

/*
 * Buffers are static singletons (heap buffers behind many pointers ran the
 * solver out of memory): ffs_mountfs holds at most one buffer from bread at
 * a time (it releases the previous superblock candidate before the next
 * bread, and the summary buffer before the next) and ffs_sbwrite one from
 * getblk, consumed by the write.  g_rheld/g_wheld assert that.
 */
static struct fs rd_fs;			/* superblock candidate, SBSIZE read */
static char rd_sum[1024];		/* summary block read */
static struct buf rd_buf, wr_buf;
static char wr_data[2048];
static int g_rheld, g_wheld;

int
model_bread(struct vnode *vp, daddr_t blkno, int size, struct buf **bpp)
{
	struct buf *b = &rd_buf;
	struct fs *f;

	__CPROVER_assert(size > 0 && size <= MAXBSIZE,
	    "bread called with a valid size");
	__CPROVER_assert(!g_rheld, "bread: previous buffer released");
	g_rheld = 1;
	memset(b, 0, sizeof(*b));
	if (size == SBSIZE) {
		/*
		 * ffs_mountfs reads only fs_sbsize == sizeof(struct fs)
		 * bytes of it.  Contents: zero plus the fields set below.
		 */
		f = &rd_fs;
		memset(f, 0, sizeof(*f));
		b->b_data = (caddr_t)f;
		g_sb_blkno = blkno;
		f->fs_magic = nondet_bool() ? FS_UFS2_MAGIC : FS_UFS1_MAGIC;
		f->fs_bsize = 8192;
		f->fs_sbsize = sizeof(struct fs);
		f->fs_fsize = 1024;
		f->fs_frag = 8;
		f->fs_fshift = 10;
		f->fs_bshift = 13;
		f->fs_fsbtodb = 1;
		f->fs_inodefmt = FS_44INODEFMT;
		f->fs_maxsymlinklen = 60;
		f->fs_postblformat = nondet_bool() ? FS_42POSTBLFMT :
		    FS_DYNAMICPOSTBLFMT;
		f->fs_cssize = 1024;
		f->fs_ncg = 1;
		f->fs_contigsumsize = nondet_bool() ? 0 : 4;
		f->fs_clean = nondet_bool();
		f->fs_sblockloc = blkno * DEV_BSIZE;
		f->fs_ffs1_csaddr = 100;
		f->fs_csaddr = 100;
		f->fs_nindir = 2048;
	} else {
		__CPROVER_assert(size <= (int)sizeof(rd_sum),
		    "bread: summary block size");
		b->b_data = rd_sum;
	}
	b->b_vp = vp;
	b->b_blkno = blkno;
	*bpp = b;		/* set on error too; the caller releases it */
	return (nondet_bool() ? EIO : 0);
}

void
model_brelse(struct buf *bp)
{
	__CPROVER_assert(bp == &rd_buf && g_rheld, "brelse of the held buffer");
	g_rheld = 0;
}

struct buf *
model_getblk(struct vnode *vp, daddr_t blkno, int size, int slpflag,
    uint64_t slptimeo)
{
	struct buf *b = &wr_buf;

	/* the superblock (sizeof(struct fs) bytes) or a summary block (1024) */
	__CPROVER_assert(size > 0 && size <= (int)sizeof(wr_data) &&
	    sizeof(struct fs) <= sizeof(wr_data), "getblk called with a valid size");
	__CPROVER_assert(!g_wheld, "getblk: previous write buffer consumed");
	g_wheld = 1;
	memset(b, 0, sizeof(*b));
	b->b_data = wr_data;
	b->b_vp = vp;
	b->b_blkno = blkno;
	b->b_bcount = size;
	return (b);
}

/* the write reaches the device; a superblock with the dirty marker counts */
static void
model_commit(struct buf *bp)
{
	if (bp->b_blkno == g_sb_blkno &&
	    ((struct fs *)bp->b_data)->fs_clean == 0)
		g_dirty_on_disk = 1;
}

int
model_bwrite(struct buf *bp)
{
	struct mount *mp;
	int error = 0;

	g_wheld = 0;
	/*
	 * vfs_bio.c: mp = bp->b_vp->v_specmountpoint for a VBLK vnode.
	 * ffs_mountfs sets devvp->v_specmountpoint = mp before it writes;
	 * CBMC reads the vnode's v_un union as a whole, so the model
	 * names the one mount directly.
	 */
	mp = &g_mnt;
	if (!ISSET(bp->b_flags, B_ASYNC) && mp != NULL &&
	    ISSET(mp->mnt_flag, MNT_ASYNC) &&
	    !ISSET(bp->b_flags, B_NOCACHE)) {
		/* bdwrite(bp); return (0); */
	} else if (nondet_bool()) {
		error = nondet_bool() ? EIO : EROFS;
	} else {
		model_commit(bp);
	}
	return (error);
}

void
model_bawrite(struct buf *bp)
{
	g_wheld = 0;
	if (nondet_bool())
		model_commit(bp);
}

void
model_bdwrite(struct buf *bp)
{
	g_wheld = 0;
}

/*
 * malloc(9) of ffs_mountfs: typed objects for the three kinds it allocates
 * (ump, the superblock copy, the summary array / contigdirs, at most 1024 +
 * 4 bytes; its size is a harness constant), M_WAITOK never fails.
 */
void *
model_kmalloc(size_t size, int type, int flags)
{
	if (size == sizeof(struct ufsmount))
		return (CBMC_NEW(struct ufsmount));
	if (size == sizeof(struct fs))
		return (CBMC_NEW(struct fs));
	if (size == 1024 + 4)
		return (CBMC_NEW_ARRAY(char, 1024 + 4));
	if (size == 1024)
		return (CBMC_NEW_ARRAY(char, 1024));
	__CPROVER_assert(size == 1, "kmalloc: a size ffs_mountfs asks for");
	return (CBMC_NEW_ARRAY(char, 1));
}

/*
 * memcpy: CBMC's model of a copy of the 1376 byte superblock loses the
 * field values (the geometry, which sets the loop bounds, became
 * symbolic and the solver ran out of memory).  A struct assignment keeps
 * them.  Other copies (summary blocks, 1024 bytes of zero) are checked
 * for both regions being valid, contents are not copied (only the
 * summary array of zero bytes goes through them).
 */
void *
model_memcpy(void *dst, const void *src, size_t n)
{
	if (n == sizeof(struct fs)) {
		__CPROVER_assert(__CPROVER_w_ok(dst, n) &&
		    __CPROVER_r_ok(src, n), "memcpy: both regions valid");
		*(struct fs *)dst = *(const struct fs *)src;
		return (dst);
	}
	/* summary blocks: contents are not used; check both regions only */
	__CPROVER_assert(__CPROVER_w_ok(dst, n) && __CPROVER_r_ok(src, n),
	    "memcpy: both regions valid");
	return (dst);
}

int ffs_mountfs(struct vnode *, struct mount *, struct proc *);

int
main(void)
{
	static struct vfsconf vfc;
	static struct specinfo si;
	int error, rw;

	g_mnt.mnt_vfc = &vfc;
	g_mnt.mnt_flag = nondet_int();	/* MNT_RDONLY, MNT_ASYNC, MNT_FORCE */
	devvp.v_specinfo = &si;
	devvp.v_type = VBLK;
	rw = (g_mnt.mnt_flag & MNT_RDONLY) == 0;

	error = ffs_mountfs(&devvp, &g_mnt, NULL);

	if (error == 0 && rw)
		__CPROVER_assert(g_dirty_on_disk,
		    "writable mount succeeded: dirty marker is on the device");
	__CPROVER_assert(!g_rheld && !g_wheld, "no buffer left held");
	if (error != 0)
		__CPROVER_assert(__CPROVER_memory_leak == NULL,
		    "failed mount releases its allocations");
	return (0);
}
