/*
 * Harness: ffs_blkfree(ip, bno, size) with arbitrary 64-bit bno (UFS2
 * block pointers are 64 bit; a crafted image can hold any value) and
 * arbitrary long size.
 * Property: ffs_cgread() is called only for a cylinder group 0 <= cg < ncg,
 * with cg == dtog(bno) and the whole fragment range [bno, bno + size)
 * inside the filesystem (bno >= 0, bno + numfrags(size) <= fs_size).
 * Model: ffs_cgread is replaced by an asserting stub returning NULL (the
 * cg buffer path after it is not under test); a size that fails the
 * alignment test panics, which ends the path (as before the patch, that
 * check is unchanged).  Geometry: 1024 byte frags, 8 frags per block,
 * 16 frags per cg, 40 frags in total (3 cgs, the last one partial),
 * UFS1 magic for DIP(); bno and size are unconstrained.
 * Not covered: the cg bitmap update after ffs_cgread, other geometries.
 */
/* Same headers as ffs_alloc.c, so that struct types match at link time. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/vnode.h>
#include <sys/mount.h>
#include <sys/syslog.h>
#include <sys/stdint.h>
#include <sys/time.h>
#include <ufs/ufs/quota.h>
#include <ufs/ufs/inode.h>
#include <ufs/ufs/ufsmount.h>
#include <ufs/ufs/ufs_extern.h>
#include <ufs/ffs/fs.h>
#include <ufs/ffs/ffs_extern.h>

long nondet_long(void);
long long nondet_longlong(void);

static struct fs fs;
static daddr_t g_bno;
static long g_size;
static int g_panic;

void
panic(const char *fmt, ...)
{
	__CPROVER_assume(0);		/* panic does not return */
}

struct buf *
model_cgread(struct fs *f, struct inode *ip, u_int cg)
{
	__CPROVER_assert(cg < (u_int)f->fs_ncg,
	    "ffs_cgread: cg inside the filesystem");
	__CPROVER_assert(g_bno >= 0 && (daddr_t)cg == dtog(f, g_bno),
	    "ffs_cgread: cg is the group of bno");
	__CPROVER_assert(g_size > 0 &&
	    g_bno + numfrags(f, g_size) <= f->fs_size,
	    "ffs_cgread: whole fragment range inside the filesystem");
	return (NULL);
}

void ffs_blkfree(struct inode *, daddr_t, long);

int
main(void)
{
	static struct inode ip;
	static struct ufsmount ump;
	static struct ufs1_dinode din;

	fs.fs_magic = FS_UFS1_MAGIC;
	fs.fs_bsize = 8192;
	fs.fs_fsize = 1024;
	fs.fs_frag = 8;
	fs.fs_fshift = 10;
	fs.fs_bshift = 13;
	fs.fs_qbmask = 8191;
	fs.fs_qfmask = 1023;
	fs.fs_fpg = 16;
	fs.fs_size = 40;
	fs.fs_ncg = 3;
	ump.um_fstype = UM_UFS1;
	ip.i_fs = &fs;
	ip.i_ump = &ump;
	ip.i_din1 = &din;

	g_bno = nondet_longlong();
	g_size = nondet_long();
	ffs_blkfree(&ip, g_bno, g_size);
	return (0);
}
