/*
 * uvm/fault_objref_uvn: uvm/fault_objref with the real lower fault path
 * and the real vnode pager.  uvm_fault() keeps the object of the entry
 * it faults on alive while another thread unmaps the entry and drops
 * the entry's reference.  The uvm_vnode is never freed by uvn_detach
 * (it lives as long as the vnode, vp->v_uvm), so the questions here
 * differ from the aobj case (uvm/fault_objref_real):
 *  (1) are uvn_get, uvn_io and uvn_detach's locking and counts correct
 *      with the patch (a reference taken before the lower fault, a
 *      pgo_detach after it with nothing locked) under a concurrent
 *      munmap;
 *  (2) can the fault's own uvn_detach drop the last reference and so
 *      call vrele(vp), which for the vnode's last use runs
 *      VOP_INACTIVE, in fault context?  Without the patch only
 *      munmap's detach does.  WITNESS_INACTIVE (below) shows (2).
 *
 * R runs the real code of uvm_fault.c and uvm_vnode.c: uvm_fault,
 * uvm_fault_upper_lookup, uvm_fault_lower, uvm_fault_lower_lookup,
 * uvm_fault_lower_upgrade, uvm_fault_lower_io, uvmfault_unlockall,
 * uvmfault_unlockmaps, uvmfault_relock; and, through the object's
 * uvm_vnodeops, uvn_get (PGO_LOCKED lookup; the PGO_SYNCIO path with
 * page allocation, waits for busy pages and the read), uvn_io,
 * uvn_reference and uvn_detach (all of its paths).  uvm_fault_check is
 * a model (below), for a shared (not copy-on-write) entry of one page.
 *
 * Objects: one struct uvm_vnode UV (CBMC_NEW) in the state of an
 * attached vnode (uvn_attach): u_flags UVM_VNODE_VALID, plus
 * UVM_VNODE_CANPERSIST or not (nondet); u_size 0, PAGE_SIZE/2 or
 * PAGE_SIZE (nondet; 0 reaches VM_PAGER_BAD, half a page a short
 * read); u_vnode a struct vnode VP (CBMC_NEW) with v_uvm = UV, VTEXT
 * set, and v_usecount = 1 (uvn_attach's vref, held while uo_refs > 0)
 * + 1 if an "open file" holds the vnode (nondet); uo_refs = 1 (the
 * entry's reference) + 1 if another mapping holds one (nondet, never
 * goes away).  One page at offset 0, resident or not (resident only
 * if u_size > 0: uvm_vnp_setsize flushes pages beyond the size).
 *
 * Other threads, at R's interleaving points (env_run: before R blocks
 * on the map or object lock, and in every sleep: uvm_wait,
 * uvm_pagewait, rwsleep, VOP_READ, uvm_pagermapin with WAITOK, vrele
 * of a last use; up to ENV_BURST steps each):
 *  U  munmap(2) of the entry, as in uvm/fault_objref:
 *     U1 (map write-locked, so R holds no map lock): remove the entry,
 *        bump map->timestamp;
 *     U2 uvn_detach's first part (object write-locked, so R holds it
 *        in neither mode): drop the entry's reference; if the count
 *        is not 0 it is done; at 0 uvn_detach goes on:
 *        - UVM_VNODE_CANPERSIST: uvn_flush(DEACTIVATE|ALLPAGES), which
 *          leaves the page, then U4;
 *        - else UVM_VNODE_DYING;
 *     U3 (not CANPERSIST only; object write-locked, no busy page):
 *        uvn_flush(CLEANIT|FREE|ALLPAGES) frees the page, u_flags = 0;
 *     U4 the object unlocked, vrele(vp): v_usecount--, at 0 the vnode
 *        is inactive (a ghost counter);
 *     (U's steps are the model of uvn_detach, not the real function: a
 *     step machine cannot call it; the real one runs in R's detach.)
 *  P  the page daemon (P_ROUNDS times, default 1): with the object
 *     write-locked, makes the resident page busy (a pageout); later
 *     un-busies it, or frees it.
 * U finishes after R returns.
 *
 * Models of R's leaf functions (the "replace" file), each with the
 * real function's outcomes and which the model produces:
 *  - uvm_fault_check: takes the map read lock (an interleaving point),
 *    EFAULT with nothing locked if the entry is gone, may return
 *    ERESTART unlocked (needs-copy); else the map stays read-locked,
 *    ufi->mapv = map->timestamp and flt is set up as uvm_fault_check
 *    does for one page of a shared entry with no amap:
 *    lower_lock_type RW_WRITE for a write fault (uvm_fault.c 845), else
 *    as uvm_fault() left it; after MAXRESTART restarts EFAULT.
 *    Real outcomes also: EACCES, wired entries, the case 0 fault, an
 *    amap: not produced;
 *  - rw_enter/rw_exit/rw_status: the object lock's mode by R is ghost
 *    state; RW_UPGRADE|RW_NOSLEEP may fail (another reader);
 *    rw_status(&netlock) is 0: R holds no netlock;
 *  - vm_map_lock_read/vm_map_unlock_read: ghost state;
 *  - uvm_pagelookup, uvm_pagealloc (busy, PG_FAKE; may fail once),
 *    uvm_pagefree, _rb_root (the page tree), uvm_object's uo_npages
 *    kept in step: one page, at offset 0;
 *  - uvm_pagewait: drops the object lock, sleeps, returns once the
 *    page daemon released the page; uvm_wait, tsleep_nsec: sleep;
 *    rwsleep_nsec: drops the lock, sleeps, takes it again in its old
 *    mode unless PNORELOCK (uvn_detach's RELKILL loop and uvn_io's
 *    IOSYNC loop; the real wait ends on a wakeup that nothing here
 *    sends, so a loop that is entered would not end and CBMC would
 *    report the unwinding assertion; neither is entered: flush frees
 *    the page, and IOSYNC is set only by uvn_detach at count 0);
 *  - uvm_pagermapin: 0 when not UVMPAGER_MAPIN_WAITOK (may), else the
 *    address of the harness buffer kvabuf (PAGE_SIZE bytes; with
 *    WAITOK a sleep); uvm_pagermapout: checks that address;
 *  - vn_lock: the call must have LK_NOWAIT, nothing locked by R; may
 *    fail with EBUSY or EDEADLK (LK_RECURSEFAIL), else the vnode is
 *    locked (ghost); VOP_UNLOCK: must be locked; VOP_READ: vnode
 *    locked and nothing locked by R, a sleep; may fail with EIO or
 *    EBUSY, else reads 0 .. resid bytes into the buffer (writes its
 *    first and last byte), decreasing uio_resid;
 *  - uvn_flush (the real one takes the page queues and may do I/O):
 *    asserts the object write-locked and PGO_ALLPAGES.  With
 *    PGO_DEACTIVATE|PGO_ALLPAGES (the CANPERSIST path of uvn_detach):
 *    the page stays.  With CLEANIT|FREE|ALLPAGES: a page busy by P is
 *    waited for (as the real one, uvm_pagewait and retry), then
 *    freed; the page must be clean (a dirty one would be written with
 *    uvm_pager_put: no I/O is modelled; pages here are never dirty;
 *    asserted).  Returns TRUE.  Other flag sets are asserted absent;
 *  - vrele (called after R's uvn_detach dropped the object lock):
 *    nothing locked by R; v_usecount--; at 0 the real one locks the
 *    vnode (vn_lock without NOWAIT: a sleep) and calls VOP_INACTIVE:
 *    a sleep here, then ghost counters inactive and r_inactive
 *    (VOP_INACTIVE called in R's context);
 *  - pmap_enter: may fail;
 *  - atomic operations are plain C (R's steps between interleaving
 *    points are atomic in this model).
 *  nobody: pmap_clear_modify, pmap_page_protect, counters_inc,
 *  uvmfault_update_stats (no state the target checks).
 *
 * Properties:
 *  - no use of freed memory (pointer checks), the KASSERTs of the real
 *    code (DIAGNOSTIC), and the lock models' asserts (no recursion,
 *    release only when held);
 *  - "pmap_enter with the map and the object locked";
 *  - "pgo_reference by a holder", "pgo_detach with nothing locked"
 *    (checked in front of the real uvn_reference and uvn_detach);
 *  - "vn_lock with LK_NOWAIT" (the fault never sleeps on a vnode
 *    lock), "VOP_READ with nothing locked", "vrele with nothing locked";
 *  - "uvm_fault returns with nothing locked" (no map or object lock,
 *    no page busy by R), "uvm_fault returns with the vnode unlocked
 *    and unmapped";
 *  - "munmap finishes", "count equals the holders" (uo_refs equals the
 *    extra holder), "vnode use count" (v_usecount equals the open
 *    file's plus 1 if uo_refs > 0), "u_nio is 0", "uvn flags after
 *    the last detach", "VTEXT cleared with the last mapping", "no
 *    page in a uvn with no reference that does not persist" (and
 *    uo_npages counts the resident page); "vn_lock of a vnode in use"
 *    and "VOP_READ of a vnode in use": the fault reads the vnode only
 *    while v_usecount > 0 (otherwise the vnode may be recycled under
 *    it, which this model does not do).
 *  - WITNESS_INACTIVE (default 0): 1 adds, at the end,
 *    "fault drops the vnode's last use": VOP_INACTIVE was not called
 *    from R.  The patched tree fails it (R's pgo_detach dropped the
 *    last reference and vrele(vp) ran VOP_INACTIVE in fault context);
 *    the tree passes it (R never calls uvn_detach).  The target
 *    itself has it 0.
 *
 * Results (see run.sh):
 *  - the tree is VIOLATED: munmap's uvn_detach drops the last
 *    reference while the fault is in uvn_get (waiting for a busy page,
 *    or in uvn_io's VOP_READ); a non-persisting uvn is killed
 *    (u_flags 0, page freed) and the fault then puts a page in it and
 *    reads the vnode with no use count (v_usecount may be 0:
 *    "vn_lock of a vnode in use", "no page in a uvn with no reference
 *    that does not persist"); the patch removes this;
 *  - the patch is VERIFIED; with WITNESS_INACTIVE 1 it is VIOLATED:
 *    the fault's pgo_detach is the last one, vrele(vp) takes the
 *    vnode's use count to 0 and VOP_INACTIVE would run in the fault;
 *    the tree with it 1 does not fail "fault drops the vnode's last
 *    use" (R never calls uvn_detach).
 *
 * Not covered:
 *  - vnode recycling: uvm_vnp_terminate (the uvn's flags set to DYING |
 *    VNISLOCKED while mapped, forced unmount, the uvn freed with the
 *    vnode: vp->v_uvm stays valid here), uvm_vnp_uncache,
 *    uvm_vnp_setsize, uvm_vnp_sync, uvn_attach (nothing attaches
 *    while R runs); u_flags is only VALID and CANPERSIST until the
 *    last detach (no DYING, RELKILL, IOSYNC, WANTED, VNISLOCKED,
 *    WRITEABLE from other threads), so IOSYNC waits are not reached;
 *  - VOP_INACTIVE's own work (and the vnode lock vrele takes before
 *    it: only the sleep), the file system, the buffer cache;
 *  - the caller's locks (the kernel lock is empty without
 *    MULTIPROCESSOR; the netlock is not held by R: a fault from
 *    copyin/copyout under NET_LOCK, which uvn_io unlocks, and a vnode
 *    that is already locked by R's thread, are not modelled), and a
 *    caller that holds the vnode lock or the object lock of a
 *    uvm_vnode while faulting;
 *  - uvm_fault_check and uvmfault_lookup (a model), the anon fault,
 *    amaps, promotion (copy-on-write entries), wired faults, the
 *    pgo_fault pager branch (uvn has none), other pagers;
 *  - dirty pages and uvm_pager_put (uvn_flush's cleaning), more than
 *    one page, clustering (uvn_cluster, pgo_mk_pcluster), asynchronous
 *    I/O (the vnode pager has none);
 *  - one object of one page, one entry, U, P and at most one other
 *    holder that does not go away, one open file; ENV_BURST,
 *    MAXRESTART and P_ROUNDS (each can be set by a target that
 *    includes this file);
 *  - sequential consistency, no MULTIPROCESSOR.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/malloc.h>
#include <sys/pool.h>
#include <sys/atomic.h>
#include <sys/queue.h>
#include <uvm/uvm.h>
#include "cbmc_harness.h"

/* plain C atomics */
#undef atomic_setbits_int
#undef atomic_clearbits_int
#undef atomic_inc_int
#undef atomic_dec_int_nv
#define atomic_setbits_int(p, v)	((void)(*(p) |= (v)))
#define atomic_clearbits_int(p, v)	((void)(*(p) &= ~(v)))
#define atomic_inc_int(p)		((void)(++*(p)))
#define atomic_dec_int_nv(p)		(--*(p))

