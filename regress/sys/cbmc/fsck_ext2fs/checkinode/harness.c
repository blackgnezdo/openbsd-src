/*
 * Harness: checkinode() of sbin/fsck_ext2fs/pass1.c (#included) on one
 * inode of arbitrary content, number EXT2_FIRSTINO or above (pass1()
 * also passes EXT2_ROOTINO; -DROOT checks that one, see below), preen
 * or not, arbitrary answers to every question.  getnextinode()
 * returns the inode as read by pass1()'s sequential reader; ginode()
 * returns a separate copy of the same on-disk inode, the one that is
 * written back (inode.c: inodirty() marks ginode()'s buffer dirty;
 * getnextinode()'s buffer is never written).  ckinode() is a model
 * that records the call and returns an arbitrary block count.
 * cacheino(), chkrange() and reply() have no body; ftypeok() is
 * utilities.c's; getdatablk() returns arbitrary bytes;
 * time() is a model that returns a time after the epoch.
 *
 * Properties:
 *   - an inode with mode 0 or link count 0 is unallocated (USTATE) and
 *     its blocks are not claimed (no ckinode());
 *   - such an inode with a mode and a dtime of 0, when fsck corrects
 *     it ("DELETED INODE HAS A NULL DTIME", preen or yes), has a
 *     non-zero dtime in the copy that is written back;
 *   - every change to that copy is followed by inodirty(), and the
 *     getnextinode() copy is not written.
 * With -DROOT: a root inode with link count 0 is unallocated, whatever
 * its dtime, as in e2fsck 1.47.4 (pass1.c: the root is not marked in
 * inode_used_map when i_links_count is 0; pass 3 then allocates a new
 * root, as pass2 does here).
 */
#include "cbmc_harness.h"
#include "pass1.c"

struct m_ext2fs sblock;
struct ext2fs_dinode zino;
ino_t maxino, lastino;
char *statemap;
u_char *typemap;
int16_t *lncntp;
struct zlncnt *zlnhead;
daddr32_t n_blks, n_files;
int preen, debug;
char *blockmap;
struct dups *duplist, *muldup;

static ino_t g_ino;
static struct ext2fs_dinode disk, readcopy, cache, at_dirty;
static int ndirty, ckcalls;

struct ext2fs_dinode *
model_getnextinode(ino_t inumber)
{
	__CPROVER_assert(inumber == g_ino, "getnextinode: the inode");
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
	at_dirty = cache;
}

/* checkfacl() reads the attribute block: arbitrary bytes */
struct bufarea *
model_getdatablk(daddr32_t blkno, long size)
{
	static struct bufarea bp;
	static char buf[1024];

	__CPROVER_assert(size == sizeof(buf), "getdatablk: one block");
	__CPROVER_havoc_object(buf);
	bp.b_un.b_buf = buf;
	bp.b_errs = nondet_bool();
	return (&bp);
}

/* the clock is past the epoch: a correction writes a non-zero dtime */
time_t
model_time(time_t *tp)
{
	time_t t = 1 + nondet_uint() % 0x7fffffff;

	if (tp != NULL)
		*tp = t;
	return (t);
}

int
model_ckinode(struct ext2fs_dinode *dp, struct inodesc *idesc)
{
	ckcalls++;
	idesc->id_entryno = nondet_int() % 100000;
	return (KEEPON);
}

int
main(void)
{
	static struct inodesc idesc;
	mode_t mode;

	sblock.e2fs.e2fs_rev = E2FS_REV1;
	sblock.e2fs.e2fs_inode_size = 256;
	sblock.e2fs_bsize = 1024;
	sblock.e2fs.e2fs_features_rocompat = EXT2F_ROCOMPAT_LARGE_FILE;
	maxino = 64;
	statemap = calloc(maxino + 2, 1);
	typemap = calloc(maxino + 1, 1);
	lncntp = calloc(maxino + 1, sizeof(int16_t));
	preen = nondet_bool();

	/* the same on-disk inode, read twice */
	__CPROVER_havoc_object(&disk);
	readcopy = disk;
	cache = disk;
#ifdef ROOT
	g_ino = EXT2_ROOTINO;
#else
	g_ino = EXT2_FIRSTINO + nondet_uint() % (maxino - EXT2_FIRSTINO + 1);
#endif
	idesc.id_type = ADDR;
	idesc.id_func = pass1check;

	checkinode(g_ino, &idesc);

	mode = letoh16(disk.e2di_mode) & IFMT;
#ifdef ROOT
	if (disk.e2di_nlink == 0)
		__CPROVER_assert(statemap[g_ino] == USTATE,
		    "checkinode: a root with no links is unallocated");
#else
	if (mode == 0 || disk.e2di_nlink == 0) {
		__CPROVER_assert(statemap[g_ino] == USTATE,
		    "checkinode: no mode or no links is unallocated");
		__CPROVER_assert(ckcalls == 0,
		    "checkinode: an unallocated inode claims no blocks");
	}
	if (mode != 0 && disk.e2di_nlink == 0 && disk.e2di_dtime == 0 &&
	    ndirty > 0)
		__CPROVER_assert(cache.e2di_dtime != 0,
		    "checkinode: the NULL DTIME correction is written back");
#endif
	__CPROVER_assert(memcmp(&readcopy, &disk, sizeof(disk)) == 0,
	    "checkinode: getnextinode()'s copy is not written");
	if (memcmp(&cache, &disk, sizeof(disk)) != 0)
		__CPROVER_assert(ndirty > 0 &&
		    memcmp(&cache, &at_dirty, sizeof(cache)) == 0,
		    "checkinode: changes are followed by inodirty()");
	return (0);
}
