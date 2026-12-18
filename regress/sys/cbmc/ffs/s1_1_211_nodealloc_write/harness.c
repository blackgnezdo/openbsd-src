/*
 * Harness: ffs_nodealloccg() (ffs_alloc.c #included with FFS2 defined, as
 * with option FFS2 in the kernel; the framework does not define it) on a
 * UFS2 cylinder group whose inode blocks are initialised lazily: the
 * group has cg_initediblk inodes initialised, a bitmap with at least one
 * free inode, any preferred inode, and the write of a freshly initialised
 * inode block may fail, be lost (bawrite) or, on an MNT_ASYNC mount
 * without B_NOCACHE, stay a delayed write.
 * Properties:
 *  - if cg_initediblk advanced, the block of inodes it now covers was
 *    written to the device and the write succeeded (no allocation is
 *    committed on top of an inode block that may hold old garbage);
 *  - if ffs_nodealloccg returns 0, the cylinder group is as it was
 *    (cg_irotor, cg_initediblk, the inode bitmap, cg_cs.nifree, the
 *    summary and superblock free inode counters, cg_time);
 *  - the cylinder group buffer and the inode block buffer are each
 *    released or consumed exactly once.
 * Model: one cylinder group, ipg 16 inodes, 4 UFS2 inodes per 1024 byte
 * block (INOPB 4), cg_initediblk 0, 4, 8, 12 or 16 and cg_ffs2_niblk 16;
 * cg_irotor 0..15; bitmap arbitrary, inodes 0 and 1 in use as newfs makes them, one other bit forced clear (so that
 * the "map corrupted" panic is out of the input set, as for a consistent
 * cg); cg_cs.nifree 1..16.  bread gives the cg block (magic correct) or
 * fails, getblk the inode block (static, 1024 bytes), buffers are
 * singletons; bwrite follows vfs_bio.c (async mount without B_NOCACHE:
 * delayed, returns 0; else EIO or committed); bawrite commits or loses
 * the write without a status; skpc has a model; arc4random returns 1.
 * Not covered: UFS1 (no inode block initialisation), more than one cg,
 * the inodes' contents, the buffer cache and the real strategy path,
 * ipref beyond what the preferred-inode and irotor paths give (an ipref
 * past the freshly initialised block is not part of this property).
 */
#define FFS2 1	/* the kernel is built with option FFS2; nothing else defines it here */
#include "cbmc_harness.h"
#include "ffs_alloc.c"

unsigned int nondet_uint(void);

#define BLK 1024
#define IPG 16

static union {
	struct cg c;
	char raw[sizeof(struct cg) + 16];
} g_cg;
static struct buf g_cgbuf, g_ibuf;
static char g_idata[BLK];
static int g_cgheld, g_iheld, g_iok;
static struct fs *g_fs;

int
model_bread(struct vnode *vp, daddr_t blkno, int size, struct buf **bpp)
{
	__CPROVER_assert(size == (int)g_fs->fs_cgsize, "bread: a cylinder group");
	__CPROVER_assert(!g_cgheld, "bread: previous cg buffer released");
	g_cgheld = 1;
	g_cgbuf.b_data = g_cg.raw;
	g_cgbuf.b_bcount = size;
	*bpp = &g_cgbuf;
	return (nondet_bool() ? EIO : 0);
}

void
model_brelse(struct buf *bp)
{
	__CPROVER_assert(bp == &g_cgbuf && g_cgheld, "brelse of the held cg buffer");
	g_cgheld = 0;
}

void
model_bdwrite(struct buf *bp)
{
	__CPROVER_assert(bp == &g_cgbuf && g_cgheld, "bdwrite of the held cg buffer");
	g_cgheld = 0;
}

struct buf *
model_getblk(struct vnode *vp, daddr_t blkno, int size, int slpflag,
    uint64_t slptimeo)
{
	__CPROVER_assert(size == BLK, "getblk: one inode block");
	__CPROVER_assert(!g_iheld, "getblk: previous inode block consumed");
	g_iheld = 1;
	memset(&g_ibuf, 0, sizeof(g_ibuf));
	g_ibuf.b_data = g_idata;
	g_ibuf.b_bcount = size;
	return (&g_ibuf);
}

