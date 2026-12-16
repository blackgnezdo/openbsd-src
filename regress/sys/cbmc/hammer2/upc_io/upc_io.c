/* CBMC: hammer2_upc_io (HAMMER2 port, hammer2_vnops.c) bounds + RMW semantics.
 * The function body is taken verbatim from the port (upc_io_body.inc, made by
 * awk from hammer2_vnops.c). PBUFSIZE is scaled to PBS bytes. */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <limits.h>
#include <errno.h>
#include <stdlib.h>
#ifndef PBS
#define PBS 8
#endif
#define HAMMER2_PBUFSIZE PBS
#define HAMMER2_PBUFMASK (PBS - 1)
#define MAXBSIZE PBS
#define MIN(a,b) ((a) < (b) ? (a) : (b))
typedef long long off_t;
struct vnode { int x; };
struct rwlock { int l; };
typedef struct hammer2_pfs { void *upc; } hammer2_pfs_t;
typedef struct hammer2_inode {
	hammer2_pfs_t *pmp;
	struct rwlock upc_lock;
	struct { uint64_t size; } meta;
} hammer2_inode_t;
static hammer2_inode_t INODE;
#define VTOI(vp) (&INODE)
#define rw_enter_write(l) ((void)0)
#define rw_enter_read(l) ((void)0)
#define rw_exit(l) ((void)0)

#ifndef NBLK
#define NBLK 3
#endif
#define FSZ (NBLK * PBS)		/* file region modelled: 3 blocks */
static unsigned char disk[FSZ + PBS];	/* backing store seen via block_io */
static char *staging;

static char *hammer2_upc_get(void *pool) { return staging; }
static void hammer2_upc_put(void *pool, char *b) { __CPROVER_assert(b == staging, "put same block"); }

/* hammer2_block_io: read = whole PBS block of the file at base (holes/past-EOF are
 * zero on disk in the real code: "strategy code supplies zeros"); write = store. */
static int
hammer2_block_io(struct vnode *vp, off_t base, void *data, int write)
{
	__CPROVER_assert(base >= 0 && (base & (PBS - 1)) == 0, "block_io base aligned");
	__CPROVER_assert(base + PBS <= (off_t)sizeof(disk), "block_io inside modelled file");
	if (write)
		memcpy(disk + base, data, PBS);
	else
		memcpy(data, disk + base, PBS);
	return 0;
}

#include "upc_io_body.inc"

int main(void)
{
	hammer2_pfs_t pmp = { 0 };
	INODE.pmp = &pmp;
	uint64_t size;
	__CPROVER_assume(size <= FSZ);
	INODE.meta.size = size;
	staging = malloc(PBS); __CPROVER_assume(staging);
	/* valid disk content: zero past EOF (the invariant upc_io maintains) */
	for (int i = 0; i < FSZ; i++)
		__CPROVER_assume(i < size || disk[i] == 0);
	off_t off; size_t len;
	int wr;
#ifdef HUGE
	__CPROVER_assume(off >= LLONG_MAX - 3 * PBS || off <= -1);
	__CPROVER_assume(off != 0);
#else
	__CPROVER_assume(off >= -1 && off <= FSZ + 1 && len <= MAXBSIZE + 1);
#endif
	char *buf = malloc(PBS + 1);	/* >= MAXBSIZE bytes; real callers pass len <= MAXBSIZE */
	__CPROVER_assume(buf);
	unsigned char before[FSZ];
	memcpy(before, disk, FSZ);
	char *dst = NULL, *src = NULL;
	char *obj = NULL;
	if (len <= MAXBSIZE) { obj = malloc(len ? len : 1); __CPROVER_assume(obj); }
	else obj = buf;
	int r;
	if (wr) { src = obj; r = hammer2_upc_io(0, off, NULL, src, len); }
	else    { dst = obj; r = hammer2_upc_io(0, off, dst, NULL, len); }
	if (r == 0) {
		/* success => request was inside the file */
		__CPROVER_assert(off >= 0 && len >= 1 && len <= MAXBSIZE && (uint64_t)off + len <= size, "ok only in range");
		if (wr) {
			for (int i = 0; i < FSZ; i++) {
				if (i >= off && i < off + (off_t)len)
					__CPROVER_assert(disk[i] == (unsigned char)src[i - off], "written bytes land");
				else if (i < size)
					__CPROVER_assert(disk[i] == before[i], "other file bytes preserved");
				else
					__CPROVER_assert(disk[i] == 0, "past-EOF stays zero");
			}
		} else {
			for (int i = 0; i < (int)len; i++)
				__CPROVER_assert((unsigned char)dst[i] == before[off + i], "read returns file bytes");
		}
	}
	return 0;
}
