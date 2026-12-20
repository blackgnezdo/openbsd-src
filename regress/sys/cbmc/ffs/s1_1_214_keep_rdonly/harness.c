/*
 * Harness: ffs_mount() and ffs_unmount() of ffs_vfsops.c, patch 1.214,
 * three scenarios chosen by the harness:
 *  0  update (MNT_UPDATE | MNT_RDONLY, "mount -u") of an already
 *     read-only filesystem: it succeeds and nothing is written to the
 *     device (no buffer is obtained for a write);
 *  1  read-write to read-only update: if the sync and flush succeed, then
 *     a failed clean-marker superblock write makes the update return an
 *     error with the filesystem read-only (fs_ronly, fs_fmod 0, no
 *     contigdirs) and MNT_KEEPRDONLY set (honored by the paired consumer
 *     target vfs/s1_1_214_keep_rdonly_syscalls); if the superblock write
 *     succeeds, the update returns 0 with fs_ronly 1, fs_fmod 0, no
 *     contigdirs, and MNT_KEEPRDONLY clear;
 *  2  unmount of a writable filesystem: if the flush succeeds and the
 *     superblock write fails with an error other than EROFS, ffs_unmount
 *     returns the error and the filesystem stays mounted read-only
 *     (fs_ronly, fs_fmod 0, contigdirs released and NULL, MNT_RDONLY in
 *     the mount); if the superblock write succeeds or returns EROFS,
 *     ffs_unmount returns 0 and clears mp->mnt_data.
 * Model: UFS1/UFS2, 8 KB blocks, 1 KB frags, one cg, one 1 KB summary
 * block; fs_clean, fs_flags, fs_fmod arbitrary; mnt_flag adds arbitrary
 * MNT_ASYNC, MNT_FORCE; VFS_SYNC and ffs_flushfiles may fail; getblk /
 * bwrite / bawrite / bdwrite as in s1_1_12_ro_to_rw_marker (bwrite as
 * vfs_bio.c: delayed on MNT_ASYNC, else EIO or EROFS or commit).  The
 * mount, fs, ufsmount, summary array and contigdirs are heap objects, so
 * ffs_unmount may free them.
 * Not covered: device-name path, MNT_RELOAD, MNT_WANTRDWR (s1_1_12),
 * sys_mount flag restoration (proved in paired consumer target
 * vfs/s1_1_214_keep_rdonly_syscalls), dounmount's own handling of the
 * returned flags, the mount syncer vnode, vinvalbuf/VOP_CLOSE of the device
 * (no body), real buffer cache.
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
static struct mount g_mnt_s, *g_mntp = &g_mnt_s;
#define g_mnt (*g_mntp)
static struct fs g_fs_s, *g_fsp = &g_fs_s;
#define g_fs (*g_fsp)
static struct ufsmount g_ump_s, *g_umpp = &g_ump_s;
#define g_ump (*g_umpp)
static struct buf wr_buf;
static struct fs wr_fs;		/* typed: the superblock image is read back as a struct */
static int g_ngetblk;
static int g_wheld;
static int g_sb_on_disk, g_sb_clean, g_sb_ronly;	/* committed image */
static struct proc g_proc;
static int g_wfail, g_werr, g_flushed, g_syncfail, g_ffail;

struct buf *
model_getblk(struct vnode *vp, daddr_t blkno, int size, int slpflag,
    uint64_t slptimeo)
{
	struct buf *b = &wr_buf;

	__CPROVER_assert(size > 0 && size <= (int)sizeof(wr_fs), "getblk called with a valid size");
	__CPROVER_assert(!g_wheld, "getblk: previous write buffer consumed");
	g_wheld = 1;
	g_ngetblk++;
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
		g_werr = error;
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
		g_ffail = 1;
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
int ffs_unmount(struct mount *, int, struct proc *);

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
	g_fs.fs_csp = CBMC_NEW_ARRAY(struct csum, 1024 / sizeof(struct csum));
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
	int error, sc;
	struct fs *fs;
	struct mount *mp;

	g_mntp = CBMC_NEW(struct mount);
	g_fsp = CBMC_NEW(struct fs);
	g_umpp = CBMC_NEW(struct ufsmount);
	fs = g_fsp;
	mp = g_mntp;
	sc = nondet_int();
	if (sc == 0) {
		setup(1);
		g_fs.fs_fmod = 0;
		g_mnt.mnt_flag = MNT_UPDATE | MNT_RDONLY |
		    (nondet_bool() ? MNT_ASYNC : 0) |
		    (nondet_bool() ? MNT_FORCE : 0);
		error = ffs_mount(&g_mnt, "/mnt", NULL, NULL, &g_proc);
		__CPROVER_assert(error == 0 && g_ngetblk == 0,
		    "update of a read-only filesystem writes nothing");
	} else if (sc == 1) {
		setup(0);
		g_mnt.mnt_flag = MNT_UPDATE | MNT_RDONLY |
		    (nondet_bool() ? MNT_ASYNC : 0) |
		    (nondet_bool() ? MNT_FORCE : 0);
		error = ffs_mount(&g_mnt, "/mnt", NULL, NULL, &g_proc);
		if (!g_syncfail && !g_ffail && g_wfail) {
			__CPROVER_assert(error != 0,
			    "failed clean marker write fails the update");
			__CPROVER_assert(fs->fs_ronly == 1 && fs->fs_fmod == 0 &&
			    fs->fs_contigdirs == NULL &&
			    (mp->mnt_flag & MNT_KEEPRDONLY),
			    "failed clean marker write keeps the mount read-only");
		} else if (!g_syncfail && !g_ffail) {
			__CPROVER_assert(error == 0,
			    "successful clean marker write succeeds the update");
			__CPROVER_assert(fs->fs_ronly == 1 && fs->fs_fmod == 0 &&
			    fs->fs_contigdirs == NULL &&
			    (mp->mnt_flag & MNT_KEEPRDONLY) == 0,
			    "successful clean marker write leaves mount read-only without MNT_KEEPRDONLY");
		}
	} else {
		setup(0);
		g_mnt.mnt_flag = nondet_bool() ? MNT_ASYNC : 0;
		g_mnt.mnt_data = g_umpp;
		error = ffs_unmount(&g_mnt, nondet_bool() ? MNT_FORCE : 0,
		    &g_proc);
		if (!g_ffail && g_wfail && g_werr != EROFS) {
			__CPROVER_assert(error != 0,
			    "failed unmount marker write returns error");
			__CPROVER_assert(fs->fs_ronly == 1 && fs->fs_fmod == 0 &&
			    fs->fs_contigdirs == NULL &&
			    (mp->mnt_flag & MNT_RDONLY),
			    "failed unmount marker write leaves a read-only mount");
		} else if (!g_ffail) {
			__CPROVER_assert(error == 0 && mp->mnt_data == NULL,
			    "successful or EROFS unmount completes and clears mnt_data");
		}
	}
	__CPROVER_assert(!g_wheld, "no buffer left held");
	return (0);
}