/* one CPU, whose curproc is p0 */
static struct cpu_info ci0;
static struct proc p0;
#undef curcpu
#define curcpu()	(&ci0)

/* see the pitfall about _Q_INVALIDATE under DIAGNOSTIC */
#undef _Q_INVALIDATE
#define _Q_INVALIDATE(a)

#include "uvm_fault.c"

/*
 * The real uvn_reference and uvn_detach are renamed (only where they
 * are defined or called, a function-like macro); uvm_vnodeops points to
 * the uvn_reference and uvn_detach below, which check the ghost state
 * and call the real ones.  The file's own prototypes are renamed too,
 * so declare the names the table uses first.
 */
void uvn_reference(struct uvm_object *);
void uvn_detach(struct uvm_object *);
#define uvn_reference(u)	real_uvn_reference(u)
#define uvn_detach(u)		real_uvn_detach(u)
#include "uvm_vnode.c"
#undef uvn_reference
#undef uvn_detach

#ifndef ENV_BURST
#define ENV_BURST	2
#endif
#ifndef MAXRESTART
#define MAXRESTART	2
#endif
#ifndef P_ROUNDS
#define P_ROUNDS	1	/* times the page daemon busies the page */
#endif
#ifndef WITNESS_INACTIVE
#define WITNESS_INACTIVE 0	/* 1: assert R never runs VOP_INACTIVE */
#endif

