/*
 * Harness: ffs_mount() of ffs_vfsops.c for a read-write to read-only update
 * (MNT_UPDATE | MNT_RDONLY, no device name), patch 1.207.
 * Properties: bidirectional check for a writable -> read-only update.
 * If VFS_SYNC(MNT_WAIT) fails, the update fails with that error and
 * nothing else happened: the filesystem stays writable (fs_ronly == 0,
 * fs_clean == 0, fs_fmod unchanged, contigdirs kept), ffs_flushfiles
 * was not run (open files are not closed), and no superblock is written.
 * If ffs_flushfiles fails, the update fails with EBUSY and the filesystem
 * stays writable with no superblock written.
 * If ffs_sbupdate fails on a write, the update returns the write error
 * and keeps the mount read-only (MNT_KEEPRDONLY set, fs_contigdirs freed).
 * If sync, flushfiles, and sbupdate all succeed, error == 0, fs_ronly == 1,
 * fs_fmod == 0, fs_contigdirs == NULL (freed without leak), fs_clean
 * equals (fs_flags & FS_UNCLEAN) == 0, and (unless MNT_ASYNC delayed the
 * write) the updated superblock was written to disk.
 * Model: a writable UFS1/UFS2 filesystem (not clean, 8 KB blocks, 1 KB
 * frags, one cg), mnt_flag = MNT_UPDATE | MNT_RDONLY plus arbitrary
 * MNT_ASYNC, MNT_FORCE; VFS_SYNC is a model that fails with EIO or
 * succeeds; ffs_flushfiles is a model that records it ran and fails with
 * EBUSY or succeeds; getblk/bwrite/bawrite/bdwrite as in
 * s1_1_12_ro_to_rw_marker.
 * Not covered: what the sync itself writes, MNT_RELOAD, the device name
 * path, data in the buffer cache, non-zero MNT_ASYNC commit ordering
 * (delayed writes are not committed in model_bwrite), multi-cg contigdirs
 * (fs_ncg == 1).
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

#define SB_BLKNO	16	/* fs_sblockloc 8192 >> (fs_fshift 10 - fs_fsbtodb 1) */

static struct vnode devvp;
static struct mount g_mnt;
static struct fs g_fs;
static struct ufsmount g_ump;
static struct buf wr_buf;
static struct fs wr_fs;		/* typed: the superblock image is read back as a struct */
static char g_cs[1024];
static int g_wheld;
static int g_sb_on_disk, g_sb_clean, g_sb_ronly;	/* committed image */
static struct proc g_proc;
static int g_wfail, g_flushed, g_flushfail, g_syncfail;

struct buf *
model_getblk(struct vnode *vp, daddr_t blkno, int size, int slpflag,
    uint64_t slptimeo)
{
	struct buf *b = &wr_buf;

	__CPROVER_assert(size > 0 && size <= (int)sizeof(wr_fs), "getblk called with a valid size");
	__CPROVER_assert(!g_wheld, "getblk: previous write buffer consumed");
	g_wheld = 1;
	memset(b, 0, sizeof(*b));
	b->b_data = (caddr_t)&wr_fs;
	b->b_vp = vp;
	b->b_blkno = blkno;
	b->b_bcount = size;
	return (b);
}

/* the write reaches the device; remember the superblock image */
static void
model_commit(struct buf *bp)
{
	if (bp->b_blkno == SB_BLKNO) {
		g_sb_on_disk = 1;
		g_sb_clean = ((struct fs *)bp->b_data)->fs_clean;
		g_sb_ronly = ((struct fs *)bp->b_data)->fs_ronly;
	}
}

