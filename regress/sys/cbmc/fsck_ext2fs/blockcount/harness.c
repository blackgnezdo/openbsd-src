/*
 * Harness: checkinode() of sbin/fsck_ext2fs/pass1.c (#included) with the
 * real ckinode() and pass1check() on a device, FIFO, socket or fast
 * symlink that has an extended attribute block, preen or not,
 * arbitrary answers.  File system: one group of 64 1024-byte blocks
 * with EXT2F_COMPAT_EXT_ATTR, 256-byte inodes; cgoverhead() is a model
 * that returns 4.  The inode is consistent: link count 1, no dtime,
 * the attribute block in range, e2di_nblock 2 (the attribute block in
 * 512-byte sectors, as Linux and e2fsck 1.47.4 count it for these
 * types), a device number or symlink text in e2di_blocks.
 * getnextinode() and ginode() return copies of the inode, inodirty()
 * and time() are models; iblock() is a model that asserts it is not
 * called.  getdatablk() returns the attribute block: a valid header
 * (h_magic, h_blocks 1); reply() gives one arbitrary answer to every
 * question, pfatal() exits when preening, as fsutil.c's does.
 *
 * Properties: checkinode() changes nothing (no INCORRECT BLOCK COUNT,
 * no other correction) and marks the attribute block in use.
 *
 * -DHEADER (fsck_ext2fs/facl_header): the attribute block number is
 * arbitrary (also out of range), its header arbitrary, its read may
 * fail.  Properties: a valid block (in range, read, h_magic, h_blocks
 * 1, what e2fsck 1.47.4 checks before the entries) gives the result
 * above; an invalid one, answered yes, is cleared from the inode,
 * not marked in use, and e2di_nblock becomes 0, as e2fsck does.
 *
 * -DNOFEATURE (fsck_ext2fs/facl_nofeature): the file system lacks
 * EXT2F_COMPAT_EXT_ATTR.  Properties, as e2fsck 1.47.4 does: the
 * block is never counted or marked in use, and answered yes,
 * e2di_facl is cleared and e2di_nblock becomes 0.
 */
#include "cbmc_harness.h"
#include "pass1.c"

struct m_ext2fs sblock;
struct ext2fs_dinode zino;
ino_t maxino, lastino;
char *statemap, *blockmap;
u_char *typemap;
int16_t *lncntp;
struct zlncnt *zlnhead;
struct dups *duplist, *muldup, *eadups;
daddr32_t n_blks, n_files, maxfsblock;
int preen, debug, rerun;

#define NBLK	64

static ino_t g_ino;
static struct ext2fs_dinode disk, readcopy, cache;
static int ndirty, g_yes, g_valid;
static struct bufarea eabuf;
static char eadata[1024];

int
model_reply(char *question)
{
	return (g_yes);
}

void
model_pfatal(const char *fmt, ...)
{
	if (preen)
		exit(8);
}

struct bufarea *
model_getdatablk(daddr32_t blkno, long size)
{
	struct ext2fs_xattr_header *h = (struct ext2fs_xattr_header *)eadata;

	__CPROVER_assert(blkno == letoh32(disk.e2di_facl) && size == 1024,
	    "getdatablk: the attribute block");
	eabuf.b_un.b_buf = eadata;
	eabuf.b_flags |= B_INUSE;
#ifdef HEADER
	h->h_magic = nondet_uint();
	h->h_blocks = nondet_uint();
	eabuf.b_errs = nondet_bool();
	g_valid = g_valid && eabuf.b_errs == 0 &&
	    letoh32(h->h_magic) == EXT2_XATTR_MAGIC &&
	    letoh32(h->h_blocks) == 1;
#else
	h->h_magic = htole32(EXT2_XATTR_MAGIC);
	h->h_blocks = htole32(1);
	h->h_refcount = htole32(1);
	eabuf.b_errs = 0;
#endif
	return (&eabuf);
}

int
cgoverhead(int c)
{
	return (4);
}

struct ext2fs_dinode *
model_getnextinode(ino_t inumber)
{
	return (&readcopy);
}

struct ext2fs_dinode *
model_ginode(ino_t inumber)
{
	__CPROVER_assert(inumber == g_ino, "ginode: the inode");
	return (&cache);
}

void
model_inodirty(void)
{
	ndirty++;
}

