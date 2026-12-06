/*
 * Harness: ext2fs_symlink() and ext2fs_create() of
 * sys/ufs/ext2fs/ext2fs_vnops.c (#included), and through them
 * ext2fs_makeinode(); vput() runs ext2fs_inactive().
 *
 * ext2fs_inactive, ext2fs_size, ext2fs_setsize and the three
 * ext2fs_set_?time are verbatim copies from ext2fs_inode.c
 * (check_copies.sh compares them with the tree).
 * That file cannot be #included with ext2fs_vnops.c (ufs/ufs/inode.h
 * has no include guard), and compiled separately it sees other struct
 * types (no sys/specdev.h, no "union struct" below): --replace-calls
 * then refuses the truncate model as "not type-compatible".
 * ext2fs_truncate() is a model: its front is copied verbatim (the
 * length, v_type and short-symlink tests: it returns 0 at once for a
 * vnode that is not VREG, VDIR or VLNK), and truncation to 0 frees
 * e2di_blocks[0] through ext2fs_blkfree, as its loop over the direct
 * blocks does (lbn 0 is the only block written here).
 *
 * The entry points are called through their vop argument structures,
 * so the same harness runs on the file before and after the change of
 * ext2fs_makeinode()'s signature (patch "write a symlink's target
 * before entering its name").  Until that change is in the tree, run it
 * with CBMC_OVERRIDE_DIR set to a directory holding the patched
 * ext2fs_vnops.c; cbmc.sh overrides .c files only, so that copy carries
 * the patched ext2fs_extern.h prototype in place of its #include.
 *
 * Disk model: one inode INO and one data block BLK, each used or free.
 *   - ext2fs_inode_alloc: fails (ENOSPC) or hands back a new locked
 *     vnode with one reference (VFS_VGET) for inode INO, zeroed dinode;
 *   - ext2fs_inode_free / ext2fs_blkfree: mark INO / BLK free;
 *   - vn_rdwr (UIO_WRITE at offset 0 of len bytes, len < bsize, as
 *     ext2fs_write with lbn 0): fails before allocating (ENOSPC, EFBIG
 *     from the rlimit), or allocates BLK into e2di_blocks[0], sets the
 *     size, copies the bytes and returns 0 or, as a partial write
 *     would, an error;
 *   - ext2fs_update: verbatim up to and including the IN_MODIFIED test
 *     (EXT2FS_ITIMES, return if clean, clear IN_MODIFIED); then, for the
 *     new inode, the dinode is copied to odin, which stands for the
 *     inode block on disk or in a delayed-write buffer, and for
 *     waitfor 1 also to odin_sync, which stands for the disk alone.  A synchronous
 *     update (waitfor 1) may instead fail with EIO before the copy (bread
 *     or bwrite failed).  An asynchronous one (waitfor 0) always copies:
 *     a failed bread there is not modelled.  The real code clears
 *     IN_MODIFIED before its bread as well, so that failure would lose
 *     the marks in the kernel too;
 *   - ext2fs_direnter: fails (ENOSPC growing the directory, EIO) or
 *     enters the name;
 *   - vput: drops the reference; at zero VOP_INACTIVE is the real
 *     ext2fs_inactive (which unlocks), otherwise it unlocks;
 *   - cn_pnbuf comes from pool_get(&namei_pool): the common pool
 *     model and --memory-leak-check report a leak or a double free; on
 *     success with SAVESTART the harness frees it as the caller would.
 * The mount is read-write (namei refuses create on a read-only one).
 * A target of 0..TMAX bytes (TMAX >= EXT2_MAXSYMLINKLEN covers short
 * and long); kernel targets are at most MAXPATHLEN - 1 bytes, one block
 * of the smallest ext2 block size, so lbn 0 is the only block written.
 * cn_flags: HASBUF, SAVESTART arbitrary (nfsrv_symlink sets it).
 *
 * Properties on return:
 *   - error: no directory entry, INO and BLK free, cn_pnbuf freed once,
 *     *vpp NULL, the new vnode (if any) unreferenced and unlocked;
 *   - success: the name refers to INO, INO in use with one link;
 *     symlink: the target is the link's content (short: in
 *     e2di_shortlink, no block; long: in BLK, e2di_blocks[0] = BLK)
 *     with size len; create: size 0 and no block; cn_pnbuf freed once
 *     unless SAVESTART; symlink vputs the new vnode, create hands it
 *     back locked and referenced;
 *   - symlink: dvp vput exactly once; an empty target is ENOENT;
 *   - content is followed through one byte j at an arbitrary position
 *     with an arbitrary non-NUL value; the others are 'x' (j = len
 *     follows the NUL);
 *   - vn_rdwr is called on the locked new vnode, typed VLNK, with
 *     IO_NODELOCKED, from the target buffer, which it only reads.
 *
 * Persistence properties (odin is what the disk will hold once the
 * delayed writes are out; odin_sync is what it holds now):
 *   - order: when ext2fs_direnter enters the name, odin_sync already holds the
 *     new inode with one link and its mode; for a symlink also the size
 *     and the target (short: the followed byte in e2di_shortlink; long:
 *     e2di_blocks[0] = BLK).  The long target's data block itself is a
 *     delayed write (vn_rdwr without IO_SYNC); its order with respect to
 *     the directory block is not modelled;
 *   - with ORDER_DATA defined: no synchronous update writes the inode
 *     with e2di_blocks[0] = BLK, since BLK's contents are only a delayed
 *     write.  The patched file fails this (run.sh), the tree before the
 *     patch does not;
 *   - persist: on success, when the call has returned (for symlink after
 *     its vput, so after ext2fs_inactive), odin holds the inode as the
 *     properties above describe it, or the inode is still marked
 *     (IN_ACCESS, IN_CHANGE, IN_UPDATE or IN_MODIFIED), so that a later
 *     ext2fs_update (the syncer's ext2fs_sync) writes it.
 */