struct uvmexp uvmexp;
struct rwlock netlock;
int rebooting;			/* uvn_io: not rebooting */

static struct vm_map map;
static struct vm_map_entry E;
static struct uvm_vnode *UV;
static struct vnode *VP;
static struct uvm_object *O;
static struct rwlock *L;	/* O's lock */
static struct vm_page PG;	/* O's page at offset 0 */
static char kvabuf[PAGE_SIZE];	/* what uvm_pagermapin maps the page at */
static int resident;		/* PG is in O */
static int extra;		/* another mapping holds a reference */
static int open_file;		/* an open file holds the vnode */
static int canpersist;

static int r_map;		/* R holds the map (read) */
static int r_obj;		/* R's mode on O's lock: 0, RW_READ, RW_WRITE */
static int iters;		/* uvm_fault_check calls */
static int allocfail;
static int kva_mapped;		/* uvm_pagermapin without uvm_pagermapout */
static int vn_locked;		/* R holds the vnode lock (VOP_READ) */
static int inactive;		/* VOP_INACTIVE calls */
static int r_inactive;		/* ... from R's context */

static int entry_present = 1;
static int u_pc;	/* 0: U1 next, 1: U2, 2: U3, 3: U4, 4: done */
static int p_pc;	/* 0: may busy, 1: holds the page busy, 2: done */
static int p_rounds;

