/*
 * P3: pwrite(2) whose source is a mapping of the same file range.
 * Claimed regression of commit b6e22099b: ffs_write frees the clean source
 * page (uvm_vnp_uncache_range, before uiomove); uiomove's copyin then
 * faults on the source address; the fault needs the vnode lock that the
 * write holds, fails, copyin fails, and ffs_write zeroes the block.
 *
 * Real code (the patched files under CBMC_OVERRIDE_DIR, the tree's
 * otherwise): ffs_write, uvm_vnp_uncache_range or uvm_vnp_uncache,
 * uvn_free_clean, then for the fault uvn_get (both its PGO_LOCKED and its
 * synchronous step), uvn_io, vn_lock (kern/vfs_vnops.c) and ufs_lock
 * (ufs/ufs/ufs_vnops.c), which is what VOP_LOCK reaches (ffs_vnops.c:86).
 *
 * Models (harness, not kernel):
 *  - the copyin of the source is the hook of ffsmodel.h's uiomove: it runs
 *    the part of uvm_fault that matters, fault_copyin() below, copied from
 *    uvm_fault.c: uvm_fault_lower_lookup (1195-1207, the PGO_LOCKED
 *    pgo_get; a resident, not busy page needs no I/O: 1378-1383) and
 *    uvm_fault_lower_io (1587-1621: the synchronous pgo_get; any result
 *    but VM_PAGER_OK or VM_PAGER_AGAIN returns EIO).  The object lock is
 *    a write lock throughout (the fault takes it as a reader first and
 *    upgrades, 1259-1280).  The rest of uvm_fault (map locking, amaps,
 *    pmap_enter) is not run.  EIO from uvm_fault makes the kernel
 *    page-fault handler (arch/amd64/amd64/trap.c:285-300) jump to the
 *    onfault address of copyin, which returns EFAULT: modelled as the
 *    hook returning EFAULT, without the partial copy.
 *  - VOP_LOCK is vnode_if.c's wrapper (not in the tree: generated) written
 *    out: it calls vop_lock of ffs, ufs_lock.  rrw_enter (kern/
 *    kern_rwlock.c:597-621) is replaced by a model that has the one
 *    outcome the case needs: the lock's owner is the caller (the write
 *    took it in vn_write, kern/vfs_vnops.c:410, and holds it to the end of
 *    VOP_WRITE) and RW_RECURSEFAIL is set: EDEADLK (kern_rwlock.c:611).
 *    The owner field is the caller's id 1 (uvmsched.h's R); rw_self() is
 *    not run.
 *  - VOP_READ is never reached (vn_lock fails first); uvm_pagermapin
 *    always succeeds (model.h).
 *
 * State: the uvn is valid, with 1 or 2 references (the mapping's), each of
 * the two pages resident (clean, idle, not wired, not modified, maybe
 * mapped) or not, one block (8192 = 2 pages) written at off0 for n0 bytes.
 * The source of the copy is the mapping at file offset src0: the copy
 * reads the page that contains src0 first (src0 in [0, 8192)); a source
 * that starts in the written range and not in the same page as the
 * destination is included.  Which page that is, and whether it is
 * resident, are nondet.
 *
 * Properties:
 *   P3 regress: if the first source page was resident and unbusy when
 *      pwrite was called, the copy of the source does not fail.
 *   P3 zero: if the source page was resident and the write fails, the
 *      bytes of the buffer that it was to overwrite are as they were
 *      (nothing zeroed): checked on one tracked
 *      byte of the range, trk_val (fbdata[trk]), initially OLD, set to NEW by a
 *      successful copy.  ffs_write's memset on a failed copy (ffs_vnops.c:
 *      370-371, only when B_CLRBUF is not set: a whole block) zeroes it.
 *   (The failure's cause, vn_lock's EDEADLK, is src_failed in the model.)
 * A source page that was not resident fails in the same way on the tree
 * and on the patched code (the "stopgap" comment in uvn_io): the
 * assertions are conditional on the page having been resident, and the
 * non-resident case is not asserted either way.
 *
 * Not covered: the page being faulted while another thread holds the
 * object lock, a source that spans both pages with the second one's
 * fault failing after the first copied (partial copy), a mapping with its
 * own COW anon, pwritev, more than one block, an extending write, NFS,
 * msdosfs and ext2fs (the same call pattern, other code), the pager map
 * full.
 */