#include "cbmc_harness.h"
/*
 * Unions become structs.  CBMC 6.8 reads a non-first member of a pointer
 * union through a pointer (ip->i_e2fs, ip->i_e2din) as an arbitrary
 * value (traces wrote through "invalid_object"); --no-simplify, the
 * other targets' workaround, fails an invariant in lower_byte_update on
 * the dinode writes here.  The code under test reads every union member
 * it uses through the member it was written by, so its behaviour is the
 * same with separate members.
 */
#define union struct
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/stat.h>
#include <sys/vnode.h>
/*
 * IFTOVT and VTTOIF as functions with the values of iftovt_tab and
 * vttoif_tab (kern/vfs_subr.c): a table read at a symbolic index made
 * CBMC 6.8 fail an internal invariant (boolbv_map.cpp width).
 */
static enum vtype
harness_iftovt(int mode)
{
	switch (mode & S_IFMT) {
	case S_IFIFO:	return (VFIFO);
	case S_IFCHR:	return (VCHR);
	case S_IFDIR:	return (VDIR);
	case S_IFBLK:	return (VBLK);
	case S_IFREG:	return (VREG);
	case S_IFLNK:	return (VLNK);
	case S_IFSOCK:	return (VSOCK);
	case S_IFMT:	return (VBAD);
	default:	return (VNON);
	}
}
static int
harness_vttoif(enum vtype t)
{
	switch (t) {
	case VREG:	return (S_IFREG);
	case VDIR:	return (S_IFDIR);
	case VBLK:	return (S_IFBLK);
	case VCHR:	return (S_IFCHR);
	case VLNK:	return (S_IFLNK);
	case VSOCK:	return (S_IFSOCK);
	case VFIFO:	return (S_IFIFO);
	case VBAD:	return (S_IFMT);
	default:	return (0);
	}
}
#undef IFTOVT
#define IFTOVT(mode)	harness_iftovt(mode)
#undef VTTOIF
#define VTTOIF(indx)	harness_vttoif(indx)
/* curproc is only passed to vn_rdwr, a model here: no per-CPU data */
static struct proc	 harness_proc;
#undef curproc
#define curproc		(&harness_proc)
#include "ext2fs_vnops.c"


