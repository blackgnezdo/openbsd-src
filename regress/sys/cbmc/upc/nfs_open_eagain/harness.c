/*
 * upc/nfs_open_eagain: KASAN finding U5.  open(2) of an NFS file in
 * LOGICAL mode (vfs.nfs.upcenable=1) right after a write of 64K or more
 * fails with EAGAIN.  nfs_open_pages -> nfs_revalidate_pages ->
 * nfs_fetch_data_attrs makes two GETATTRs and discards a reply when
 * v_attrseq moved by more than the RPC's own revocation (+2); replies to
 * the client's own WRITE and COMMIT RPCs, decoded while the GETATTR
 * sleeps, revoke the attribute cache too, so with writeback in flight
 * both attempts fail and the EAGAIN reaches open(2).
 *
 * Real code: nfs_revalidate_pages, nfs_fetch_data_attrs,
 * nfs_match_data_attrs, nfs_match_write_attrs, nfs_save_data_attrs.
 *
 * Models:
 *   nfs_attrcache_invalidate: vn_attr_invalidate's effect on v_attrseq
 *     (vn_attr_setdeadline, vfs_vnops.c): +2 from an even value, stuck
 *     at ULONG_MAX once it gets there.
 *   nfs_getattr_rpc: the server's attributes (size, mtime, ctime), the
 *     reply decoder's own revocation, and, while this client's writeback
 *     is in flight, 0 to 2 more revocations by WRITE/COMMIT replies
 *     decoded during the RPC.  Fails with EIO or not.
 *   uvm_pc_revalidate_begin: succeeds or fails (EBUSY); success saves
 *     the dirty data with PGO_SYNCIO behind UVM_VNODE_RESIZING, so no
 *     writeback of this client is in flight afterwards (by reading:
 *     uvm_pc.c, uvm_pc_flush_locked from revalidate_begin; new output
 *     waits for RESIZING).  commit and abort: no attribute effect.
 *   nfs_attrcache_setexpiry: no body (it only sets a deadline).
 *
 * Inputs: the cached data attributes match the server or not; the
 * write-reply attributes match or not; v_attrseq any even value or
 * saturated; writeback in flight or not; force 0 or 1 (open passes 1).
 *
 * Properties:
 *   O1 nfs_revalidate_pages does not return EAGAIN (open, read entry and
 *      getattr pass it to userland);
 *   O2 on success after a full revalidation, the saved data attributes
 *      are the server's;
 *   O3 success only when the cached attributes match the server's or
 *      after a full revalidation.
 *
 * Expected: VIOLATED (O1) with mutant_prefix_u5, the tree before the
 * fix; VERIFIED on the tree.  Mutant of the fix: mutant_racedok returns
 * success after EAGAIN without revalidating (O3).
 *
 * Not covered: other clients changing the file (more revocations are
 * then possible after the save, and EAGAIN is still returned after two
 * attempts); the stale file handle path beyond its flag; the RPC layer.
 */
#define UPC 1

#include <sys/param.h>
#include <sys/proc.h>
#include <machine/cpu.h>

struct cpu_info h_cpu0;
#undef curcpu
#define curcpu()	(&h_cpu0)
static struct proc P;

#include "nfs_vnops.c"
#include "cbmc_harness.h"

static struct vnode V;
static struct nfsnode N;
static int wb_active;		/* this client's writeback in flight */
static off_t SRV_SIZE;
static struct timespec SRV_MTIME, SRV_CTIME;
static int full;		/* revalidate_begin ran */

static void
seq_bump(void)
{
	u_long s = V.v_attrseq;

	if (s == ULONG_MAX)
		return;
	V.v_attrseq = s == ULONG_MAX - 1 ? ULONG_MAX : s + 2;
}

void
h_attrcache_invalidate(struct nfsnode *np)
{
	seq_bump();
	np->n_attrstamp = 0;
}

int
h_getattr_rpc(void *v)
{
	struct vop_getattr_args *ap = v;
	int extra;

	if (nondet_bool())
		return EIO;
	if (wb_active) {
		extra = nondet_uint() % 3;
		while (extra-- > 0)
			seq_bump();
	}
	memset(ap->a_vap, 0, sizeof(*ap->a_vap));
	ap->a_vap->va_size = SRV_SIZE;
	ap->a_vap->va_mtime = SRV_MTIME;
	ap->a_vap->va_ctime = SRV_CTIME;
	/* nfs_loadattrcache's revocation */
	seq_bump();
	return 0;
}

int
h_revalidate_begin(struct vnode *vp, int flags,
    struct uvm_pc_revalidate *token)
{
	memset(token, 0, sizeof(*token));
	if (nondet_bool())
		return EBUSY;
	wb_active = 0;
	full = 1;
	return 0;
}

void
h_revalidate_commit(struct vnode *vp, struct uvm_pc_revalidate *token,
    off_t newsize)
{
}

void
h_revalidate_abort(struct vnode *vp, struct uvm_pc_revalidate *token)
{
}

/* nfs_open_pages holds v_iolock exclusive (vn_io_enter). */
int
h_held(struct rwlock *rwl)
{
	return 1;
}

int
h_zero(struct vnode *vp)
{
	return 0;
}

int
h_vop_islocked(struct vnode *vp)
{
	return LK_EXCLUSIVE;
}

int
main(void)
{
	u_long seq0;
	int error, force, matched;

	h_cpu0.ci_curproc = &P;
	V.v_ioproc = &P;
	V.v_data = &N;
	V.v_type = VREG;
	N.n_vnode = &V;
	SRV_SIZE = nondet_uint() % (1 << 20);
	SRV_MTIME.tv_sec = nondet_uint() % 4;
	SRV_CTIME.tv_sec = nondet_uint() % 4;
	N.n_data_attrvalid = nondet_bool();
	N.n_data_size = nondet_bool() ? SRV_SIZE : SRV_SIZE + 1;
	N.n_data_mtime.tv_sec = nondet_uint() % 4;
	N.n_data_ctime.tv_sec = nondet_uint() % 4;
	N.n_wcc_valid = nondet_bool();
	N.n_wcc_size = nondet_bool() ? SRV_SIZE : SRV_SIZE + 1;
	N.n_wcc_mtime.tv_sec = nondet_uint() % 4;
	N.n_wcc_ctime.tv_sec = nondet_uint() % 4;
	seq0 = nondet_ulong();
	if (seq0 != ULONG_MAX)
		seq0 &= ~1UL;
	V.v_attrseq = seq0;
	wb_active = nondet_bool();
	force = nondet_bool();

	matched = (N.n_data_attrvalid && N.n_data_size == SRV_SIZE &&
	    timespeccmp(&N.n_data_mtime, &SRV_MTIME, ==) &&
	    timespeccmp(&N.n_data_ctime, &SRV_CTIME, ==)) ||
	    (N.n_wcc_valid && N.n_wcc_size == SRV_SIZE &&
	    timespeccmp(&N.n_wcc_mtime, &SRV_MTIME, ==) &&
	    timespeccmp(&N.n_wcc_ctime, &SRV_CTIME, ==));
	error = nfs_revalidate_pages(&V, NOCRED, NULL, force);

	__CPROVER_assert(error != EAGAIN,
	    "O1: revalidation returns EAGAIN");
	if (error == 0 && full)
		__CPROVER_assert(N.n_data_size == SRV_SIZE &&
		    N.n_size == SRV_SIZE,
		    "O2: saved data attributes are not the server's");
	__CPROVER_assert(error != 0 || full || matched,
	    "O3: success without attributes that match the cache or a "
	    "full revalidation");
	return 0;
}