static int
r_busy(void)
{
	return (resident && (PG.pg_flags & PG_BUSY) && p_pc != 1);
}

/* the page is in or out of the object */
static void
set_resident(int v)
{
	resident = v;
	O->uo_npages = v;
}

/* vrele(vp) of one use; by_r: called in R's context */
static void
vnode_release(int by_r)
{
	__CPROVER_assert(VP->v_usecount > 0, "vrele: use count above 0");
	VP->v_usecount--;
	if (VP->v_usecount == 0) {
		/* vn_lock(LK_EXCLUSIVE) may sleep, then VOP_INACTIVE */
		inactive++;
		if (by_r)
			r_inactive = 1;
	}
}

static int
u_enabled(void)
{
	switch (u_pc) {
	case 0:
		return (!r_map);
	case 1:
		return (!r_obj);
	case 2:
		return (!r_obj && !(resident && (PG.pg_flags & PG_BUSY)));
	case 3:
		return (1);
	default:
		return (0);
	}
}

static void
u_step(void)
{
	switch (u_pc) {
	case 0:
		entry_present = 0;
		map.timestamp++;
		u_pc = 1;
		break;
	case 1:
		__CPROVER_assert(O->uo_refs > 0, "detach: count above 0");
		O->uo_refs--;
		if (O->uo_refs != 0) {
			u_pc = 4;
			break;
		}
		VP->v_flag &= ~VTEXT;
		if (UV->u_flags & UVM_VNODE_CANPERSIST) {
			/* uvn_flush(DEACTIVATE|ALLPAGES): the page stays */
			u_pc = 3;
		} else {
			UV->u_flags |= UVM_VNODE_DYING;
			u_pc = 2;
		}
		break;
	case 2:
		/* uvn_flush(CLEANIT|FREE|ALLPAGES), RELKILL, kill */
		if (resident)
			set_resident(0);
		PG.pg_flags = 0;
		UV->u_flags = 0;
		u_pc = 3;
		break;
	case 3:
		vnode_release(0);
		u_pc = 4;
		break;
	}
}