#ifndef TMAX
#define TMAX	61		/* 0..59 short, 60 and 61 long */
#endif
#define INO	12
#define BLK	100
#define BSIZE	1024

int prtactive;

static struct m_ext2fs	 fs;
static struct mount	 mnt;
static struct vnode	 dvn, tvn;
static struct inode	 dino, tino;
static struct ext2fs_dinode ddin, tdin;
static struct componentname cn;
static struct ucred	 cred;
struct pool		 namei_pool;
/* TMAX 'x' bytes; the followed byte j and the NUL are set in main */
static char		 tbuf[TMAX + 1] =
    "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx";

static int	 inode_used, block_used, dirent, dirent_ino;
static int	 dvp_vputs, tvp_alloced;
static int	 tvp_locked, tvp_refs;
static char	 diskblk[TMAX];
static int	 diskblk_len;
static struct ext2fs_dinode odin;	/* INO's dinode as last written */
static int	 odin_written;
/* the same, as last written by a synchronous update that succeeded */
static struct ext2fs_dinode odin_sync;
static int	 odin_sync_written;
static int	 h_symlink, h_len, h_j;	/* main's choices, for the models */

/* d holds the new inode as it must be once its name exists */
static int
din_complete(const struct ext2fs_dinode *d, int written)
{
	if (!written || d->e2di_nlink != 1 ||
	    d->e2di_mode != tdin.e2di_mode)
		return (0);
	if (!h_symlink)
		return (1);
	if (d->e2di_size != h_len)
		return (0);
	if (h_len < EXT2_MAXSYMLINKLEN)
		return (h_j >= h_len ||
		    ((const char *)d->e2di_shortlink)[h_j] == tbuf[h_j]);
	return (letoh32(d->e2di_blocks[0]) == BLK);
}

static int
odin_complete(void)
{
	return (din_complete(&odin, odin_written));
}

/* ---- verbatim from ext2fs_inode.c ---- */
u_int64_t
ext2fs_size(struct inode *ip)
{
	u_int64_t size = ip->i_e2fs_size;

	if ((ip->i_e2fs_mode & IFMT) == IFREG)
		size |= (u_int64_t)ip->i_e2fs_size_hi << 32;

	return (size);
}

int
ext2fs_setsize(struct inode *ip, u_int64_t size)
{
	struct m_ext2fs *fs = ip->i_e2fs;

	if (size <= fs->e2fs_maxfilesize) {
		/* If HUGE_FILEs are off, e2fs_maxfilesize will protect us. */
		if ((ip->i_e2fs_mode & IFMT) == IFREG || ip->i_e2fs_mode == 0)
			ip->i_e2fs_size_hi = size >> 32;

		ip->i_e2fs_size = size;
		return (0);
	}

	/* Linux automagically upgrades to REV1 here! */
	if (fs->e2fs.e2fs_rev <= E2FS_REV0)
		return (EFBIG);

	if (!(fs->e2fs.e2fs_features_rocompat & EXT2F_ROCOMPAT_LARGE_FILE)) {
		fs->e2fs.e2fs_features_rocompat |= EXT2F_ROCOMPAT_LARGE_FILE;
		fs->e2fs_fmod = 1;
	}
	return (EFBIG);
}

