/*
 * Harness: ffs_sync() and ffs_sbupdate()/ffs_sbwrite() (ffs_vfsops.c in
 * sources) on a mounted UFS1 or UFS2 filesystem, read-write or read-only,
 * with fs_fmod, fs_clean, waitfor (MNT_WAIT, MNT_NOWAIT, MNT_LAZY) and
 * stall arbitrary, and the summary and superblock writes failing.
 * Properties, for a result of an error:
 *  - on a writable filesystem fs_fmod is still set, so that a later sync
 *    retries the summary and superblock output (ffs_sbupdate: any error;
 *    ffs_sync: any error of the sbupdate, of the device fsync);
 *  - on a read-only filesystem fs_fmod is clear (no panic "update: rofs
 *    mod" on the next sync);
 * and a failed superblock write is never followed by fs_fmod == 0 on a
 * writable filesystem, whichever of the two entries is called.
 * Model: one cylinder group, one summary block: fs_cssize 1024, 1024 byte
 * frags, 8 KB blocks, superblock sizeof(struct fs) bytes; getblk gives a
 * static singleton buffer (size asserted) consumed by bwrite or bawrite;
 * bwrite fails with EIO nondeterministically; bawrite cannot report an
 * error; VOP_FSYNC of the device may fail.  vfs_mount_foreach_vnode, qsync
 * and vn_lock have no body: the per-vnode errors of ffs_sync (fsa.allerror)
 * stay 0 (covered by ffs/s1_1_96_sync_vnode).
 * Not covered: the buffer cache and the real write path, more than one
 * summary block or cylinder group, fs_inodefmt < FS_44INODEFMT, UFS1
 * compat of the copied superblock beyond what ffs1_compat_write does,
 * the other callers (ffs_mountfs, ffs_unmount, ffs_mount) of ffs_sbupdate.
 */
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

int nondet_int(void);
unsigned int nondet_uint(void);

struct vnode *rootvp;

static struct buf g_buf;
static char g_data[2048];
static int g_wheld;

struct buf *
model_getblk(struct vnode *vp, daddr_t blkno, int size, int slpflag,
    uint64_t slptimeo)
{
	__CPROVER_assert(size > 0 && size <= (int)sizeof(g_data) &&
	    sizeof(struct fs) <= sizeof(g_data), "getblk called with a valid size");
	__CPROVER_assert(!g_wheld, "getblk: previous write buffer consumed");
	g_wheld = 1;
	memset(&g_buf, 0, sizeof(g_buf));
	g_buf.b_data = g_data;
	g_buf.b_bcount = size;
	return (&g_buf);
}

int
model_bwrite(struct buf *bp)
{
	g_wheld = 0;
	return (nondet_bool() ? EIO : 0);
}

void
model_bawrite(struct buf *bp)
{
	g_wheld = 0;
}

int
model_fsync(struct vnode *vp, struct ucred *cred, int waitfor, struct proc *p)
{
	return (nondet_bool() ? EIO : 0);
}

int
main(void)
{
	static struct fs fs;
	static struct ufsmount ump;
	static struct mount mnt;
	static struct vnode devvp;
	int error, w;

	fs.fs_magic = nondet_bool() ? FS_UFS2_MAGIC : FS_UFS1_MAGIC;
	fs.fs_bsize = 8192;
	fs.fs_sbsize = sizeof(struct fs);
	fs.fs_fsize = 1024;
	fs.fs_frag = 8;
	fs.fs_fshift = 10;
	fs.fs_fsbtodb = 1;
	fs.fs_inodefmt = FS_44INODEFMT;
	fs.fs_postblformat = FS_DYNAMICPOSTBLFMT;
	fs.fs_cssize = 1024;
	fs.fs_ncg = 1;
	fs.fs_sblockloc = SBLOCK_UFS2;
	fs.fs_csaddr = 100;
	fs.fs_csp = (struct csum *)CBMC_NEW_ARRAY(char, 1024);
	fs.fs_ronly = nondet_bool();
	fs.fs_fmod = fs.fs_ronly ? 0 : nondet_bool();	/* ffs_sync panics otherwise */
	fs.fs_clean = nondet_bool();
	fs.fs_flags = nondet_bool() ? FS_UNCLEAN : 0;
	ump.um_fs = &fs;
	ump.um_devvp = &devvp;
	mnt.mnt_data = &ump;
	w = nondet_uint() % 3;

	if (nondet_bool()) {
		error = ffs_sync(&mnt, w == 0 ? MNT_WAIT : w == 1 ? MNT_NOWAIT :
		    MNT_LAZY, nondet_bool(), NULL, NULL);
	} else {
		/* an arbitrary request, not only MNT_WAIT */
		error = ffs_sbupdate(&ump, w == 0 ? MNT_WAIT : MNT_NOWAIT);
	}

	if (error != 0 && !fs.fs_ronly)
		__CPROVER_assert(fs.fs_fmod != 0,
		    "failed sync or superblock write keeps fs_fmod");
	if (fs.fs_ronly)
		__CPROVER_assert(fs.fs_fmod == 0,
		    "read-only filesystem is not marked modified");
	__CPROVER_assert(!g_wheld, "no write buffer left held");
	return (0);
}