#include "cbmc_harness.h"

#include <sys/mutex.h>
#undef MUTEX_ASSERT_LOCKED
#define MUTEX_ASSERT_LOCKED(mtx)					\
	__CPROVER_assert((mtx)->mtx_owner != 0, "MUTEX_ASSERT_LOCKED")

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include "vnode.h"		/* staged: the override dir's, with the prototype */
#include "ffs_vnops.c"
#include <uvm/uvm.h>
#include "uvm_vnode.h"		/* staged copy: the override dir's header */
#include "uvm_vnode.c"

#define ENV_NTHR	0
#define ENV_FINISH	1
static int env_enabled(int t) { return 0; }
static void env_step(int t) { }
static int env_done(int t) { return 1; }
#include "../uncache_range_safety/uvmsched.h"
#include "../uncache_range_safety/model.h"
#include "../uncache_range_safety/ffsmodel.h"

#define OLD	0xaa
#define NEW	0xbb

static struct uvm_vnode uvn;
static struct rwlock vmobjlock;
struct mutex vnode_mtx;
int rebooting;
static off_t src0, trk;
static int trk_val;		/* ghost: the byte of the buffer at file offset trk */
static int src_res0, src_failed;

#include "../uncache_range_safety/vn_lock.inc"
#include "../uncache_range_safety/ufs_lock.inc"

/*
 * replace: memset, __builtin_memset (the call ffs_write compiles to), bzero and
 * explicit_bzero:model_memset (the last two are not asserted: other pointers
 * are left alone).  The one byte followed through the buffer
 * is trk_val (a memset of 8192 bytes at a symbolic offset and length was
 * 9 million SAT variables).  Every memset of the target is ffs_write's
 * (the harness makes none); any other pointer is left alone.
 */
void *
model_memset(void *p, int c, size_t n)
{
	unsigned long q = (unsigned long)p, base = (unsigned long)fbdata;

	if (q >= base && q + n <= base + sizeof(fbdata)) {
		off_t o = q - base;

		if (trk >= o && trk < o + (off_t)n)
			trk_val = c;
	}
	return p;
}

/* VOP_LOCK as the generated vnode_if.c writes it, ffs's vop_lock inlined */
int
VOP_LOCK(struct vnode *vp, int flags)
{
	struct vop_lock_args a;

	a.a_vp = vp;
	a.a_flags = flags;
	return ufs_lock(&a);
}

/* replace: rrw_enter:model_rrw_enter */
int
model_rrw_enter(struct rrwlock *rrwl, int flags)
{
	__CPROVER_assert(rrwl == &fip.i_lock && (flags & RW_RECURSEFAIL) != 0 &&
	    (flags & RW_NOSLEEP) != 0, "harness: the one lock, LK_RECURSEFAIL|LK_NOWAIT");
	if (rrwl->rrwl_lock.rwl_owner == 1) {		/* rw_self() */
		if (flags & RW_RECURSEFAIL) {
			src_failed = 1;		/* the failure of P3 eio */
			return (EDEADLK);
		}
		rrwl->rrwl_wcnt++;
		return (0);
	}
	__CPROVER_assert(0, "harness: lock owned by someone else");
	return 0;
}

