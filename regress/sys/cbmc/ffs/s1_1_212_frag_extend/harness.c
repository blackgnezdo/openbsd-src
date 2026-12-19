/*
 * Harness: ffs1_balloc() (ffs_balloc.c #included; FFS2 is defined, as in a
 * kernel with option FFS2, but only UFS1 is run, see Not covered) for a write that starts in a
 * later block of a file whose last block is a fragment: the fragment is
 * extended to a full block (ffs_realloccg hands back the buffer in *bpp)
 * and that buffer is written, synchronously with B_SYNC or with bawrite.
 * Properties (bpp != NULL, the ffs_write case):
 *  - a failed synchronous write of the extended block is returned
 *    (ret == EIO; ffs_alloc, the next step, can only fail with ENOSPC);
 *  - on any error return *bpp is NULL and no buffer is held: the
 *    caller (ffs_write) does not release a buffer on error, and a
 *    pointer to the buffer that bwrite already released is a stale one;
 *  - on success *bpp is the held buffer of the new block.
 * Model: 8 KB blocks, 1 KB frags, last block (0) a fragment of 1..7 KB,
 * write into block 1 or 2 at an arbitrary offset and size; ffs_realloccg
 * replaced (fails with ENOSPC or returns the single held buffer),
 * ffs_alloc replaced (fails with ENOSPC or succeeds), getblk gives the
 * same single buffer; bwrite consumes it and fails with EIO or succeeds,
 * bawrite consumes it; blkpref and uvm_vnp_setsize have no body.
 * Not covered: ffs2_balloc (identical change; CBMC evaluated DIP() wrongly
 * for a UFS2 inode: the union of dinode pointers in struct inode gave a
 * file size and block table that the harness had not set), the indirect block paths, the sync write of indirect
 * blocks (still ignored in ffs_balloc.c), ffs_realloccg itself, quota and
 * the error unwinding of the indirect paths.
 */
#define FFS2 1	/* the kernel is built with option FFS2; nothing else defines it here */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/proc.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include "cbmc_harness.h"

static struct cpu_info g_cpu;
static struct proc g_proc;
#undef curcpu
#define curcpu()	(&g_cpu)

#include "ffs_balloc.c"

unsigned int nondet_uint(void);

static struct buf g_buf;
static int g_held, g_wfail;

int
model_realloccg(struct inode *ip, daddr_t lbprev, daddr_t bpref, int osize,
    int nsize, struct ucred *cred, struct buf **bpp, daddr_t *blknop)
{
	if (nondet_bool())
		return (ENOSPC);
	if (bpp != NULL) {
		__CPROVER_assert(!g_held, "realloccg: previous buffer consumed");
		g_held = 1;
		*bpp = &g_buf;
	}
	*blknop = 1 + nondet_uint() % 1000;
	return (0);
}

int
model_alloc(struct inode *ip, daddr_t lbn, daddr_t bpref, int size,
    struct ucred *cred, daddr_t *bnp)
{
	if (nondet_bool())
		return (ENOSPC);
	*bnp = 1 + nondet_uint() % 1000;
	return (0);
}

struct buf *
model_getblk(struct vnode *vp, daddr_t blkno, int size, int slpflag,
    uint64_t slptimeo)
{
	__CPROVER_assert(!g_held, "getblk: previous buffer consumed");
	g_held = 1;
	return (&g_buf);
}

int
model_bwrite(struct buf *bp)
{
	__CPROVER_assert(bp == &g_buf && g_held, "bwrite of the held buffer");
	g_held = 0;
	if (nondet_bool()) {
		g_wfail = 1;
		return (EIO);
	}
	return (0);
}

void
model_bawrite(struct buf *bp)
{
	__CPROVER_assert(bp == &g_buf && g_held, "bawrite of the held buffer");
	g_held = 0;
}

int
main(void)
{
	static struct inode ip;
	static struct fs fs;
	static struct vnode vp;
	static struct ufs1_dinode d1;
	static struct ufs2_dinode d2;
	static struct ufsmount ump;
	struct buf *bp;
	off_t off;
	int size, flags, ret, ufs2, lbn;

	fs.fs_bsize = 8192;
	fs.fs_fsize = 1024;
	fs.fs_frag = 8;
	fs.fs_bmask = ~(8192 - 1);
	fs.fs_fmask = ~(1024 - 1);
	fs.fs_bshift = 13;
	fs.fs_fshift = 10;
	fs.fs_qbmask = 8192 - 1;
	fs.fs_qfmask = 1024 - 1;
	fs.fs_nindir = 2048;
	fs.fs_ipg = 32;
	ufs2 = 0;	/* UFS1 only, see the header */
	ump.um_fstype = ufs2 ? UM_UFS2 : UM_UFS1;
	ip.i_ump = &ump;
	g_cpu.ci_curproc = &g_proc;
	fs.fs_magic = ufs2 ? FS_UFS2_MAGIC : FS_UFS1_MAGIC;
	ip.i_fs = &fs;
	ip.i_vnode = &vp;
	/* i_din1 and i_din2 are one union member */
	if (ufs2) {
		ip.i_din2 = &d2;
		d2.di_size = 1024 * (1 + nondet_uint() % 7);
	} else {
		ip.i_din1 = &d1;
		d1.di_size = 1024 * (1 + nondet_uint() % 7);
	}

	lbn = 1 + nondet_uint() % 2;
	size = 1 + nondet_uint() % 8192;
	off = (off_t)lbn * 8192 + nondet_uint() % (8193 - size);
	flags = nondet_bool() ? B_SYNC : 0;
	bp = NULL;

	ret = ffs_balloc(&ip, off, size, NULL, flags, &bp);

	__CPROVER_assert(!g_wfail || ret == EIO,
	    "a failed write of the extended fragment is returned");
	if (ret != 0)
		__CPROVER_assert(bp == NULL && !g_held,
		    "error return: no buffer held, no stale buffer pointer");
	else
		__CPROVER_assert(bp == &g_buf && g_held,
		    "success: the buffer of the new block is held");
	return (0);
}
