/*
 * Harness: ckinode() of sbin/fsck_ext2fs/inode.c (#included) on an inode
 * of arbitrary content, on a file system with or without
 * EXT2F_COMPAT_EXT_ATTR (1024-byte blocks, 256-byte inodes), with
 * arbitrary answers to its questions.
 *
 * Default (fsck_ext2fs/ckinode_facl): id_type ADDR, as pass1, pass1b,
 * pass4, clri and freeino use it, on an inode whose blocks ckinode()
 * walks: not a device, a FIFO or a fast symlink (pass1.c's mode and
 * size combinations).  id_func is a model that records each call and
 * returns any of KEEPON, SKIP, STOP.  iblock() is a model that walks
 * nothing and returns any of those: indirect blocks are not under test.
 * ginode() is a model that returns the same inode; inodirty() is a
 * model.
 * Properties:
 *   - with the feature and a non-zero e2di_facl, unless an earlier
 *     block returned STOP, id_func sees the e2di_facl block exactly
 *     once with id_dup set, and every other block with id_dup clear;
 *   - id_dup is clear when ckinode() returns.
 * -DANYMODE (fsck_ext2fs/ckinode_facl_any): the same, for an inode of
 * any mode and size.  Linux charges an attribute block to any inode
 * that has one, in e2di_nblock, and pass1 compares e2di_nblock with
 * the blocks id_func counted.
 * -DFACL_DATA (fsck_ext2fs/ckinode_facl_dir): id_type DATA, as linkup
 * (findino), changeino, makeentry and getpathname use it on a
 * directory.  dirscan() is a model: it charges a block to id_filesize
 * as dirscan() does after reading a whole block (dir.c) and returns
 * STOP when the size is used up, otherwise KEEPON or STOP (id_func
 * found what it looked for).  Property: dirscan() is only given the
 * directory's own blocks (e2di_blocks), never the attribute block,
 * whose content is not directory entries.
 */
#include "cbmc_harness.h"
#include "inode.c"

struct m_ext2fs sblock;
struct ext2fs_dinode zino;
ino_t maxino;
int preen, rerun, debug;

static struct ext2fs_dinode disk;
static u_int32_t g_facl;
static int g_attr, ndup, badcall;

struct ext2fs_dinode *
model_ginode(ino_t inumber)
{
	return (&disk);
}

void
model_inodirty(void)
{
}

static int
anyret(void)
{
	int r = nondet_int() % 3;

	return (r == 0 ? KEEPON : r == 1 ? SKIP : STOP);
}

static int
func(struct inodesc *idesc)
{
	if (idesc->id_dup) {
		ndup++;
		if (idesc->id_blkno != g_facl)
			badcall = 1;
	}
	return (anyret());
}

int
model_iblock(struct inodesc *idesc, long ilevel, u_int64_t isize)
{
	__CPROVER_assert(!idesc->id_dup, "ckinode: no id_dup for indirect blocks");
	return (anyret());
}

int
dirscan(struct inodesc *idesc)
{
	int j, own = 0;

	for (j = 0; j < NDADDR; j++)
		if (disk.e2di_blocks[j] != 0 &&
		    idesc->id_blkno == letoh32(disk.e2di_blocks[j]))
			own = 1;
	__CPROVER_assert(own, "dirscan: only the directory's own blocks");
	if (idesc->id_entryno == 0 &&
	    (idesc->id_filesize & (sblock.e2fs_bsize - 1)) != 0)
		idesc->id_filesize = roundup(idesc->id_filesize,
		    sblock.e2fs_bsize);
	idesc->id_filesize -= sblock.e2fs_bsize;
	if (idesc->id_filesize <= 0)
		return (STOP);
	return (nondet_bool() ? KEEPON : STOP);
}

int
main(void)
{
	static struct inodesc idesc;
	struct ext2fs_dinode in;
	mode_t mode;
	int ret, walks;

	sblock.e2fs.e2fs_rev = E2FS_REV1;
	sblock.e2fs.e2fs_inode_size = 256;
	sblock.e2fs_bsize = 1024;
	sblock.e2fs.e2fs_log_bsize = 0;
	sblock.e2fs.e2fs_features_rocompat = EXT2F_ROCOMPAT_LARGE_FILE;
	g_attr = nondet_bool();
	sblock.e2fs.e2fs_features_compat = g_attr ? EXT2F_COMPAT_EXT_ATTR : 0;
	maxino = 64;
	preen = nondet_bool();

	__CPROVER_havoc_object(&disk);
	in = disk;
	g_facl = letoh32(in.e2di_facl);
	mode = letoh16(in.e2di_mode) & IFMT;
	/* what ckinode() does not walk (inode.c: its first return) */
	walks = !(mode == IFBLK || mode == IFCHR || mode == IFIFO ||
	    (mode == IFLNK && inosize(&in) < EXT2_MAXSYMLINKLEN));
#ifdef FACL_DATA
	if (mode != IFDIR)
		return (0);
	idesc.id_type = DATA;
#else
#ifndef ANYMODE
	if (!walks)
		return (0);
#endif
	idesc.id_type = ADDR;
#endif
	idesc.id_func = func;
	idesc.id_number = EXT2_FIRSTINO;

	ret = ckinode(&disk, &idesc);

#ifndef FACL_DATA
	__CPROVER_assert(!badcall, "ckinode: id_dup only for the attribute block");
	__CPROVER_assert(ndup <= 1, "ckinode: the attribute block once");
	if (g_attr && g_facl != 0 && !(ret & STOP))
		__CPROVER_assert(ndup == 1,
		    "ckinode: the attribute block is passed to id_func");
#endif
	__CPROVER_assert(!idesc.id_dup, "ckinode: id_dup clear on return");
	return (0);
}