/* uvm_fault.c, the part that matters for one page of the source */
static int
fault_copyin(int sp)
{
	struct vm_page *pg;
	int gotpages, result;
	voff_t uoff = (voff_t)sp * PAGE_SIZE;

	/* uvm_fault_lower_lookup, uvm_fault.c:1195-1207 */
	rw_enter(uvn.u_obj.vmobjlock, RW_WRITE);
	pg = NULL;
	gotpages = 1;
	(void)uvn_get(&uvn.u_obj, uoff, &pg, &gotpages, 0, PROT_READ, 0,
	    PGO_LOCKED);
	if (gotpages != 0 && pg != NULL) {
		/* uobjpage found: no I/O (uvm_fault.c:1378-1383) */
		__CPROVER_assert((pg->pg_flags & PG_BUSY) == 0, "fault: unbusy");
		rw_exit(uvn.u_obj.vmobjlock);
		return 0;
	}
	/* uvm_fault_lower_io, uvm_fault.c:1597-1625 */
	gotpages = 1;
	pg = NULL;
	result = uvn_get(&uvn.u_obj, uoff, &pg, &gotpages, 0, PROT_READ, 0,
	    PGO_SYNCIO);
	if (result != VM_PAGER_OK) {
		__CPROVER_assert(result != VM_PAGER_PEND, "fault: not PEND");
		if (result == VM_PAGER_AGAIN)
			return 0;	/* ERESTART: the fault is retried */
		return EFAULT;		/* EIO, then trap.c onfault */
	}
	__CPROVER_assert(0, "harness: the page was read: VOP_READ is not modelled");
	return 0;
}

static int
uiomove_hook(off_t lo, size_t n)
{
	int error;

	/* the uncache has run: pages the fault frees are not 'idle' frees */
	free_idle_check = 0;
	error = fault_copyin(src0 >> PAGE_SHIFT);
	if (error == 0 && trk >= lo && trk < lo + (off_t)n)
		trk_val = NEW;
	return error;
}

int
main(void)
{
	int i, ret, src_page_ok;
	unsigned vsel;

	free_idle_check = 1;
	off0 = nondet_uint() % 8192;
	n0 = 1 + nondet_uint() % (8192 - off0);
	src0 = nondet_uint() % 8192;
	trk = off0 + nondet_uint() % n0;
	ffs_setup(off0, n0);
	trk_val = OLD;

	uvn.u_obj.vmobjlock = &vmobjlock;
	uvn.u_vnode = &fvp;
	uvn.u_obj.uo_refs = 1 + (nondet_uint() & 1);
	uvn.u_flags = UVM_VNODE_VALID | ((nondet_uint() & 1) ?
	    UVM_VNODE_CANPERSIST : 0);
	uvn.u_size = 2 * PAGE_SIZE;
	fvp.v_uvm = &uvn;
	/* the write holds the vnode lock (vn_write: vn_lock(LK_EXCLUSIVE)) */
	fip.i_lock.rrwl_lock.rwl_owner = 1;
	fip.i_lock.rrwl_wcnt = 1;
	for (i = 0; i < NPG; i++) {
		pgs[i] = NULL;
		pgmod[i] = 0;
		pgmapped[i] = nondet_uint() & 1;
		pgver[i] = 1;
		blk_new[i] = 0;
		if (!(nondet_uint() & 1))
			continue;
		pgs[i] = CBMC_NEW(struct vm_page);
		pgs[i]->uobject = &uvn.u_obj;
		pgs[i]->offset = (voff_t)i * PAGE_SIZE;
		pgs[i]->pg_flags = PG_CLEAN | ((nondet_uint() & 1) ?
		    PQ_ACTIVE : 0);
	}
	src_res0 = pgs[src0 >> PAGE_SHIFT] != NULL;
	src_page_ok = src_res0;

	ret = ffs_write(&fap);

	if (src_page_ok)
		__CPROVER_assert(!src_failed && uiomove_calls == 1,
		    "P3 regress: the copy of a resident source page does not fail");
	if (ret == 0)
		__CPROVER_assert(trk_val == NEW,
		    "harness: a successful write copied the byte");
	else if (src_page_ok)
		__CPROVER_assert(trk_val == OLD,
		    "P3 zero: a failed write leaves the buffer's old bytes");
	return 0;
}