static int
p_enabled(void)
{
	if (r_obj)
		return (0);
	switch (p_pc) {
	case 0:
		return (resident && !(PG.pg_flags & PG_BUSY));
	case 1:
		return (1);
	default:
		return (0);
	}
}

static void
p_step(void)
{
	if (p_pc == 0) {
		PG.pg_flags |= PG_BUSY;
		p_pc = 1;
	} else {
		PG.pg_flags &= ~(PG_BUSY | PG_WANTED);
		if (nondet_bool())
			set_resident(0);
		p_pc = ++p_rounds < P_ROUNDS ? 0 : 2;
	}
}

static void
env_run(void)
{
	int k;

	for (k = 0; k < ENV_BURST; k++) {
		if (nondet_bool()) {
			if (u_enabled())
				u_step();
		} else if (nondet_bool()) {
			if (p_enabled())
				p_step();
		}
	}
}

/* R's mode on a lock */
static int *
lockmode(struct rwlock *rwl)
{
	__CPROVER_assert(rwl == L, "object lock");
	return (&r_obj);
}

/* the locks as R sees them */
int
model_rw_enter(struct rwlock *rwl, int flags)
{
	int op = flags & RW_OPMASK;
	int *m;

	(void)rwl->rwl_owner;
	m = lockmode(rwl);
	if (op == RW_UPGRADE) {
		__CPROVER_assert(*m == RW_READ, "upgrade of a read lock");
		if ((flags & RW_NOSLEEP) && nondet_bool())
			return (EBUSY);
		*m = RW_WRITE;
		return (0);
	}
	__CPROVER_assert(op == RW_READ || op == RW_WRITE, "rw_enter op");
	__CPROVER_assert(!*m, "lock not taken twice");
	env_run();
	(void)rwl->rwl_owner;
	*m = op;
	return (0);
}

void
model_rw_exit(struct rwlock *rwl)
{
	int *m;

	(void)rwl->rwl_owner;
	m = lockmode(rwl);
	__CPROVER_assert(*m, "lock released only when held");
	*m = 0;
}

int
model_rw_status(struct rwlock *rwl)
{
	(void)rwl->rwl_owner;
	if (rwl == &netlock)
		return (0);
	return (*lockmode(rwl));
}

void
model_map_lock_read(struct vm_map *m, char *file, int line)
{
	(void)file;
	(void)line;
	__CPROVER_assert(m == &map, "the map");
	__CPROVER_assert(!r_map, "map lock not taken twice");
	env_run();
	r_map = 1;
}

void
model_map_unlock_read(struct vm_map *m, char *file, int line)
{
	(void)file;
	(void)line;
	__CPROVER_assert(m == &map, "the map");
	__CPROVER_assert(r_map, "map lock released only when held");
	r_map = 0;
}