int
model_bwrite(struct buf *bp)
{
	__CPROVER_assert(bp == &g_ibuf && g_iheld, "bwrite of the held inode block");
	g_iheld = 0;
	if (!ISSET(bp->b_flags, B_ASYNC) && !ISSET(bp->b_flags, B_NOCACHE) &&
	    nondet_bool()) {
		/* MNT_ASYNC mount: bdwrite, returns 0, not on the device */
		return (0);
	}
	if (nondet_bool())
		return (EIO);
	g_iok = 1;
	return (0);
}

void
model_bawrite(struct buf *bp)
{
	__CPROVER_assert(bp == &g_ibuf && g_iheld, "bawrite of the held inode block");
	g_iheld = 0;
	if (nondet_bool())
		g_iok = 1;	/* else lost: no status reaches the caller */
}

int
model_skpc(int mask, size_t size, u_char *cp)
{
	size_t i;

	__CPROVER_assert(__CPROVER_r_ok(cp, size), "skpc: region valid");
	for (i = 0; i < size; i++)
		if (cp[i] != (u_char)mask)
			return (size - i);
	return (0);
}

u_int32_t
model_arc4random(void)
{
	return (1);
}

int
main(void)
{
	static struct inode ip;
	static struct fs fs;
	static struct vnode devvp;
	static struct ufsmount ump;
	static struct csum cs[1];
	u_int8_t *map;
	int k, i, init0, rotor0, nifree0, tot0, ino;
	u_int8_t map0[2];
	time_t time0;

	g_fs = &fs;
	fs.fs_magic = FS_UFS2_MAGIC;
	fs.fs_bsize = BLK;
	fs.fs_fsize = BLK;
	fs.fs_frag = 1;
	fs.fs_fsbtodb = 0;
	fs.fs_ipg = IPG;
	fs.fs_fpg = 64;
	fs.fs_inopb = 4;
	fs.fs_ncg = 1;
	fs.fs_cgsize = sizeof(g_cg.raw);
	fs.fs_csp = cs;
	cs[0].cs_nifree = 1 + nondet_uint() % IPG;
	fs.fs_cstotal.cs_nifree = cs[0].cs_nifree;
	ip.i_fs = &fs;
	ump.um_devvp = &devvp;
	ip.i_ump = &ump;

	g_cg.c.cg_magic = CG_MAGIC;
	g_cg.c.cg_iusedoff = sizeof(struct cg);
	g_cg.c.cg_ffs2_niblk = IPG;
	g_cg.c.cg_initediblk = 4 * (nondet_uint() % 5);
	g_cg.c.cg_irotor = nondet_uint() % IPG;
	g_cg.c.cg_cs.cs_nifree = 1 + nondet_uint() % IPG;
	map = (u_int8_t *)&g_cg.c + sizeof(struct cg);
	map[0] = nondet_uchar();
	map[1] = nondet_uchar();
	map[0] |= 3;				/* inodes 0 and 1 are reserved (newfs) */
	k = 2 + nondet_uint() % (IPG - 2);
	map[k / NBBY] &= ~(1 << (k % NBBY));	/* a free inode exists */

	init0 = g_cg.c.cg_initediblk;
	rotor0 = g_cg.c.cg_irotor;
	nifree0 = g_cg.c.cg_cs.cs_nifree;
	tot0 = fs.fs_cstotal.cs_nifree;
	time0 = g_cg.c.cg_time;
	map0[0] = map[0];
	map0[1] = map[1];

	ino = ffs_nodealloccg(&ip, 0, nondet_uint() % (2 * IPG), 0100644);

	if (g_cg.c.cg_initediblk > init0)
		__CPROVER_assert(g_iok,
		    "initediblk advanced over an inode block that is not on disk");
	if (ino == 0) {
		__CPROVER_assert(g_cg.c.cg_initediblk == init0 &&
		    g_cg.c.cg_irotor == rotor0 &&
		    g_cg.c.cg_cs.cs_nifree == nifree0 &&
		    fs.fs_cstotal.cs_nifree == tot0 &&
		    cs[0].cs_nifree == tot0 &&
		    g_cg.c.cg_time == time0 &&
		    map[0] == map0[0] && map[1] == map0[1],
		    "failed allocation leaves the cylinder group unchanged");
	}
	__CPROVER_assert(!g_cgheld && !g_iheld, "no buffer left held");
	return (0);
}
