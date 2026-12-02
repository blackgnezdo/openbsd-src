/*
 * Harness: ginode() of sbin/fsck_ext2fs/inode.c (#included), and what
 * its callers do with the inode it returns, on an arbitrary valid
 * geometry with 1024-byte blocks (-DLOG_BSIZE=1 or 2 for 2048 or 4096;
 * with symbolic offsets into 4096 bytes the solver ran out of memory),
 * revision 0 (128-byte inodes) or 1 with 128-byte inodes; ginode_256 and
 * ginode_512 (-DISHIFT=1, 2) take revision 1 with 256 or 512-byte inodes
 * (what mke2fs writes: a power of two from 128 to the block size).  The
 * size is a constant per target: clearinode() is a memcpy() of
 * MIN(sizeof, EXT2_DINODE_SIZE) bytes, and with the size symbolic CBMC's
 * memcpy ran out of memory (13 GB) before the solver.  One or two inode
 * table blocks per group, two groups with arbitrary inode table
 * locations.  getdatablk() is a model that returns e2fs_bsize
 * arbitrary bytes at the end of an allocation, so that the end of the
 * block is the end of the object, as in the real buffers
 * (utilities.c:bufinit allocates e2fs_bsize bytes per buffer).
 * Two ginode() calls with arbitrary inode numbers exercise both the
 * read and the cached path.
 *
 * readsb() does not check e2fs_inode_size; a superblock with an inode
 * size below 128 or not dividing the block is outside this harness
 * (FINDINGS).
 *
 * Properties:
 *   - ginode() reads the inode table block that holds the inode:
 *     i_tables of its group + ((i - 1) % ipg) / ipb;
 *   - it returns the inode's slot in that block: offset
 *     ((i - 1) % ipb) * inode size;
 *   - the 128 bytes of struct ext2fs_dinode that fsck reads and writes
 *     (up to e2di_gid_high) lie in the buffer;
 *   - clearinode(), as pass1.c (PARTIALLY ALLOCATED, UNKNOWN FILE TYPE)
 *     and inode.c (clri, freeino) apply it to ginode()'s result, writes
 *     inside the buffer and changes no byte outside the inode's slot.
 */
#include "cbmc_harness.h"
#include "inode.c"

struct m_ext2fs sblock;
struct bufarea *pbp;
ino_t maxino;
struct ext2fs_dinode zino;

#ifndef LOG_BSIZE
#define LOG_BSIZE	0
#endif
#define MAXBSIZE_	(1024 << LOG_BSIZE)

static struct ext2_gd gd[2];
static struct bufarea bufs[2];
static int nread;
static daddr32_t lastblk;

void
errexit(const char *fmt, ...)
{
	exit(8);
}

struct bufarea *
getdatablk(daddr32_t blkno, long size)
{
	struct bufarea *bp = &bufs[nread++ & 1];

	__CPROVER_assert(size == sblock.e2fs_bsize,
	    "getdatablk: one block");
	/*
	 * Constant size, block at the end: an access past the block is
	 * still out of bounds, and the solver sees no object of
	 * symbolic size (README "When a run exhausts time or memory", 1).
	 */
	bp->b_un.b_buf = (char *)malloc(MAXBSIZE_) + MAXBSIZE_ -
	    sblock.e2fs_bsize;
	lastblk = blkno;
	bp->b_flags |= B_INUSE;
	return (bp);
}

static void
check(ino_t i, struct ext2fs_dinode *dp)
{
	long isize = EXT2_DINODE_SIZE(&sblock);
	long ipb = sblock.e2fs_bsize / isize;
	long ipg = sblock.e2fs.e2fs_ipg;
	char *buf = pbp->b_un.b_buf;
	long slot = ((i - 1) % ipb) * isize;
	long k;
	char before;

	__CPROVER_assert(lastblk == gd[(i - 1) / ipg].ext2bgd_i_tables +
	    ((i - 1) % ipg) / ipb, "ginode: the inode's table block");
	__CPROVER_assert((char *)dp == buf + slot,
	    "ginode: the inode's slot in the block");
	__CPROVER_assert(__CPROVER_w_ok(dp, EXT2_REV0_DINODE_SIZE),
	    "ginode: the first 128 bytes are in the buffer");

	/* one byte of the block outside the slot */
	k = nondet_long();
	if (k < 0 || k >= sblock.e2fs_bsize)
		k = 0;
	if (k >= slot && k < slot + isize)
		k = (slot + isize) % sblock.e2fs_bsize;
	before = buf[k];
	clearinode(dp);
	__CPROVER_assert(buf[k] == before,
	    "clearinode: no byte outside the inode changes");
}

int
main(void)
{
	unsigned lb = LOG_BSIZE;
#ifdef ISHIFT
	unsigned rev = 1;
	unsigned is = ISHIFT;
#else
	unsigned rev = nondet_uint() % 2;
	unsigned is = 0;
#endif
	unsigned itpg = 1 + nondet_uint() % 2;
	ino_t i, j;

	sblock.e2fs.e2fs_log_bsize = lb;
	sblock.e2fs_bsize = 1024 << lb;
	sblock.e2fs_fsbtodb = lb + 1;
	sblock.e2fs.e2fs_rev = rev;
	sblock.e2fs.e2fs_inode_size = 128 << is;
	if (sblock.e2fs.e2fs_inode_size > sblock.e2fs_bsize)
		sblock.e2fs.e2fs_inode_size = 128;
	/* as readsb() */
	sblock.e2fs_ipb = sblock.e2fs_bsize / EXT2_DINODE_SIZE(&sblock);
	sblock.e2fs.e2fs_ipg = itpg * sblock.e2fs_ipb;
	sblock.e2fs_itpg = itpg;
	sblock.e2fs_ncg = 2;
	gd[0].ext2bgd_i_tables = nondet_uint() % 1000000;
	gd[1].ext2bgd_i_tables = nondet_uint() % 1000000;
	sblock.e2fs_gd = gd;
	/* as setup() */
	maxino = sblock.e2fs_ncg * sblock.e2fs.e2fs_ipg;

	i = 1 + nondet_uint() % maxino;
	if (i < EXT2_FIRSTINO && i != EXT2_ROOTINO)
		i = EXT2_ROOTINO;
	check(i, ginode(i));

	j = 1 + nondet_uint() % maxino;
	if (j < EXT2_FIRSTINO && j != EXT2_ROOTINO)
		j = EXT2_FIRSTINO;
	check(j, ginode(j));
	return (0);
}
