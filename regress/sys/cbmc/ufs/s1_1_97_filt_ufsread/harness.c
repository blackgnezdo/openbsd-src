/*
 * Harness: filt_ufsread() of sys/ufs/ufs/ufs_vnops.c (patch 1.97).
 *
 * A read knote on a vnode whose v_data is either an inode or NULL (vclean
 * has reclaimed it: the knote stays registered until its pending event is
 * consumed), evaluated with an arbitrary hint (NOTE_REVOKE or the 0 of a
 * kevent re-add/modify).  Properties: no dereference of the NULL v_data
 * (CBMC null pointer check), and a reclaimed vnode yields EOF: returns 1
 * with EV_EOF and EV_ONESHOT set in kn_flags.
 * Model: UFS1 inode with an arbitrary size and file offset, arbitrary
 * kn_sfflags/kn_flags/kn_data.  Not covered: the kqueue locking around
 * the call, EXT2FS inodes (a different branch on a live inode, which is
 * not what the patch changes), FFS2.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/event.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <ufs/ufs/quota.h>
#include <ufs/ufs/inode.h>
#include <ufs/ufs/dinode.h>
#include <ufs/ufs/ufsmount.h>
#include <ufs/ufs/ufs_extern.h>
#include "cbmc_harness.h"

int
main(void)
{
	static struct knote kn;
	static struct vnode vn;
	static struct inode ino;
	static struct ufs1_dinode din;
	static struct ufsmount ump;
	static struct file fp;
	long hint;
	int reclaimed, r;

	ump.um_fstype = UM_UFS1;
	din.di_size = nondet_ulong();
	ino.i_vnode = &vn;
	ino.i_ump = &ump;
	ino.i_din1 = &din;
	reclaimed = nondet_int() != 0;
	vn.v_data = reclaimed ? NULL : &ino;
	vn.v_tag = VT_UFS;
	fp.f_offset = nondet_long();
	kn.kn_fp = &fp;
	kn.kn_hook = &vn;
	kn.kn_sfflags = nondet_uint();
	kn.kn_flags = nondet_int();
	kn.kn_data = nondet_long();
	hint = nondet_int() ? NOTE_REVOKE : 0;

	r = filt_ufsread(&kn, hint);

	if (reclaimed) {
		__CPROVER_assert(r == 1 && (kn.kn_flags & EV_EOF) &&
		    (kn.kn_flags & EV_ONESHOT),
		    "filt_ufsread: reclaimed vnode gives EOF and one-shot");
	}
	return (0);
}