int
model_fault_check(struct uvm_faultinfo *ufi, struct uvm_faultctx *flt,
    struct vm_anon ***ranons, vm_fault_t fault_type)
{
	(void)fault_type;
	if (iters++ > MAXRESTART)
		return (EFAULT);
	ufi->map = ufi->orig_map;
	ufi->size = ufi->orig_size;
	vm_map_lock_read(ufi->map);
	if (!entry_present) {
		vm_map_unlock_read(ufi->map);
		return (EFAULT);
	}
	ufi->entry = &E;
	ufi->mapv = map.timestamp;
	if (nondet_bool()) {
		/* needs-copy: everything unlocked, restart */
		vm_map_unlock_read(ufi->map);
		return (ERESTART);
	}
	flt->enter_prot = E.protection;
	flt->pa_flags = 0;
	flt->narrow = TRUE;
	flt->npages = 1;
	flt->centeridx = 0;
	flt->startva = ufi->orig_rvaddr;
	*ranons = NULL;
	if ((flt->access_type & PROT_WRITE) != 0)
		flt->lower_lock_type = RW_WRITE;
	return (0);
}

struct vm_page *
model_pagelookup(struct uvm_object *obj, voff_t off)
{
	(void)obj->uo_npages;
	__CPROVER_assert(obj == O && off == 0, "the page of O");
	__CPROVER_assert(r_obj, "pagelookup with the object locked");
	return (resident ? &PG : NULL);
}

struct vm_page *
model_pagealloc(struct uvm_object *obj, voff_t off, struct vm_anon *anon,
    int flags)
{
	(void)flags;
	(void)obj->uo_npages;
	(void)anon;
	__CPROVER_assert(obj == O && off == 0, "the page of O");
	__CPROVER_assert(r_obj == RW_WRITE,
	    "pagealloc with the object write-locked");
	__CPROVER_assert(!resident, "pagealloc of a resident page");
	if (allocfail == 0 && nondet_bool()) {
		allocfail = 1;
		return (NULL);
	}
	set_resident(1);
	PG.uobject = obj;
	PG.offset = off;
	PG.pg_flags = PG_BUSY | PG_FAKE | PG_CLEAN;
	return (&PG);
}

void
model_pagefree(struct vm_page *pg)
{
	__CPROVER_assert(pg == &PG && resident, "pagefree of O's page");
	__CPROVER_assert(r_obj == RW_WRITE,
	    "pagefree with the object write-locked");
	set_resident(0);
	PG.pg_flags = 0;
}

void *
model_rb_root(const struct rb_type *t, struct rb_tree *rbt)
{
	(void)t;
	__CPROVER_assert(rbt == &O->memt.rbh_root, "O's page tree");
	return (resident ? &PG : NULL);
}

void
model_pagewait(struct vm_page *pg, struct rwlock *lock, const char *wmesg)
{
	(void)wmesg;
	__CPROVER_assert(pg == &PG && resident && (PG.pg_flags & PG_BUSY),
	    "pagewait on a busy page of O");
	__CPROVER_assert(!r_busy(), "pagewait on a page R holds busy");
	PG.pg_flags |= PG_WANTED;
	rw_exit(lock);
	env_run();
	/* woken up when P releases the page */
	if (p_pc == 1)
		p_step();
}

void
model_uvm_wait(const char *wmsg)
{
	(void)wmsg;
	env_run();
}

int
model_tsleep(const volatile void *ident, int priority, const char *wmesg,
    uint64_t nsecs)
{
	(void)ident;
	(void)priority;
	(void)wmesg;
	(void)nsecs;
	env_run();
	return (0);
}

int
model_rwsleep(const volatile void *ident, struct rwlock *rwl, int priority,
    const char *wmesg, uint64_t nsecs)
{
	int status;

	(void)ident;
	(void)wmesg;
	(void)nsecs;
	status = rw_status(rwl);
	__CPROVER_assert(status != 0, "rwsleep with the lock held");
	rw_exit(rwl);
	env_run();
	if ((priority & PNORELOCK) == 0)
		rw_enter(rwl, status);
	return (0);
}

int
model_pmap_enter(struct pmap *pmap, vaddr_t va, paddr_t pa, vm_prot_t prot,
    int flags)
{
	(void)pmap;
	(void)va;
	(void)pa;
	(void)prot;
	(void)flags;
	__CPROVER_assert(r_map && entry_present && r_obj && resident,
	    "pmap_enter with the map and the object locked");
	return (nondet_bool() ? 0 : ENOMEM);
}