int
ext2fs_inactive(void *v)
{
	struct vop_inactive_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct inode *ip = VTOI(vp);
	struct timespec ts;
	int error = 0;
#ifdef DIAGNOSTIC
	extern int prtactive;

	if (prtactive && vp->v_usecount != 0)
		vprint("ext2fs_inactive: pushing active", vp);
#endif

	/* Get rid of inodes related to stale file handles. */
	if (ip->i_e2din == NULL || ip->i_e2fs_mode == 0 || ip->i_e2fs_dtime)
		goto out;

	error = 0;
	if (ip->i_e2fs_nlink == 0 && (vp->v_mount->mnt_flag & MNT_RDONLY) == 0) {
		if (ext2fs_size(ip) != 0) {
			error = ext2fs_truncate(ip, (off_t)0, 0, NOCRED);
		}
		getnanotime(&ts);
		ip->i_e2fs_dtime = ts.tv_sec;
		ip->i_flag |= IN_CHANGE | IN_UPDATE;
		ext2fs_inode_free(ip, ip->i_number, ip->i_e2fs_mode);
	}
	if (ip->i_flag & (IN_ACCESS | IN_CHANGE | IN_MODIFIED | IN_UPDATE)) {
		ext2fs_update(ip, 0);
	}
out:
	VOP_UNLOCK(vp);
	/*
	 * If we are done with the inode, reclaim it
	 * so that it can be reused immediately.
	 */
	if (ip->i_e2din == NULL || ip->i_e2fs_dtime != 0)
		vrecycle(vp, ap->a_p);
	return (error);
}
void
ext2fs_set_atime(struct inode *ip, struct timespec *ts)
{
	ip->i_e2fs_atime = ts->tv_sec;
	if (EXT2_DINODE_HASATTR(ip->i_e2fs, e2di_x_atime)) {
		ip->i_e2fs_x_atime = (ts->tv_sec - (int32_t)ts->tv_sec) >> 32;
		ip->i_e2fs_x_atime &= EXT2_TIME_EPOCH_MASK;
		ip->i_e2fs_x_atime |= ts->tv_nsec << EXT2_TIME_EXTRA_BITS;
	}
}

void
ext2fs_set_mtime(struct inode *ip, struct timespec *ts)
{
	ip->i_e2fs_mtime = ts->tv_sec;
	if (EXT2_DINODE_HASATTR(ip->i_e2fs, e2di_x_mtime)) {
		ip->i_e2fs_x_mtime = (ts->tv_sec - (int32_t)ts->tv_sec) >> 32;
		ip->i_e2fs_x_mtime &= EXT2_TIME_EPOCH_MASK;
		ip->i_e2fs_x_mtime |= ts->tv_nsec << EXT2_TIME_EXTRA_BITS;
	}
}

void
ext2fs_set_ctime(struct inode *ip, struct timespec *ts)
{
	ip->i_e2fs_ctime = ts->tv_sec;
	if (EXT2_DINODE_HASATTR(ip->i_e2fs, e2di_x_ctime)) {
		ip->i_e2fs_x_ctime = (ts->tv_sec - (int32_t)ts->tv_sec) >> 32;
		ip->i_e2fs_x_ctime &= EXT2_TIME_EPOCH_MASK;
		ip->i_e2fs_x_ctime |= ts->tv_nsec << EXT2_TIME_EXTRA_BITS;
	}
}

/* ---- end of the copies ---- */

int
ext2fs_update(struct inode *ip, int waitfor)
{
	/* verbatim from ext2fs_update() */
	if (ITOV(ip)->v_mount->mnt_flag & MNT_RDONLY)
		return (0);
	EXT2FS_ITIMES(ip);
	if ((ip->i_flag & IN_MODIFIED) == 0)
		return (0);
	ip->i_flag &= ~IN_MODIFIED;
	/* model: bread, e2fs_isave into the buffer, bwrite or bdwrite */
	if (waitfor && nondet_bool())
		return (EIO);
	if (ip == &tino) {
		odin = tdin;
		odin_written = 1;
#ifdef ORDER_DATA
		/*
		 * BLK's contents are only ever a delayed write here: the
		 * vn_rdwr model asserts that IO_SYNC is not set.
		 */
		__CPROVER_assert(!waitfor ||
		    letoh32(tdin.e2di_blocks[0]) != BLK,
		    "order: a block's contents are on disk before the inode "
		    "that points at it");
#endif
		if (waitfor) {
			odin_sync = tdin;
			odin_sync_written = 1;
		}
	}
	return (0);
}

