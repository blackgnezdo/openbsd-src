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
 * called.
 *
 * Properties: checkinode() changes nothing (no INCORRECT BLOCK COUNT,
 * no other correction) and marks the attribute block in use.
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
static int ndirty;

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
	sblock.e2fs.e2fs_features_compat = EXT2F_COMPAT_EXT_ATTR;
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
	facl = 5 + nondet_uint() % (NBLK - 5);	/* past the overhead */
	disk.e2di_facl = htole32(facl);
	disk.e2di_nblock = htole32(2);
	readcopy = disk;
	cache = disk;
	g_ino = EXT2_FIRSTINO;

	idesc.id_type = ADDR;
	idesc.id_func = pass1check;
	checkinode(g_ino, &idesc);

	__CPROVER_assert(ndirty == 0, "checkinode: a consistent inode is left alone");
	__CPROVER_assert(letoh32(cache.e2di_nblock) == 2,
	    "checkinode: e2di_nblock counts the attribute block");
	__CPROVER_assert(isset(blockmap, facl),
	    "checkinode: the attribute block is in use");
	return (0);
}