/* uvm_pagermapin: may fail without WAITOK; else the harness buffer */
vaddr_t
model_pagermapin(struct vm_page **pps, int npages, int flags)
{
	__CPROVER_assert(npages == 1 && pps[0] == &PG && resident &&
	    (PG.pg_flags & PG_BUSY), "pagermapin of O's busy page");
	__CPROVER_assert(!kva_mapped, "one pager mapping");
	if (flags & UVMPAGER_MAPIN_WAITOK) {
		__CPROVER_assert(!r_obj && !r_map,
		    "pagermapin sleeps with nothing locked");
		env_run();
	} else if (nondet_bool())
		return (0);
	kva_mapped = 1;
	return ((vaddr_t)kvabuf);
}

void
model_pagermapout(vaddr_t kva, int npages)
{
	__CPROVER_assert(npages == 1 && kva_mapped &&
	    kva == (vaddr_t)kvabuf, "pagermapout of the mapping");
	kva_mapped = 0;
}

int
model_vn_lock(struct vnode *vp, int flags)
{
	__CPROVER_assert(vp == VP && !vn_locked, "vn_lock of an unlocked vnode");
	__CPROVER_assert(VP->v_usecount > 0, "vn_lock of a vnode in use");
	__CPROVER_assert(flags & LK_NOWAIT, "vn_lock with LK_NOWAIT");
	__CPROVER_assert(!r_map && !r_obj, "vn_lock with nothing locked");
	if (nondet_bool())
		return (nondet_bool() ? EBUSY : EDEADLK);
	vn_locked = 1;
	return (0);
}

int
model_vop_unlock(struct vnode *vp)
{
	__CPROVER_assert(vp == VP && vn_locked, "VOP_UNLOCK of a locked vnode");
	vn_locked = 0;
	return (0);
}

int
model_vop_read(struct vnode *vp, struct uio *uio, int ioflag,
    struct ucred *cred)
{
	size_t n, resid;
	char *base;

	(void)ioflag;
	(void)cred;
	__CPROVER_assert(vp == VP && vn_locked, "VOP_READ of a locked vnode");
	__CPROVER_assert(VP->v_usecount > 0, "VOP_READ of a vnode in use");
	__CPROVER_assert(!r_map && !r_obj, "VOP_READ with nothing locked");
	base = uio->uio_iov->iov_base;
	resid = uio->uio_resid;
	__CPROVER_assert(uio->uio_iovcnt == 1 && base == kvabuf &&
	    resid <= PAGE_SIZE && uio->uio_iov->iov_len == resid &&
	    uio->uio_segflg == UIO_SYSSPACE && uio->uio_rw == UIO_READ,
	    "VOP_READ into the mapped page");
	env_run();
	if (nondet_bool())
		return (nondet_bool() ? EIO : EBUSY);
	n = nondet_size_t();
	if (n > resid)
		n = resid;
	if (n > 0) {
		base[0] = 0;
		base[n - 1] = 0;
	}
	uio->uio_resid = resid - n;
	return (0);
}

/* uvn_flush: see the top comment */
boolean_t
model_uvn_flush(struct uvm_object *uobj, voff_t start, voff_t stop, int flags)
{
	(void)start;
	(void)stop;
	__CPROVER_assert(uobj == O && r_obj == RW_WRITE,
	    "uvn_flush with the object write-locked");
	__CPROVER_assert(flags & PGO_ALLPAGES, "uvn_flush of all pages");
	__CPROVER_assert(!resident || UV->u_size > 0,
	    "pages only below u_size");
	if (flags == (PGO_DEACTIVATE | PGO_ALLPAGES))
		return (TRUE);
	__CPROVER_assert(flags == (PGO_CLEANIT | PGO_FREE | PGO_ALLPAGES),
	    "uvn_flush flags");
	while (resident) {
		if (PG.pg_flags & PG_BUSY) {
			model_pagewait(&PG, uobj->vmobjlock, "uvn_flsh");
			rw_enter(uobj->vmobjlock, RW_WRITE);
			continue;
		}
		__CPROVER_assert(PG.pg_flags & PG_CLEAN,
		    "uvn_flush: the page needs no cleaning");
		uvm_pagefree(&PG);
	}
	return (TRUE);
}