int
model_ext2fs_truncate(struct inode *oip, off_t length, int flags,
    struct ucred *cred)
{
	struct vnode *ovp = ITOV(oip);
	u_int32_t bn;

	/* verbatim from ext2fs_truncate() */
	if (length < 0)
		return (EINVAL);

	if (ovp->v_type != VREG &&
	    ovp->v_type != VDIR &&
	    ovp->v_type != VLNK)
		return (0);

	if (ovp->v_type == VLNK && ext2fs_size(oip) < EXT2_MAXSYMLINKLEN) {
#ifdef DIAGNOSTIC
		if (length != 0)
			panic("ext2fs_truncate: partial truncate of symlink");
#endif
		memset(&oip->i_e2din->e2di_shortlink, 0, ext2fs_size(oip));
		(void)ext2fs_setsize(oip, 0);
		oip->i_flag |= IN_CHANGE | IN_UPDATE;
		return (ext2fs_update(oip, 1));
	}

	if (ext2fs_size(oip) == length) {
		oip->i_flag |= IN_CHANGE | IN_UPDATE;
		return (ext2fs_update(oip, 0));
	}
	/*
	 * Model: truncation to 0.  The only block a file gets here is
	 * lbn 0 (vn_rdwr below), so freeing e2di_blocks[0] is what the
	 * real code's loop over the direct blocks does.  (A loop over all
	 * of them costs minutes per iteration under --no-simplify.)
	 */
	__CPROVER_assert(length == 0, "truncate model: length 0");
	bn = letoh32(oip->i_e2fs_blocks[0]);
	if (bn != 0) {
		oip->i_e2fs_blocks[0] = 0;
		ext2fs_blkfree(oip, bn);
	}
	(void)ext2fs_setsize(oip, 0);
	oip->i_e2fs_nblock = 0;
	oip->i_flag |= IN_CHANGE;
	return (nondet_bool() ? EIO : 0);	/* allerror */
}

int
ext2fs_inode_alloc(struct inode *pip, mode_t mode, struct ucred *cr,
    struct vnode **vpp)
{
	__CPROVER_assert(pip == &dino, "inode_alloc: parent is dvp");
	if (nondet_bool())
		return (ENOSPC);
	__CPROVER_assert(!inode_used, "inode_alloc: INO was free");
	inode_used = 1;
	tvp_alloced = 1;
	tvn.v_data = &tino;
	tvn.v_mount = &mnt;
	tvn.v_type = VNON;
	tino.i_vnode = &tvn;
	tino.i_e2fs = &fs;
	tino.i_e2din = &tdin;
	tino.i_number = INO;
	tvp_locked = 1;
	tvp_refs = 1;
	*vpp = &tvn;
	return (0);
}

void
ext2fs_inode_free(struct inode *pip, ufsino_t ino, mode_t mode)
{
	__CPROVER_assert(ino == INO && inode_used, "inode_free: INO in use");
	inode_used = 0;
}

void
ext2fs_blkfree(struct inode *ip, u_int32_t bn)
{
	__CPROVER_assert(bn == BLK && block_used, "blkfree: BLK in use");
	block_used = 0;
}

int
ext2fs_direnter(struct inode *ip, struct vnode *dvp, struct componentname *cnp)
{
	__CPROVER_assert(dvp == &dvn && cnp == &cn, "direnter: dvp, cnp");
	__CPROVER_assert(tvp_locked, "direnter: new vnode locked");
	if (nondet_bool())
		return (nondet_bool() ? ENOSPC : EIO);
	/* "on disk": written by a synchronous update, not a delayed one */
	__CPROVER_assert(odin_sync_written && odin_sync.e2di_nlink == 1 &&
	    odin_sync.e2di_mode == tdin.e2di_mode,
	    "order: the inode is on disk before its name");
	__CPROVER_assert(din_complete(&odin_sync, odin_sync_written),
	    "order: the inode and a symlink's target are on disk before its name");
	dirent = 1;
	dirent_ino = ip->i_number;
	return (0);
}

