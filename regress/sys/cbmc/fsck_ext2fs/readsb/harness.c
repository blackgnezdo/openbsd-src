/*
 * Harness: readsb() of sbin/fsck_ext2fs/setup.c (#included) on a disk of
 * arbitrary content, with no -b (the superblock at SBOFF) or with an
 * arbitrary alternate location (-b, or setup()'s search, both in
 * DEV_BSIZE units as bread() takes them), then flush() of
 * utilities.c on the superblock buffer as ckfini() and sbdirty() users
 * do.  bread() and getblk() are models: they record the block asked
 * for and return arbitrary bytes, or fail.  pwrite() is a model that
 * records the offset of the first write.  The buffers are allocated as
 * setup() does (SBSIZE bytes each).  Before flush() the harness sets
 * e2fs_ngdb to 0: the group descriptor writes that follow the
 * superblock's are not under test.
 *
 * Properties, when readsb() accepts the superblock:
 *   - sblk.b_bno is the block the superblock was read from;
 *   - flush() writes the superblock back at the byte offset it was
 *     read from;
 *   - without -b, sblk.b_bno is SBOFF / DEV_BSIZE, so ckfini() does
 *     not take it for an alternate (utilities.c, "UPDATE STANDARD
 *     SUPERBLOCKS").
 */
#include "cbmc_harness.h"
#include "setup.c"

struct bufarea sblk, asblk, bufhead;
struct m_ext2fs sblock;
int bflag, debug, preen, fsreadfd, fswritefd, fsmodified;
char havesb;
long secsize = DEV_BSIZE;

static daddr32_t sb_read_blk = -1;
static off_t first_write = -1;

int
model_bread(int fd, char *buf, daddr32_t blk, long size)
{
	if (buf == (char *)sblk.b_un.b_fs)
		sb_read_blk = blk;
	__CPROVER_havoc_slice(buf, size);
	return (nondet_bool() ? 0 : 1);
}

void
model_getblk(struct bufarea *bp, daddr32_t blk, long size)
{
	bp->b_bno = fsbtodb(&sblock, blk);
	bp->b_size = size;
	__CPROVER_havoc_slice(bp->b_un.b_buf, size);
	bp->b_errs = nondet_bool() ? 0 : 1;
}

ssize_t
pwrite(int fd, const void *buf, size_t n, off_t off)
{
	if (first_write == -1)
		first_write = off;
	return (n);
}

int
main(void)
{
	int ok;

	bflag = nondet_bool() ? 0 : nondet_int();
	sblk.b_un.b_buf = malloc(SBSIZE);
	asblk.b_un.b_buf = malloc(SBSIZE);
	fswritefd = 3;

	ok = readsb(nondet_int());
	if (!ok)
		return (0);
	__CPROVER_assert(sblk.b_bno == sb_read_blk,
	    "readsb: b_bno is where the superblock was read");
	if (bflag == 0)
		__CPROVER_assert(sblk.b_bno == SBOFF / DEV_BSIZE,
		    "readsb: the standard superblock is not an alternate");

	sblock.e2fs_ngdb = 0;
	sblk.b_dirty = 1;
	sblk.b_errs = 0;
	flush(fswritefd, &sblk);
	__CPROVER_assert(first_write == (off_t)sb_read_blk * DEV_BSIZE,
	    "flush: the superblock goes back where it was read");
	return (0);
}
