/*
 * Harness: pass 1's block accounting (pass1check() of pass1.c through
 * ckinode() of inode.c) on two regular files, then clri() of inode.c
 * with pass4check() of pass4.c (as pass4 clears an unreferenced or
 * BAD/DUP inode) on one of them.  File system: one
 * group of 64 1024-byte blocks with EXT2F_COMPAT_EXT_ATTR; cgoverhead()
 * is a model that returns 4 for every group.  Each file has up to two
 * direct blocks and an attribute block, all arbitrary block numbers
 * (some out of range), so the two may share their attribute block
 * (Linux shares one block between inodes with the same attributes,
 * counting them in its h_refcount) or cross-link any block.  ginode()
 * returns the file asked for; inodirty() is a model; iblock() is a
 * model that asserts it is not called (the files have no indirect
 * blocks).
 *
 * getdatablk() is a model for the cleared file's attribute block: an
 * arbitrary header, a read that may fail.
 *
 * Properties: every block that pass 1 accepted for the file that stays
 * (marked in blockmap for it, in range) is still marked in blockmap
 * after the other is cleared, so pass 5 does not free it.  When the
 * cleared file's attribute block was accepted and has a valid header
 * (read, h_magic) with h_refcount above 0, its h_refcount is one less
 * afterwards (e2fsck 1.47.4, deallocate_inode()); otherwise it is
 * unchanged.
 */
#include <sys/param.h>
#include <sys/time.h>
#include <ufs/ext2fs/ext2fs_dinode.h>
#include <ufs/ext2fs/ext2fs_dir.h>
#include <ufs/ext2fs/ext2fs.h>
#include <ufs/ufs/dinode.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cbmc_harness.h"
#include "fsck.h"
#include "extern.h"
#include "fsutil.h"

struct m_ext2fs sblock;
struct ext2fs_dinode zino;
ino_t maxino, lastino;
char *statemap, *blockmap;
u_char *typemap;
int16_t *lncntp;
struct zlncnt *zlnhead;
struct dups *duplist, *muldup;
struct dups *eadups;	/* main.c */
daddr32_t n_blks, n_files, maxfsblock;
int preen, rerun, debug;

#define NBLK	64
#define A	EXT2_FIRSTINO
#define B	(EXT2_FIRSTINO + 1)

static struct ext2fs_dinode ino[2];
static daddr32_t kept[3];
static int nkept;
static ino_t keep;
static u_int32_t g_ea;			/* the cleared file's attribute block */
static struct bufarea eabuf;
static char eadata[1024];

struct bufarea *
getdatablk(daddr32_t blkno, long size)
{
	__CPROVER_assert(blkno == g_ea && size == sizeof(eadata),
	    "getdatablk: the cleared file's attribute block");
	eabuf.b_un.b_buf = eadata;
	eabuf.b_flags |= B_INUSE;
	return (&eabuf);
}

int
cgoverhead(int c)
{
	return (4);
}

struct ext2fs_dinode *
model_ginode(ino_t inumber)
{
	__CPROVER_assert(inumber == A || inumber == B, "ginode: A or B");
	return (&ino[inumber - A]);
}

void
model_inodirty(void)
{
}

/* the files have no indirect blocks */
int
model_iblock(struct inodesc *idesc, long ilevel, u_int64_t isize)
{
	__CPROVER_assert(0, "no indirect blocks");
	return (KEEPON);
}

/* pass1check(), recording what pass 1 accepted for the file kept */
static int
record_pass1check(struct inodesc *idesc)
{
	int res = pass1check(idesc);

	if (idesc->id_number == keep && res == KEEPON &&
	    !chkrange(idesc->id_blkno, 1))
		kept[nkept++] = idesc->id_blkno;
	return (res);
}

static void
mkfile(struct ext2fs_dinode *dp)
{
	int n = nondet_uint() % 3, j;

	memset(dp, 0, sizeof(*dp));
	dp->e2di_mode = htole16(IFREG | 0644);
	dp->e2di_nlink = htole16(1);
	dp->e2di_size = htole32(n * 1024);
	for (j = 0; j < n; j++)
		dp->e2di_blocks[j] = htole32(1 + nondet_uint() % (NBLK + 4));
	if (nondet_bool())
		dp->e2di_facl = htole32(1 + nondet_uint() % (NBLK + 4));
}

int
main(void)
{
	static struct inodesc idesc;
	struct ext2fs_xattr_header *h;
	u_int32_t refs;
	int k, valid, accepted;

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
	preen = 1;

	mkfile(&ino[0]);
	mkfile(&ino[1]);
	keep = nondet_bool() ? A : B;

	/* pass 1 */
	idesc.id_type = ADDR;
	idesc.id_func = record_pass1check;
	idesc.id_number = A;
	(void)ckinode(&ino[0], &idesc);
	idesc.id_number = B;
	(void)ckinode(&ino[1], &idesc);

	/* the cleared file's attribute block, as it is on disk */
	g_ea = letoh32(ino[keep == A ? 1 : 0].e2di_facl);
	__CPROVER_havoc_object(eadata);
	eabuf.b_errs = nondet_bool();
	h = (struct ext2fs_xattr_header *)eadata;
	valid = eabuf.b_errs == 0 && letoh32(h->h_magic) == EXT2_XATTR_MAGIC;
	refs = letoh32(h->h_refcount);
	accepted = g_ea != 0 && !chkrange(g_ea, 1);

	/* pass 4 clears the other one */
	memset(&idesc, 0, sizeof(idesc));
	idesc.id_type = ADDR;
	idesc.id_func = pass4check;
	idesc.id_number = keep == A ? B : A;
	clri(&idesc, "UNREF", 1);

	for (k = 0; k < nkept; k++)
		__CPROVER_assert(testbmap(kept[k]),
		    "clri: a block the other file uses stays allocated");
	if (accepted && valid && refs > 0)
		__CPROVER_assert(letoh32(h->h_refcount) == refs - 1,
		    "clri: h_refcount drops by one");
	else
		__CPROVER_assert(letoh32(h->h_refcount) == refs,
		    "clri: h_refcount unchanged");
	return (0);
}