int
vn_rdwr(enum uio_rw rw, struct vnode *vp, caddr_t base, int len,
    off_t offset, enum uio_seg segflg, int ioflg, struct ucred *cr,
    size_t *aresid, struct proc *p)
{
	__CPROVER_assert(rw == UIO_WRITE && vp == &tvn && offset == 0 &&
	    segflg == UIO_SYSSPACE && aresid == NULL,
	    "vn_rdwr: write of the new vnode from offset 0");
	__CPROVER_assert(ioflg == IO_NODELOCKED && tvp_locked,
	    "vn_rdwr: IO_NODELOCKED on a locked vnode");
	__CPROVER_assert(vp->v_type == VLNK, "vn_rdwr: vnode is VLNK");
	__CPROVER_assert(base == tbuf && len >= 0 && len <= TMAX,
	    "vn_rdwr: from the target buffer");
	if (nondet_bool())
		return (nondet_bool() ? ENOSPC : EFBIG);
	/* ext2fs_write, lbn 0: ext2fs_buf_alloc, ext2fs_setsize, uiomove */
	__CPROVER_assert(!block_used, "vn_rdwr: BLK was free");
	block_used = 1;
	tino.i_e2fs_blocks[0] = htole32(BLK);
	tino.i_e2fs_nblock += btodb(BSIZE);
	(void)ext2fs_setsize(&tino, len);
	memcpy(diskblk, base, len);
	diskblk_len = len;
	tino.i_flag |= IN_CHANGE | IN_UPDATE;
	return (nondet_bool() ? EIO : 0);
}

int
VOP_UNLOCK(struct vnode *vp)
{
	if (vp == &tvn) {
		__CPROVER_assert(tvp_locked, "unlock: new vnode was locked");
		tvp_locked = 0;
	}
	return (0);
}

void
vput(struct vnode *vp)
{
	struct vop_inactive_args a;

	if (vp == &dvn) {
		dvp_vputs++;
		return;
	}
	__CPROVER_assert(vp == &tvn && tvp_refs > 0 && tvp_locked,
	    "vput: a locked, referenced vnode");
	if (--tvp_refs == 0) {
		a.a_vp = vp;
		a.a_p = curproc;
		(void)ext2fs_inactive(&a);
	} else
		VOP_UNLOCK(vp);
}

void
getnanotime(struct timespec *ts)
{
	ts->tv_sec = 1700000000;
	ts->tv_nsec = 0;
}