int
model_bwrite(struct buf *bp)
{
	int error = 0;

	g_wheld = 0;
	/* vfs_bio.c: a write on an MNT_ASYNC mount without B_NOCACHE is delayed */
	if (!ISSET(bp->b_flags, B_ASYNC) &&
	    ISSET(g_mnt.mnt_flag, MNT_ASYNC) &&
	    !ISSET(bp->b_flags, B_NOCACHE)) {
		/* bdwrite(bp); return (0); */
	} else if (nondet_bool()) {
		g_wfail = 1;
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

void *
model_kmalloc(size_t size, int type, int flags)
{
	__CPROVER_assert(size == 1, "kmalloc: the contigdirs array (one cg)");
	return (CBMC_NEW_ARRAY(char, 1));
}

/* the superblock copy is a struct assignment (see s1_1_11_mount_dirty) */
void *
model_memcpy(void *dst, const void *src, size_t n)
{
	if (n == sizeof(struct fs)) {
		__CPROVER_assert(__CPROVER_w_ok(dst, n) &&
		    __CPROVER_r_ok(src, n), "memcpy: both regions valid");
		*(struct fs *)dst = *(const struct fs *)src;
		return (dst);
	}
	__CPROVER_assert(__CPROVER_w_ok(dst, n) && __CPROVER_r_ok(src, n),
	    "memcpy: both regions valid");
	return (dst);
}

int
model_flushfiles(struct mount *mp, int flags, struct proc *p)
{
	g_flushed = 1;
	if (nondet_bool()) {
		g_flushfail = 1;
		return (EBUSY);
	}
	return (0);
}

static int
model_sync(struct mount *mp, int waitfor, int stall, struct ucred *cred,
    struct proc *p)
{
	if (nondet_bool()) {
		g_syncfail = 1;
		return (EIO);
	}
	return (0);
}

int ffs_mount(struct mount *, const char *, void *, struct nameidata *,
    struct proc *);

static void
setup(int ronly)
{
	static struct vfsconf vfc;
	static struct specinfo si;
	static struct vfsops vops;

	vops.vfs_sync = model_sync;
	g_mnt.mnt_op = &vops;
	g_mnt.mnt_vfc = &vfc;
	g_mnt.mnt_data = &g_ump;
	devvp.v_specinfo = &si;
	devvp.v_type = VBLK;
	g_ump.um_fs = &g_fs;
	g_ump.um_devvp = &devvp;
	g_ump.um_savedmaxfilesize = 1000;
	g_fs.fs_magic = nondet_bool() ? FS_UFS2_MAGIC : FS_UFS1_MAGIC;
	g_fs.fs_bsize = 8192;
	g_fs.fs_sbsize = sizeof(struct fs);
	g_fs.fs_fsize = 1024;
	g_fs.fs_frag = 8;
	g_fs.fs_fshift = 10;
	g_fs.fs_bshift = 13;
	g_fs.fs_fsbtodb = 1;
	g_fs.fs_inodefmt = FS_44INODEFMT;
	g_fs.fs_maxsymlinklen = 60;
	g_fs.fs_postblformat = FS_DYNAMICPOSTBLFMT;
	g_fs.fs_cssize = 1024;
	g_fs.fs_ncg = 1;
	g_fs.fs_sblockloc = 8192;
	g_fs.fs_csaddr = 100;
	g_fs.fs_ffs1_csaddr = 100;
	g_fs.fs_csp = (struct csum *)g_cs;
	g_fs.fs_ronly = ronly;
	g_fs.fs_clean = nondet_bool();
	g_fs.fs_flags = nondet_bool() ? FS_UNCLEAN : 0;
	g_fs.fs_fmod = nondet_bool();
	if (!ronly)
		g_fs.fs_contigdirs = CBMC_NEW_ARRAY(u_int8_t, 1);
}

int
main(void)
{
	int error, init_flags, init_fmod, init_mnt_flag;

	setup(0);
	g_fs.fs_clean = 0;	/* a writable filesystem is marked dirty */
	g_mnt.mnt_flag = MNT_UPDATE | MNT_RDONLY |
	    (nondet_bool() ? MNT_ASYNC : 0) | (nondet_bool() ? MNT_FORCE : 0);
	init_flags = g_fs.fs_flags;
	init_fmod = g_fs.fs_fmod;
	init_mnt_flag = g_mnt.mnt_flag;

	error = ffs_mount(&g_mnt, "/mnt", NULL, NULL, &g_proc);

	if (g_syncfail) {
		__CPROVER_assert(error == EIO,
		    "a failed sync fails the read-only update");
		__CPROVER_assert(!g_flushed && g_fs.fs_ronly == 0 &&
		    g_fs.fs_clean == 0 && g_fs.fs_fmod == init_fmod &&
		    g_fs.fs_contigdirs != NULL && !g_sb_on_disk,
		    "a failed sync leaves the filesystem writable and unflushed");
	} else if (g_flushfail) {
		__CPROVER_assert(error == EBUSY,
		    "a failed flushfiles fails the read-only update");
		__CPROVER_assert(g_flushed && g_fs.fs_ronly == 0 &&
		    g_fs.fs_clean == 0 && g_fs.fs_fmod == init_fmod &&
		    g_fs.fs_contigdirs != NULL && !g_sb_on_disk,
		    "a failed flushfiles leaves the filesystem writable");
	} else if (g_wfail) {
		__CPROVER_assert(error == EIO || error == EROFS,
		    "a failed sbupdate returns the write error");
		__CPROVER_assert(g_flushed && g_fs.fs_ronly == 1 &&
		    g_fs.fs_contigdirs == NULL &&
		    (g_mnt.mnt_flag & MNT_KEEPRDONLY) != 0,
		    "a failed sbupdate keeps the mount read-only");
	} else {
		int expect_clean = (init_flags & FS_UNCLEAN) == 0;

		__CPROVER_assert(error == 0,
		    "a clean sync and update succeeds");
		__CPROVER_assert(g_flushed && g_fs.fs_ronly == 1 &&
		    g_fs.fs_fmod == 0 && g_fs.fs_contigdirs == NULL &&
		    g_fs.fs_clean == expect_clean,
		    "a clean sync updates the filesystem to read-only");
		if ((init_mnt_flag & MNT_ASYNC) == 0) {
			__CPROVER_assert(g_sb_on_disk && g_sb_ronly == 1 &&
			    g_sb_clean == expect_clean,
			    "a clean sync writes the updated superblock to disk");
		}
	}
	__CPROVER_assert(!g_wheld, "no buffer left held");
	/* Free harness-created contigdirs only if ffs_mount kept it. */
	if (g_fs.fs_contigdirs != NULL)
		free(g_fs.fs_contigdirs, M_UFSMNT, g_fs.fs_ncg);
	return (0);
}
