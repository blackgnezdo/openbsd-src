/*
 * Harness: ffs_balloc() dispatching nondeterministically to both
 * ffs1_balloc() (UM_UFS1) and ffs2_balloc() (UM_UFS2, #define FFS2 1) in
 * ffs_balloc.c (#included) for a write that starts in a later direct block
 * of a file whose last block is a fragment: the fragment is extended to a
 * full block (ffs_realloccg hands back the buffer in *bpp) and that buffer
 * is written, synchronously with B_SYNC (bwrite) or asynchronously with
 * bawrite.
 *
 * Unions become structs (#define union struct before kernel headers) to work
 * around CBMC 6.8's union-of-pointers bug on struct inode's dinode pointer
 * union (ip->i_din1 / ip->i_din2).  The code under test only reads each
 * union member through the member that was written, so behaviour is
 * identical with separate struct fields.
 *
 * Properties (bpp != NULL, the ffs_write case):
 *  - a failed B_SYNC write of the extended fragment returns EIO and stops
 *    allocation before ffs_alloc (ffs_realloccg and ffs_alloc only fail
 *    with ENOSPC here, isolating EIO to the extension write);
 *  - when ffs_realloccg, bwrite (if B_SYNC), and ffs_alloc all succeed,
 *    ffs_balloc returns 0 with *bpp == &g_buf and g_held == 1;
 *  - when !(flags & B_SYNC) and ffs_realloccg succeeds, bawrite consumes
 *    the extended buffer without invoking bwrite or failing on g_wfail;
 *  - when (flags & B_SYNC) and ffs_realloccg succeeds, bwrite consumes the
 *    extended buffer without invoking bawrite;
 *  - on any error return *bpp is NULL and no buffer is held (the caller
 *    ffs_write does not release a buffer on error, so leaving a pointer to
 *    a buffer already released by bwrite would be a use-after-release).
 *
 * Callee models (vs. real kernel outcomes):
 *  - ffs_realloccg: real returns 0 (setting *bpp if non-NULL and *blknop)
 *    or error (ENOSPC, EDQUOT, EIO); model returns ENOSPC or 0 with
 *    *bpp = &g_buf (g_held = 1) and nonzero *blknop;
 *  - ffs_alloc: real returns 0 (setting *bnp) or error (ENOSPC, EDQUOT);
 *    model returns ENOSPC or 0 with nonzero *bnp;
 *  - getblk: real returns a held struct buf * (never NULL with INFSLP);
 *    model asserts !g_held, sets g_held = 1, returns &g_buf;
 *  - bwrite: real consumes bp and returns 0 or I/O error; model asserts
 *    bp == &g_buf && g_held, clears g_held, returns EIO (g_wfail = 1) or 0;
 *  - bawrite: real consumes bp asynchronously (void); model asserts
 *    bp == &g_buf && g_held, clears g_held.
 *  - ffs1_blkpref, ffs2_blkpref, uvm_vnp_setsize: no body (pure block
 *    preference hint and VM size notification; no effect on checked state).
 *
 * Model: 8 KB blocks, 1 KB frags, last block (0) a fragment of 1..7 KB,
 * write into direct block 1 or 2 at an arbitrary offset and size, flags
 * B_SYNC or 0, filesystem type UM_UFS1 or UM_UFS2.
 *
 * Not covered: indirect-block allocation paths (lbn >= NDADDR), the
 * still-ignored bwrite of indirect blocks, ffs_realloccg and ffs_alloc
 * internals, quota (EDQUOT) and indirect-path error unwinding, bpp == NULL
 * callers, B_CLRBUF flag, block/frag sizes other than 8 KB / 1 KB, and
 * bawrite I/O errors (void return).
 */
#include "cbmc_harness.h"
#define FFS2 1	/* build UFS2 (ffs2_balloc) alongside UFS1 (ffs1_balloc) */
#define union struct	/* CBMC 6.8 pointer-union bug on struct inode */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/proc.h>
#include <sys/mount.h>
#include <sys/vnode.h>

static struct cpu_info g_cpu;
static struct proc g_proc;
#undef curcpu
#define curcpu()	(&g_cpu)

#include "ffs_balloc.c"

static struct buf g_buf;
static int g_held, g_wfail;
static int g_realloc_fail, g_alloc_fail, g_alloc_called;
static int g_bwrite_called, g_bawrite_called;

int
model_realloccg(struct inode *ip, daddr_t lbprev, daddr_t bpref, int osize,
    int nsize, struct ucred *cred, struct buf **bpp, daddr_t *blknop)
{
	if (nondet_bool()) {
		g_realloc_fail = 1;
		return (ENOSPC);
	}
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
	g_alloc_called = 1;
	if (nondet_bool()) {
		g_alloc_fail = 1;
		return (ENOSPC);
	}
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
	g_bwrite_called = 1;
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
	g_bawrite_called = 1;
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

	g_held = 0;
	g_wfail = 0;
	g_realloc_fail = 0;
	g_alloc_fail = 0;
	g_alloc_called = 0;
	g_bwrite_called = 0;
	g_bawrite_called = 0;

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
	ufs2 = nondet_bool();
	ump.um_fstype = ufs2 ? UM_UFS2 : UM_UFS1;
	ip.i_ump = &ump;
	g_cpu.ci_curproc = &g_proc;
	fs.fs_magic = ufs2 ? FS_UFS2_MAGIC : FS_UFS1_MAGIC;
	ip.i_fs = &fs;
	ip.i_vnode = &vp;
	ip.i_flag = 0;
	d1.di_db[0] = d1.di_db[1] = d1.di_db[2] = 0;
	d2.di_db[0] = d2.di_db[1] = d2.di_db[2] = 0;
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

	__CPROVER_assert(!g_wfail || (ret == EIO && !g_alloc_called),
	    "failed B_SYNC extension write returns EIO and stops allocation");
	__CPROVER_assert(g_realloc_fail || g_wfail || g_alloc_fail || ret == 0,
	    "successful extension and allocation must return 0");
	__CPROVER_assert(g_realloc_fail || (flags & B_SYNC) ||
	    (g_bawrite_called && !g_bwrite_called && !g_wfail),
	    "async extension uses bawrite without sync write failure");
	__CPROVER_assert(g_realloc_fail || !(flags & B_SYNC) ||
	    (g_bwrite_called && !g_bawrite_called),
	    "sync extension uses bwrite");
	if (ret != 0)
		__CPROVER_assert(bp == NULL && !g_held,
		    "error return: no buffer held, no stale buffer pointer");
	else
		__CPROVER_assert(bp == &g_buf && g_held,
		    "success: the buffer of the new block is held");
	return (0);
}