int
main(void)
{
	struct vnode *vp = NULL;
	struct vattr va;
	struct vop_symlink_args sa;
	struct vop_create_args ca;
	int symlink, error, len, j, savestart;
	char tbuf0j;

	fs.e2fs_bsize = BSIZE;
	fs.e2fs_bshift = 10;
	fs.e2fs_qbmask = BSIZE - 1;
	fs.e2fs_bmask = ~(BSIZE - 1);
	fs.e2fs_fsbtodb = 1;
	fs.e2fs_maxfilesize = 0x7fffffff;
	mnt.mnt_flag = 0;
	dvn.v_data = &dino;
	dvn.v_mount = &mnt;
	dvn.v_type = VDIR;
	dino.i_vnode = &dvn;
	dino.i_e2fs = &fs;
	dino.i_e2din = &ddin;
	savestart = nondet_bool();
	cn.cn_flags = HASBUF | (savestart ? SAVESTART : 0);
	namei_pool.pr_size = MAXPATHLEN;
	cn.cn_pnbuf = pool_get(&namei_pool, PR_WAITOK);
	cn.cn_cred = &cred;
	va.va_mode = nondet_uint() & ALLPERMS;
	va.va_type = VREG;

#ifdef TLEN
	len = TLEN;
#else
	len = nondet_uint() & 63;
	if (len > TMAX)
		len = TMAX;
#endif
	j = nondet_uint() & 63;
	if (j > len)
		j = len;
	tbuf[len] = '\0';
	if (j < len) {
		tbuf[j] = nondet_char();	/* the byte followed */
		if (tbuf[j] == '\0')
			tbuf[j] = 'y';
	}
	tbuf0j = tbuf[j];

	symlink = nondet_bool();
	h_symlink = symlink;
	h_len = len;
	h_j = j;
	if (symlink) {
		sa.a_dvp = &dvn;
		sa.a_vpp = &vp;
		sa.a_cnp = &cn;
		sa.a_vap = &va;
		sa.a_target = tbuf;
		error = ext2fs_symlink(&sa);
		__CPROVER_assert(dvp_vputs == 1, "symlink: dvp vput once");
		if (len == 0)
			__CPROVER_assert(error == ENOENT && !tvp_alloced,
			    "symlink: empty target is ENOENT, no inode");
	} else {
		ca.a_dvp = &dvn;
		ca.a_vpp = &vp;
		ca.a_cnp = &cn;
		ca.a_vap = &va;
		error = ext2fs_create(&ca);
		__CPROVER_assert(dvp_vputs == 0, "create: dvp left to caller");
	}

	/* one arbitrary byte of the target stands for all of them */
	__CPROVER_assert(tbuf[j] == tbuf0j, "target unchanged");

	if (error != 0) {
		__CPROVER_assert(!dirent, "error: no directory entry");
		__CPROVER_assert(!inode_used, "error: inode freed");
		__CPROVER_assert(!block_used, "error: block freed");
		__CPROVER_assert(vp == NULL, "error: *vpp is NULL");
		__CPROVER_assert(tvp_refs == 0 && !tvp_locked,
		    "error: new vnode released");
		return (0);
	}
	__CPROVER_assert(dirent && dirent_ino == INO && inode_used,
	    "success: the name refers to the new inode");
	__CPROVER_assert(tdin.e2di_nlink == 1, "success: one link");
	if (savestart)		/* the caller's (nfsrv_symlink) */
		pool_put(&namei_pool, cn.cn_pnbuf);
	__CPROVER_assert(vp == &tvn, "success: *vpp is the new vnode");
	__CPROVER_assert(odin_complete() || (tino.i_flag &
	    (IN_ACCESS | IN_CHANGE | IN_UPDATE | IN_MODIFIED)) != 0,
	    "persist: on disk as returned, or still marked for the syncer");
	if (!symlink) {
		__CPROVER_assert(tvp_refs == 1 && tvp_locked,
		    "create: new vnode handed back locked");
		__CPROVER_assert(tdin.e2di_size == 0 && !block_used,
		    "create: empty, no block");
		__CPROVER_assert((tdin.e2di_mode & IFMT) == IFREG,
		    "create: regular file");
		return (0);
	}
	__CPROVER_assert(tvp_refs == 0 && !tvp_locked,
	    "symlink: new vnode vput");
	__CPROVER_assert((tdin.e2di_mode & IFMT) == IFLNK, "symlink: IFLNK");
	__CPROVER_assert(tdin.e2di_size == len, "symlink: size is len");
	if (len < EXT2_MAXSYMLINKLEN) {
		__CPROVER_assert(!block_used, "short symlink: no block");
		if (j < len)
			__CPROVER_assert(
			    ((char *)tdin.e2di_shortlink)[j] == tbuf[j],
			    "short symlink: target in the inode");
	} else {
		__CPROVER_assert(block_used &&
		    letoh32(tdin.e2di_blocks[0]) == BLK,
		    "long symlink: target block in the inode");
		__CPROVER_assert(diskblk_len == len, "long symlink: length");
		if (j < len)
			__CPROVER_assert(diskblk[j] == tbuf[j],
			    "long symlink: target in the block");
	}
	return (0);
}
