/*
 * Harness: pass1() of sbin/fsck_ext2fs/pass1.c (#included) on one group
 * of 64 1024-byte blocks with EXT2F_COMPAT_EXT_ATTR and 13 inodes: 1 to
 * 10 unused (mode 0), 11 to 13 regular files with no data, each with
 * no attribute block or one of two (blocks 20 and 21).  Both attribute
 * blocks have a valid header (h_magic, h_blocks 1) and an arbitrary
 * h_refcount from 0 to 3.  getnextinode() and ginode() serve the
 * inodes, getdatablk() the attribute blocks; reply() gives one
 * arbitrary answer, pfatal() exits when preening, as fsutil.c's does;
 * resetinodebuf(), freeinodebuf(), inodirty() and time() are models,
 * cgoverhead() returns 4, iblock() asserts it is not called.  The
 * reference table has 4 buckets instead of 1024 (EAHASH), so that the
 * two blocks fall in different buckets and the walk stays small.
 *
 * Property: after pass1(), each attribute block's h_refcount is the
 * number of files that use it, as e2fsck 1.47.4 makes it at the end
 * of its pass 1 (PR_1_EXTATTR_REFCOUNT), when fsck was answered yes;
 * otherwise it is unchanged.  A block no file uses is not touched.
 */
#include "cbmc_harness.h"
#define EAHASH	4	/* 1024 buckets ran symex out of memory */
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
#define NINO	13
#define EA0	20

static struct ext2fs_dinode ino[NINO + 1], cache[NINO + 1];
static struct ext2_gd gd[1];
static int g_yes;
static struct bufarea eabuf[2];
static char eadata[2][1024];

int
cgoverhead(int c)
{
	return (4);
}

int
cg_has_sb(int c)
{
	return (1);
}

void
model_resetinodebuf(void)
{
}

void
model_freeinodebuf(void)
{
}

struct ext2fs_dinode *
model_getnextinode(ino_t inumber)
{
	__CPROVER_assert(inumber >= 1 && inumber <= NINO, "getnextinode");
	return (&ino[inumber]);
}

struct ext2fs_dinode *
model_ginode(ino_t inumber)
{
	__CPROVER_assert(inumber >= 1 && inumber <= NINO, "ginode");
	return (&cache[inumber]);
}

void
model_inodirty(void)
{
}

time_t
model_time(time_t *tp)
{
	if (tp != NULL)
		*tp = 1;
	return (1);
}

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

int
model_iblock(struct inodesc *idesc, long ilevel, u_int64_t isize)
{
	__CPROVER_assert(0, "no indirect blocks");
	return (KEEPON);
}

struct bufarea *
model_getdatablk(daddr32_t blkno, long size)
{
	__CPROVER_assert((blkno == EA0 || blkno == EA0 + 1) && size == 1024,
	    "getdatablk: an attribute block");
	eabuf[blkno - EA0].b_un.b_buf = eadata[blkno - EA0];
	eabuf[blkno - EA0].b_flags |= B_INUSE;
	return (&eabuf[blkno - EA0]);
}

int
main(void)
{
	struct ext2fs_xattr_header *h;
	u_int32_t init[2], refs[2];
	ino_t i;
	int k;

	sblock.e2fs.e2fs_rev = E2FS_REV1;
	sblock.e2fs.e2fs_inode_size = 256;
	sblock.e2fs_bsize = 1024;
	sblock.e2fs.e2fs_features_compat = EXT2F_COMPAT_EXT_ATTR;
	sblock.e2fs.e2fs_features_rocompat = EXT2F_ROCOMPAT_LARGE_FILE;
	sblock.e2fs.e2fs_bpg = NBLK;
	sblock.e2fs.e2fs_first_dblock = 1;
	sblock.e2fs.e2fs_ipg = 16;
	sblock.e2fs.e2fs_icount = NINO;
	sblock.e2fs_ncg = 1;
	sblock.e2fs_ngdb = 1;
	sblock.e2fs_itpg = 2;
	gd[0].ext2bgd_b_bitmap = htole32(3);
	gd[0].ext2bgd_i_bitmap = htole32(4);
	gd[0].ext2bgd_i_tables = htole32(5);
	sblock.e2fs_gd = gd;
	maxfsblock = NBLK;
	maxino = NINO;
	blockmap = calloc(howmany(maxfsblock, NBBY), 1);
	statemap = calloc(maxino + 2, 1);
	typemap = calloc(maxino + 1, 1);
	lncntp = calloc(maxino + 1, sizeof(int16_t));
	preen = nondet_bool();
	g_yes = nondet_bool();

	for (k = 0; k < 2; k++) {
		h = (struct ext2fs_xattr_header *)eadata[k];
		h->h_magic = htole32(EXT2_XATTR_MAGIC);
		h->h_blocks = htole32(1);
		init[k] = nondet_uint() % 4;
		h->h_refcount = htole32(init[k]);
		refs[k] = 0;
	}
	for (i = EXT2_FIRSTINO; i <= NINO; i++) {
		ino[i].e2di_mode = htole16(IFREG | 0644);
		ino[i].e2di_nlink = htole16(1);
		k = nondet_uint() % 3;
		if (k < 2) {
			ino[i].e2di_facl = htole32(EA0 + k);
			ino[i].e2di_nblock = htole32(2);
			refs[k]++;
		}
		cache[i] = ino[i];
	}

	pass1();

	for (k = 0; k < 2; k++) {
		h = (struct ext2fs_xattr_header *)eadata[k];
		if (refs[k] != 0 && init[k] != refs[k] && g_yes)
			__CPROVER_assert(letoh32(h->h_refcount) == refs[k],
			    "pass1: h_refcount is the number of users");
		else
			__CPROVER_assert(letoh32(h->h_refcount) == init[k],
			    "pass1: h_refcount unchanged");
	}
	return (0);
}