time_t
model_time(time_t *tp)
{
	time_t t = 1 + nondet_uint() % 0x7fffffff;

	if (tp != NULL)
		*tp = t;
	return (t);
}

/* the inodes have no indirect blocks */
int
model_iblock(struct inodesc *idesc, long ilevel, u_int64_t isize)
{
	__CPROVER_assert(0, "no indirect blocks");
	return (KEEPON);
}

int
main(void)
{
	static struct inodesc idesc;
	static const u_int16_t modes[] = { IFCHR, IFBLK, IFIFO, IFSOCK, IFLNK };
	u_int16_t mode = modes[nondet_uint() % 5];
	u_int32_t size = 0, facl;
	int j, ndb;

	sblock.e2fs.e2fs_rev = E2FS_REV1;
	sblock.e2fs.e2fs_inode_size = 256;
	sblock.e2fs_bsize = 1024;
#ifdef NOFEATURE
	sblock.e2fs.e2fs_features_compat = 0;
#else
	sblock.e2fs.e2fs_features_compat = EXT2F_COMPAT_EXT_ATTR;
#endif
	sblock.e2fs.e2fs_features_rocompat = EXT2F_ROCOMPAT_LARGE_FILE;
	sblock.e2fs.e2fs_bpg = NBLK;
	sblock.e2fs.e2fs_first_dblock = 1;
	sblock.e2fs_ncg = 1;
	maxfsblock = NBLK;
	maxino = 32;
	blockmap = calloc(howmany(maxfsblock, NBBY), 1);
	statemap = calloc(maxino + 2, 1);
	typemap = calloc(maxino + 1, 1);
	lncntp = calloc(maxino + 1, sizeof(int16_t));
	preen = nondet_bool();
	g_yes = nondet_bool();

	memset(&disk, 0, sizeof(disk));
	disk.e2di_mode = htole16(mode | 0644);
	disk.e2di_nlink = htole16(1);
	if (mode == IFCHR || mode == IFBLK)
		disk.e2di_blocks[0] = htole32(nondet_uint());
	if (mode == IFLNK) {
		size = 1 + nondet_uint() % (EXT2_MAXSYMLINKLEN - 1);
		ndb = howmany(size, sizeof(u_int32_t));
		for (j = 0; j < ndb; j++)
			disk.e2di_blocks[j] = nondet_uint();
	}
	disk.e2di_size = htole32(size);
#ifdef HEADER
	facl = 1 + nondet_uint() % (NBLK + 4);
	/* e2fsck's range: s_first_data_block <= blk < blocks_count */
	g_valid = facl < NBLK;
#else
	facl = 5 + nondet_uint() % (NBLK - 5);	/* past the overhead */
	g_valid = 1;
#endif
	disk.e2di_facl = htole32(facl);
	disk.e2di_nblock = htole32(2);
	readcopy = disk;
	cache = disk;
	g_ino = EXT2_FIRSTINO;

	idesc.id_type = ADDR;
	idesc.id_func = pass1check;
	checkinode(g_ino, &idesc);

#ifdef NOFEATURE
	__CPROVER_assert(!isset(blockmap, facl),
	    "checkinode: without the feature the block is not in use");
	if (g_yes && !preen) {
		__CPROVER_assert(cache.e2di_facl == 0,
		    "checkinode: without the feature e2di_facl is cleared");
		__CPROVER_assert(cache.e2di_nblock == 0,
		    "checkinode: without the feature the block is not counted");
	}
	return (0);
#endif
	if (g_valid) {
		__CPROVER_assert(ndirty == 0,
		    "checkinode: a consistent inode is left alone");
		__CPROVER_assert(letoh32(cache.e2di_nblock) == 2,
		    "checkinode: e2di_nblock counts the attribute block");
		__CPROVER_assert(isset(blockmap, facl),
		    "checkinode: the attribute block is in use");
	} else if (g_yes) {
		__CPROVER_assert(cache.e2di_facl == 0,
		    "checkinode: a bad attribute block is cleared");
		__CPROVER_assert(facl >= NBLK || !isset(blockmap, facl),
		    "checkinode: a bad attribute block is not in use");
		__CPROVER_assert(cache.e2di_nblock == 0,
		    "checkinode: a bad attribute block is not counted");
	}
	return (0);
}