/* vrele in R's context (uvn_detach's last use), see the top comment */
int
model_vrele(struct vnode *vp)
{
	__CPROVER_assert(vp == VP, "the vnode");
	__CPROVER_assert(!r_map && !r_obj && !r_busy(),
	    "vrele with nothing locked");
	if (VP->v_usecount == 1)
		env_run();
	vnode_release(1);
	return (0);
}

/* uvm_vnodeops' pgo_reference and pgo_detach */
void
uvn_reference(struct uvm_object *uobj)
{
	__CPROVER_assert(r_map && entry_present,
	    "pgo_reference by a holder");
	real_uvn_reference(uobj);
}

void
uvn_detach(struct uvm_object *uobj)
{
	env_run();
	__CPROVER_assert(!r_map && !r_obj && !r_busy(),
	    "pgo_detach with nothing locked");
	real_uvn_detach(uobj);
}

int
main(void)
{
	int k;
	vm_prot_t access_type = nondet_bool() ? PROT_WRITE : PROT_READ;

	ci0.ci_curproc = &p0;
	PG.phys_addr = PAGE_SIZE;

	VP = CBMC_NEW(struct vnode);
	UV = CBMC_NEW(struct uvm_vnode);
	L = CBMC_NEW(struct rwlock);
	O = &UV->u_obj;
	O->vmobjlock = L;
	O->pgops = &uvm_vnodeops;
	extra = nondet_bool();
	open_file = nondet_bool();
	canpersist = nondet_bool();
	O->uo_refs = 1 + extra;
	UV->u_vnode = VP;
	UV->u_flags = UVM_VNODE_VALID | (canpersist ? UVM_VNODE_CANPERSIST : 0);
	UV->u_nio = 0;
	UV->u_size = nondet_bool() ? PAGE_SIZE :
	    (nondet_bool() ? PAGE_SIZE / 2 : 0);
	VP->v_uvm = UV;
	VP->v_type = VREG;
	VP->v_flag = VTEXT;
	VP->v_usecount = 1 + open_file;
	if (UV->u_size > 0 && nondet_bool()) {
		set_resident(1);
		PG.uobject = O;
		PG.offset = 0;
		PG.pg_flags = PG_CLEAN;
	}

	E.start = 0;
	E.end = PAGE_SIZE;
	E.offset = 0;
	E.protection = PROT_READ | PROT_WRITE;
	E.etype = 0;
	E.advice = MADV_NORMAL;
	E.object.uvm_obj = O;

	(void)uvm_fault(&map, 0, VM_FAULT_INVALID, access_type);

	__CPROVER_assert(!r_map && !r_obj && !r_busy(),
	    "uvm_fault returns with nothing locked");
	__CPROVER_assert(!kva_mapped && !vn_locked,
	    "uvm_fault returns with the vnode unlocked and unmapped");
	/* U and P finish */
	for (k = 0; k < 4; k++) {
		if (p_pc == 1 && p_enabled())
			p_step();
		if (u_enabled())
			u_step();
	}
	__CPROVER_assert(u_pc == 4, "munmap finishes");
	__CPROVER_assert(O->uo_refs == extra, "count equals the holders");
	__CPROVER_assert(VP->v_usecount == open_file + (O->uo_refs > 0),
	    "vnode use count");
	__CPROVER_assert(UV->u_nio == 0, "u_nio is 0");
	__CPROVER_assert(UV->u_flags == (O->uo_refs > 0 || canpersist ?
	    UVM_VNODE_VALID | (canpersist ? UVM_VNODE_CANPERSIST : 0) : 0),
	    "uvn flags after the last detach");
	__CPROVER_assert(!(VP->v_flag & VTEXT) == (O->uo_refs == 0),
	    "VTEXT cleared with the last mapping");
	__CPROVER_assert(O->uo_npages == resident &&
	    (!resident || O->uo_refs > 0 || canpersist),
	    "no page in a uvn with no reference that does not persist");
#if WITNESS_INACTIVE
	__CPROVER_assert(!r_inactive, "fault drops the vnode's last use");
#endif
	free(L, M_TEMP, 0);
	free(UV, M_TEMP, 0);
	free(VP, M_TEMP, 0);
	return (0);
}
