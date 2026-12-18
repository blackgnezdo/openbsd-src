/*
 * Harness: ffs_reload() on a read-only UFS1 mount (as after fsck of the
 * root filesystem) whose superblock on the device has been replaced by one
 * with arbitrary geometry: ncg, cgsize, cssize, sbsize, contigsumsize,
 * bsize, fsize and frag each equal to the mounted value or to another
 * valid one (ffs_validate accepts them), and arbitrary fs_fmod, stale
 * fs_csp, fs_maxcluster and fs_contigdirs pointers.
 * Properties: (1) the live struct fs keeps its geometry (ncg, cgsize,
 * cssize, sbsize, contigsumsize, bsize, fsize, frag), whatever
 * ffs_reload returns, so the summary storage allocated at mount (fs_csp,
 * cssize + ncg int32 for fs_maxcluster) stays the right size; (2) the
 * storage pointers fs_csp, fs_maxcluster, fs_contigdirs and the fs_fmod
 * and fs_ronly flags are those of the live fs; (3) every copy and
 * the cluster summary loop stay inside their objects (memcpy region
 * checks and pointer checks of CBMC: the summary read into fs_csp, the
 * superblock copy into the live struct fs, fs_maxcluster).
 * Model: live fs: 1024 byte frags, 8 KB blocks, 2 cylinder groups, one
 * 1024 byte summary block, contigsumsize 4, sbsize sizeof(struct fs);
 * fs_csp is one object of cssize + 2*4 bytes with fs_maxcluster at its
 * end, as ffs_mountfs lays it out; fs_contigdirs an array of ncg bytes.
 * bread returns the new superblock (SBSIZE read, may fail) or a summary
 * block (static 16 KB, zero; may fail); buffers are singletons.  memcpy of
 * a struct fs is a struct assignment (CBMC's model loses the fields), any
 * other size only checks both regions.  vinvalbuf returns 0 (flags 0 on a
 * read-only mount: ffs_reload panics otherwise).  vfs_mount_foreach_vnode
 * and ffs_statfs have no body (the per-vnode reload is not the subject).
 * Not covered: UFS2 (the framework does not define FFS2), geometry values
 * other than the small sets above, fs_cgsize/fs_cssize inconsistent with
 * ncg and bsize (only compared), the real buffer cache, the per-vnode
 * inode reload, fs_contigsumsize 0 vs 4 beyond the one flip.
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

unsigned int nondet_uint(void);

struct vnode *rootvp;

static union {
	struct fs f;
	char raw[SBSIZE];
} g_new;
static char g_sum[16384];
static struct buf g_buf;
static int g_held;

int
model_bread(struct vnode *vp, daddr_t blkno, int size, struct buf **bpp)
{
	__CPROVER_assert(size > 0 && size <= MAXBSIZE, "bread: valid size");
	__CPROVER_assert(!g_held, "bread: previous buffer released");
	g_held = 1;
	memset(&g_buf, 0, sizeof(g_buf));
	if (size == SBSIZE) {
		g_buf.b_data = g_new.raw;
	} else {
		__CPROVER_assert(size <= (int)sizeof(g_sum),
		    "bread: summary block size");
		g_buf.b_data = g_sum;
	}
	g_buf.b_bcount = size;
	*bpp = &g_buf;
	return (nondet_bool() ? EIO : 0);
}

void
model_brelse(struct buf *bp)
{
	__CPROVER_assert(bp == &g_buf && g_held, "brelse of the held buffer");
	g_held = 0;
}

int
model_vinvalbuf(struct vnode *vp, int flags, struct ucred *cred,
    struct proc *p, int slpflag, uint64_t slptimeo)
{
	return (0);
}

void *
model_memcpy(void *dst, const void *src, size_t n)
{
	__CPROVER_assert(__CPROVER_w_ok(dst, n) && __CPROVER_r_ok(src, n),
	    "memcpy: both regions valid");
	if (n == sizeof(struct fs))
		*(struct fs *)dst = *(const struct fs *)src;
	return (dst);
}

int ffs_reload(struct mount *, struct ucred *, struct proc *);

int
main(void)
{
	static struct fs fs;
	static struct ufsmount ump;
	static struct mount mnt;
	static struct vnode devvp;
	static struct vfsconf vfc;
	struct fs *nf = &g_new.f;
	char *space;
	u_char *dirs, *sdirs;
	char *ssp;
	int error;
	int ncg, cgsize, cssize, sbsize, csum, bsize, fsize, frag;
	int fmod;
	struct csum *csp;
	int32_t *mc;

	/* the mounted filesystem */
	space = CBMC_NEW_ARRAY(char, 1024 + 8);
	dirs = CBMC_NEW_ARRAY(u_char, 2);
	fs.fs_magic = FS_UFS1_MAGIC;
	fs.fs_bsize = 8192;
	fs.fs_fsize = 1024;
	fs.fs_frag = 8;
	fs.fs_fshift = 10;
	fs.fs_bshift = 13;
	fs.fs_fsbtodb = 1;
	fs.fs_sbsize = sizeof(struct fs);
	fs.fs_cssize = 1024;
	fs.fs_cgsize = 1024;
	fs.fs_ncg = 2;
	fs.fs_contigsumsize = 4;
	fs.fs_inodefmt = FS_44INODEFMT;
	fs.fs_maxsymlinklen = 60;
	fs.fs_postblformat = FS_DYNAMICPOSTBLFMT;
	fs.fs_csaddr = 100;
	fs.fs_nindir = 2048;
	fs.fs_ronly = 1;
	fs.fs_fmod = nondet_bool();
	fs.fs_csp = (struct csum *)space;
	fs.fs_maxcluster = (int32_t *)(space + 1024);
	fs.fs_contigdirs = dirs;
	ump.um_fs = &fs;
	ump.um_devvp = &devvp;
	mnt.mnt_data = &ump;
	mnt.mnt_vfc = &vfc;
	mnt.mnt_flag = MNT_RDONLY;
	devvp.v_type = VBLK;

	/* the superblock now on the device: valid, other geometry possible */
	memset(&g_new, 0, sizeof(g_new));
	nf->fs_magic = FS_UFS1_MAGIC;
	nf->fs_bsize = 8192 << (nondet_uint() % 2);
	nf->fs_fsize = 1024 << (nondet_uint() % 2);
	nf->fs_frag = nondet_bool() ? 4 : 8;
	nf->fs_fshift = 10;
	nf->fs_bshift = 13;
	nf->fs_fsbtodb = 1;
	nf->fs_sbsize = nondet_bool() ? sizeof(struct fs) : SBSIZE;
	nf->fs_cssize = 1024 * (1 + nondet_uint() % 3);
	nf->fs_cgsize = 1024 * (1 + nondet_uint() % 2);
	nf->fs_ncg = 2 + nondet_uint() % 2;
	nf->fs_contigsumsize = nondet_bool() ? 0 : 4;
	nf->fs_inodefmt = FS_44INODEFMT;
	nf->fs_maxsymlinklen = 60;
	nf->fs_postblformat = FS_DYNAMICPOSTBLFMT;
	nf->fs_ffs1_csaddr = 100;
	nf->fs_csaddr = 100;
	nf->fs_nindir = 2048;
	nf->fs_ronly = nondet_bool();
	nf->fs_fmod = nondet_bool();
	nf->fs_csp = (struct csum *)CBMC_NEW_ARRAY(char, 16);	/* stale */
	nf->fs_maxcluster = (int32_t *)CBMC_NEW_ARRAY(char, 16);
	nf->fs_contigdirs = CBMC_NEW_ARRAY(u_char, 1);

	ncg = fs.fs_ncg; cgsize = fs.fs_cgsize; cssize = fs.fs_cssize;
	sbsize = fs.fs_sbsize; csum = fs.fs_contigsumsize;
	bsize = fs.fs_bsize; fsize = fs.fs_fsize; frag = fs.fs_frag;
	csp = fs.fs_csp; mc = fs.fs_maxcluster; sdirs = fs.fs_contigdirs;
	ssp = space;
	fmod = fs.fs_fmod;

	error = ffs_reload(&mnt, NULL, NULL);

	__CPROVER_assert(fs.fs_ncg == ncg && fs.fs_cgsize == cgsize &&
	    fs.fs_cssize == cssize && fs.fs_sbsize == sbsize &&
	    fs.fs_contigsumsize == csum && fs.fs_bsize == bsize &&
	    fs.fs_fsize == fsize && fs.fs_frag == frag,
	    "reload keeps the geometry the summary storage was sized for");
	__CPROVER_assert(fs.fs_csp == csp && (char *)fs.fs_csp == ssp &&
	    fs.fs_maxcluster == mc && fs.fs_contigdirs == sdirs,
	    "reload keeps fs_csp, fs_maxcluster, fs_contigdirs");
	__CPROVER_assert(fs.fs_fmod == fmod && fs.fs_ronly == 1,
	    "reload keeps fs_fmod and fs_ronly");
	__CPROVER_assert(!g_held, "no buffer left held");
	(void)error;
	return (0);
}
