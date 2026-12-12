/*
 * HOW TO RUN.  tree/ and fix/ hold uvm_vnode.[ch] before and after
 * b6e22099b + a925f1378 (tree/uvm_vnode.h carries "#define WS_TREE 1",
 * which selects the pre-fix thread bodies).  From regress/sys/cbmc:
 *   CBMC_NO_COVER=1 CBMC_MEMLIMIT_MB=9000 \
 *     CBMC_OVERRIDE_DIR=$PWD/uvm/sync_detach_common/fix sh cbmc.sh uvm/sync_detach_X
 * (tree/ for the unpatched flavour; a mutant dir for a mutant).  The location
 * cover run is intractable here (160k goals), so results are "no failures"
 * (UNQUALIFIED); anchors_ws.sh-style cover(1) on the must_reach lines
 * showed the anchors reachable.  The target opts carry --slice-formula.
 *
 * RESULTS (fix | tree): lost fix 0 failures | tree S1a,S1c;
 * ref fix S2a (stale u_syncref after sync's else branch); dl 0 failures;
 * other S1a,S1c on both; flush2 0 failures.
 * MUTANTS: lost noflush (S1a,S1c), nosyncref (S1a,S2b,S1c); survivor
 * survivor_nocanpersist (CANPERSIST is always clear on a WRITEABLE uvn,
 * so the clause cannot change data); ref branch1, detach0, nosyncguard
 * (S2a/S2e); dl flushinwrite (W waits for a page R holds busy while R
 * waits for the vnode lock W holds); flush2 nobusy (page freed twice).
 * NOT COVERED: one uvn, one page, one buffer; sequential consistency;
 * pagermapin/vget never fail; uvn_io is synchronous; the light
 * ws_uvn_flush (all but flush2) is a copy of uvn_flush, the Sy/W/M/X
 * steps are copies of kernel statements, not the kernel's functions;
 * callers of pgo_detach holding the vnode lock were read, not proved.
 */
/*
 * model.h: the model shared by the sync_detach_* targets: one uvn U on
 * one vnode V, one page Pg at offset 0, one buffer cache block, and the
 * threads that touch them, by explicit interleaving (lwsched.h, a copy
 * of the skill's references/concurrency/lwsched.h).
 *
 * Kernel code that runs for real (its body is the kernel's, from
 * uvm_vnode.c and uvm_pager.c, both #included): uvn_detach, uvn_flush,
 * uvn_put, uvn_io, uvm_vnp_sync, uvm_vnp_uncache(_range), uvn_free_clean,
 * uvn_attach, uvn_reference, uvm_pager_put, uvm_mk_pcluster,
 * uvm_pager_dropcluster, uvn_cluster.
 *
 * Models (the harness's own code, below), each of one kernel function:
 *   uvm_pagelookup, uvm_pagefree, uvm_pagedequeue, uvm_pagedeactivate,
 *   uvm_pagewait, uvm_pagermapin/out, pmap_is_modified/clear_modify/
 *   page_protect (the pmap's modified bit is a ghost set by the store
 *   through the mapping), vn_lock/VOP_UNLOCK (one exclusive vnode lock
 *   with LK_RECURSEFAIL and LK_NOWAIT as the kernel's), VOP_WRITE (writes
 *   the page's version into the buffer cache after waiting for the
 *   block's buffer), VOP_GETATTR, vref/vrele/vget (a use count with the
 *   underflow assertion), the atomic operations (interleaving points; the
 *   uo_refs underflow assertion), KERNEL_LOCK (lwsched.h), the rw_ and mtx_ functions
 *   (lwsched.h).
 *
 * Ghost data: versions.  0 is what the file holds at the start, 1 a store
 * through a mapping (M), 2 write(2)'s data (W).  pg_ver is the version in
 * the page, B_ver the version in the buffer cache block, which stands for
 * the disk (a delayed write that sync(2) or the syncer would write).
 * newest is the highest version stored anywhere.
 *
 * Kernel lock: every path holds it (sys_sync, vn_write via KERNEL_LOCK,
 * uvn_detach); threads interleave where one sleeps (R_WAIT) or where R
 * takes a lock.  Every env step boundary releases it (more schedules).
 * uvn_reference/uvn_attach(read) and the page-in take no kernel lock: the
 * X thread's steps do not need it.
 *
 * Only what a step does between two blocking points is atomic.  The
 * guards (env_enabled) say that a step can run without blocking; a guard
 * that is wrong shows as "harness: env step would block", a guard that is
 * too strict as "deadlock" with a thread that is not stuck.
 */
#include "cbmc_harness.h"
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/mutex.h>
#include <sys/rwlock.h>
#include <sys/lock.h>
#include <sys/mount.h>
#include <sys/uio.h>
#include <uvm/uvm.h>
#include "uvm_vnode.h"	/* the tree's (with WS_TREE) or the fixed header */
#if !defined(WS_TREE) && !defined(WS_HAS_SYNCREF)
#define WS_TREE 1	/* UPC tree unpatched header: neither marker */
#endif

#undef MUTEX_ASSERT_LOCKED
#define MUTEX_ASSERT_LOCKED(mtx)					\
	__CPROVER_assert((mtx)->mtx_owner != 0, "MUTEX_ASSERT_LOCKED")

/* the kernel lock, as the MULTIPROCESSOR kernel has it */
void _kernel_lock(void);
void _kernel_unlock(void);
int _kernel_lock_held(void);
#undef KERNEL_LOCK
#undef KERNEL_UNLOCK
#undef KERNEL_ASSERT_LOCKED
#define KERNEL_LOCK()		_kernel_lock()
#define KERNEL_UNLOCK()	_kernel_unlock()
#define KERNEL_ASSERT_LOCKED()	KASSERT(_kernel_lock_held())

/* atomic_setbits_int is inline asm, which CBMC ignores */
static void ws_setbits(volatile uint32_t *, uint32_t);
static void ws_clearbits(volatile uint32_t *, uint32_t);
#undef atomic_setbits_int
#undef atomic_clearbits_int
#define atomic_setbits_int(p, b)	ws_setbits((volatile uint32_t *)(p), (b))
#define atomic_clearbits_int(p, b)	ws_clearbits((volatile uint32_t *)(p), (b))

/* pmap: the modified bit is a ghost */
static int ws_pmap_is_modified(struct vm_page *);
static void ws_pmap_clear_modify(struct vm_page *);
static void ws_pmap_page_protect(struct vm_page *, vm_prot_t);
#undef pmap_is_modified
#undef pmap_clear_modify
#undef pmap_page_protect
#define pmap_is_modified(pg)		ws_pmap_is_modified(pg)
#define pmap_clear_modify(pg)		ws_pmap_clear_modify(pg)
#define pmap_page_protect(pg, prot)	ws_pmap_page_protect((pg), (prot))

struct proc ws_proc;
#undef curproc
#define curproc (&ws_proc)
struct rwlock netlock;
struct uvm uvm;
struct uvmexp uvmexp;
int rebooting;

#undef free
void free(void *);		/* CBMC's, with the double-free check */
#define free(p, ...) free(p)	/* UPC tree: free(p, type, size) in uvn_get */

#include "uvm_vnode.c"
#ifdef REAL_FLUSH
#include "uvm_pager.c"
#endif

/* ---- state ---- */
static struct vnode V;
static struct mount MP;
static struct uvm_vnode U;
static struct rwlock vmlock;	/* U's vmobjlock */
/*
 * U2: a second writeable uvn on the same mount, an inert one (no pages,
 * one long-lived mapping that never goes away, so sync only drops its own
 * reference).  sync flushes it before U, and an outside holder of its
 * object lock (LW_CONTEND) makes sync sleep there, holding its reference
 * on U: the commit's "seconds" between uvm_vnp_sync taking the reference
 * and flushing the uvn.
 */
static struct vnode V2;
static struct uvm_vnode U2;
static struct rwlock vmlock2;
static int have_u2;
static struct vm_page *Pg;	/* the page at offset 0 of U, NULL if none */
static int pg_owner;		/* thread that set PG_BUSY on Pg */
static int pg_ver;		/* ghost: version of the data in Pg */
static int pmap_mod;		/* ghost: pmap modified bit of Pg */
static int vn_owner;		/* the vnode lock: 0 free or the owner */
static int buf_owner;		/* the buffer of the block: 0 free or owner */
static int B_ver;		/* ghost: version in the buffer cache block */
static int newest;		/* ghost: highest version stored */
static int wb_count;		/* page write-backs into the buffer */
static int v_use;		/* vnode use count (vref/vrele) */
static int sync_unit;		/* ghost: uvm_vnp_sync holds a unit of uo_refs */
static int detach_flushes;	/* uvn_flush calls of the new kind (refs > 0) */
static int kl_env;		/* kernel lock depth of the running env step */
static int w_in_uncache;	/* W is inside uvm_vnp_uncache(_range) */
static int m_fin;		/* M's munmap has returned */
static int w_fin;		/* W's write(2) has returned */
static int x_attached;		/* X holds a reference */
static int ev_log[40], ev_n;

static void
lw_ev(int e)
{
	if (ev_n < 40)
		ev_log[ev_n++] = e;
}

#define RANK_SYNC	1
#define RANK_VN		2
#define RANK_BUF	3
#define RANK_OBJ	4

static int
lw_rw_rank(struct rwlock *l)
{
	return l == &uvn_sync_lock ? RANK_SYNC : RANK_OBJ;
}

#define LW_CONTEND	1
#define LW_CONTENDN	6
static int
lw_contended(struct rwlock *l)
{
	return l == &vmlock2;
}

static int
lw_max_rank(int tid)
{
	int r = 0;

	if (uvn_sync_lock.rwl_owner == (unsigned long)tid)
		r = RANK_SYNC;
	if (vn_owner == tid)
		r = RANK_VN;
	if (buf_owner == tid)
		r = RANK_BUF;
	if (vmlock.rwl_owner == (unsigned long)tid)
		r = RANK_OBJ;
	return r;
}

static unsigned long
lw_obj_owner(void)
{
	return vmlock.rwl_owner;
}

static void
env_wake(const volatile void *chan)
{
	/* no environment step sleeps: nothing to wake */
}

#include "lwsched.h"

static int
env_evcode(int t)
{
	return 20 + t;
}

static void ws_inv(const char *);

/* ---- atomics (replace _atomic_*) with the uo_refs ghost ---- */
#ifdef R_SYNC
#define R_IS_SYNC	1
#else
#define R_IS_SYNC	0
#endif

unsigned long
ws_atomic_add_int_nv(volatile unsigned int *p, unsigned int v)
{
	unsigned long r;

	ws_inv("add");
	r = model_atomic_add_int_nv(p, v);

	if (p == (volatile unsigned int *)&U.u_obj.uo_refs && !in_env &&
	    R_IS_SYNC)
		sync_unit = 1;
	return r;
}

unsigned long
ws_atomic_sub_int_nv(volatile unsigned int *p, unsigned int v)
{
	ws_inv("sub");
	if (p == (volatile unsigned int *)&U.u_obj.uo_refs) {
		__CPROVER_assert(*p >= v, "uo_refs: decrement below zero");
		if (!in_env && R_IS_SYNC)
			sync_unit = 0;
	}
	return model_atomic_sub_int_nv(p, v);
}

void
ws_atomic_inc_int(volatile unsigned int *p)
{
	(void)ws_atomic_add_int_nv(p, 1);
}

void
ws_atomic_dec_int(volatile unsigned int *p)
{
	(void)ws_atomic_sub_int_nv(p, 1);
}

static void
ws_setbits(volatile uint32_t *p, uint32_t b)
{
	*p |= b;
	if (Pg != NULL && p == &Pg->pg_flags && (b & PG_BUSY))
		pg_owner = cur;
}

static void
ws_clearbits(volatile uint32_t *p, uint32_t b)
{
	*p &= ~b;
}

/* UPC tree: uvm_page_unbusy (uvm_page.c), as uvn_put_finish uses it */
void
uvm_page_unbusy(struct vm_page **pgs, int npgs)
{
	struct vm_page *pg = pgs[0];

	KASSERT(npgs == 1 && pg == Pg);
	KASSERT(pg->pg_flags & PG_BUSY);
	if (pg->pg_flags & PG_WANTED)
		wakeup(pg);
	if (pg->pg_flags & PG_RELEASED) {
		atomic_clearbits_int(&pg->pg_flags, PG_BUSY);
		uvm_pagefree(pg);
		return;
	}
	atomic_clearbits_int(&pg->pg_flags, PG_WANTED | PG_BUSY);
}

/* ---- pmap ---- */
static int
ws_pmap_is_modified(struct vm_page *pg)
{
	return pmap_mod;
}

static void
ws_pmap_clear_modify(struct vm_page *pg)
{
	pmap_mod = 0;
}

static void
ws_pmap_page_protect(struct vm_page *pg, vm_prot_t prot)
{
	/* mappings are not modelled beyond the modified bit */
}

/* ---- page layer ---- */
struct vm_page *
ws_uvm_pagelookup(struct uvm_object *uobj, voff_t off)
{
	KASSERT(rw_write_held(uobj->vmobjlock));
	return (uobj == &U.u_obj && off == 0) ? Pg : NULL;
}

int
ws_uvm_pagefree(struct vm_page *pg)
{
	KASSERT(pg == Pg);
	KASSERT(rw_write_held(U.u_obj.vmobjlock));
	__CPROVER_assert((pg->pg_flags & PG_BUSY) == 0 || pg_owner == cur,
	    "uvm_pagefree: a busy page of another thread");
	__CPROVER_assert(pg_ver <= B_ver,
	    "S1: page freed holding data that is not in the buffer cache");
#ifndef WS_TREE
	/*
	 * a flush frees the pages of a uvn that still has references only
	 * for a925f1378's reason: sync's reference is the one left.  (W's
	 * uvn_free_clean frees clean pages of a used uvn: b6e22099b.)
	 */
	__CPROVER_assert(U.u_obj.uo_refs == 0 || w_in_uncache || sync_unit == 1,
	    "S2e: a flush freed a page of a uvn that is mapped and sync holds no reference");
#endif
	free(pg);
	Pg = NULL;
	U.u_obj.uo_npages--;
	return 0;
}

void
ws_uvm_pagedequeue(struct vm_page *pg)
{
	pg->pg_flags &= ~(PQ_ACTIVE | PQ_INACTIVE);
}

void
ws_uvm_pagedeactivate(struct vm_page *pg)
{
	pg->pg_flags &= ~PQ_ACTIVE;
	pg->pg_flags |= PQ_INACTIVE;
}

/* uvm_pagewait: sleep until the page is no longer busy; PNORELOCK */
void
ws_uvm_pagewait(struct vm_page *pg, struct rwlock *lock, const char *wmesg)
{
	struct vm_page *w = pg;

	if (in_env) {
		__CPROVER_assert(0, "harness: env step would wait for a page");
		return;
	}
	__CPROVER_assert(pg_owner != cur,
	    "deadlock: waits for a busy page it owns itself");
	ORDER_CHECK(RANK_OBJ + 1,
	    "lock order: page wait while holding a higher-ranked lock");
	rw_exit(lock);
	R_WAIT(Pg != w || (w->pg_flags & PG_BUSY) == 0,
	    "deadlock: R waits for a busy page and no thread can finish it");
}

vaddr_t
ws_uvm_pagermapin(struct vm_page **pps, int npages, int flags)
{
	__CPROVER_assert(npages == 1 && pps[0] == Pg,
	    "pagermapin: one page, the page of U");
	return 0x1000;
}

void
ws_uvm_pagermapout(vaddr_t kva, int npages)
{
}

/* ---- vnode layer ---- */
int
ws_vn_lock(struct vnode *vp, int flags)
{
	ws_inv("vn_lock");
	if (!in_env)
		env_run();
	if (vn_owner == cur) {
		__CPROVER_assert((flags & LK_RECURSEFAIL) != 0,
		    "deadlock: vn_lock of a vnode lock the thread holds");
		return EDEADLK;
	}
	if (flags & LK_NOWAIT) {
		if (vn_owner != 0)
			return EBUSY;
	} else if (in_env) {
		__CPROVER_assert(vn_owner == 0,
		    "harness: env step would block on the vnode lock");
	} else {
		ORDER_CHECK(RANK_VN,
		    "lock order: vnode lock taken while holding a higher-ranked lock");
		__CPROVER_assert(mtx_held_r == 0, "R blocks holding a mutex");
		R_WAIT(vn_owner == 0,
		    "deadlock: R waits for the vnode lock and no thread can release it");
	}
	vn_owner = cur;
	return 0;
}

int
ws_VOP_UNLOCK(struct vnode *vp)
{
	__CPROVER_assert(vn_owner == cur, "VOP_UNLOCK: held by the caller");
	vn_owner = 0;
	return 0;
}

/*
 * VOP_WRITE of a page of U: bread of the block waits for its buffer;
 * the page's data goes into the buffer (a delayed write).
 */
int
ws_VOP_WRITE(struct vnode *vp, struct uio *uio, int ioflag, struct ucred *cr)
{
	__CPROVER_assert(vn_owner == cur, "VOP_WRITE: vnode locked");
	if (in_env) {
		__CPROVER_assert(buf_owner == 0,
		    "harness: env step would wait for the buffer");
	} else {
		__CPROVER_assert(buf_owner != cur,
		    "deadlock: VOP_WRITE sleeps on a buffer it holds itself");
		ORDER_CHECK(RANK_BUF,
		    "lock order: buffer wait while holding a higher-ranked lock");
		__CPROVER_assert(mtx_held_r == 0, "R blocks holding a mutex");
		R_WAIT(buf_owner == 0,
		    "deadlock: R waits for the buffer and no thread can release it");
	}
#ifdef REACH_PROBE
	__CPROVER_assert(in_env || pg_ver != 1, "REACH: R writes the version-1 page");
	__CPROVER_assert(in_env || !(pg_ver == 1 && U.u_obj.uo_refs <= 1), "REACH2: R writes v1 page with refs<=1");
#endif
#ifndef NO_STALE_ASSERT
	__CPROVER_assert(pg_ver >= B_ver,
	    "S1: stale dirty page written back over newer data (lost write)");
#endif
	B_ver = pg_ver;
	wb_count++;
#ifdef IO_SLEEP
	/*
	 * bwrite/bdwrite then biowait: R sleeps while the disk works, with
	 * the vnode lock and the buffer held, the page busy.  Other threads
	 * run meanwhile (the kernel lock is given up).
	 */
	if (!in_env && nondet_bool()) {
		int i_;

		__CPROVER_assert(mtx_held_r == 0, "R sleeps holding a mutex");
		r_block_begin();
		for (i_ = 0; i_ < IO_SLEEP && nondet_bool(); i_++)
			if (!env_progress())
				break;
		r_block_end();
	}
#endif
	uio->uio_resid = 0;
	return 0;
}

int
ws_VOP_GETATTR(struct vnode *vp, struct vattr *va, struct ucred *cr,
    struct proc *p)
{
	va->va_size = PAGE_SIZE;
	return 0;
}

int
ws_vget(struct vnode *vp, int flags)
{
	v_use++;
	return 0;
}

void
ws_vref(struct vnode *vp)
{
	v_use++;
}

int
ws_vrele(struct vnode *vp)
{
	__CPROVER_assert(v_use > 0, "vrele: use count below zero");
	v_use--;
	return 0;
}

/* RBT_EMPTY(uvm_objtree, memt): the one page is the tree */
void *
ws_rb_root(const struct rb_type *t, struct rb_tree *rbt)
{
	return Pg;
}

/*
 * S2 invariant, checked at R's interleaving points and at the end:
 * u_syncref implies that uvm_vnp_sync holds a unit of uo_refs (sync_unit
 * is the ghost of that unit: set where sync's atomic increment is, cleared
 * where its decrement is), and the converse.  There is no way to hook the
 * call uvn_detach makes to uvn_flush (replacing uvn_flush also replaces the
 * pointer to the real function), so what a stale u_syncref does is read from
 * the state, not from the call.
 */
static void
ws_inv(const char *where)
{
#ifndef WS_TREE
	/* u_syncref is [S,v]: between two statements of one lock section the
	 * pair is in flux; look when the object lock is free */
	if (vmlock.rwl_owner != 0)
		return;
	__CPROVER_assert(U.u_syncref == 0 || sync_unit == 1,
	    "S2a: u_syncref is set but uvm_vnp_sync holds no reference");
	/*
	 * Not at a decrement: the fixed code clears the mark just before it
	 * drops sync's unit (branch 1 under the object lock), and the
	 * variant that clears it before uvn_detach does so a little earlier.
	 */
	if (where[0] != 's')
		__CPROVER_assert(sync_unit == 0 || U.u_syncref == 1,
		    "S2b: uvm_vnp_sync holds a reference but u_syncref is clear");
#endif
}


#ifndef REAL_FLUSH
/*
 * ws_uvn_flush (replace uvn_flush): uvn_flush of uvm_vnode.c for an object
 * of at most one page at offset 0, PGO_ALLPAGES, no PGO_SYNCIO (the only
 * calls these targets make), statement for statement from the page loop's
 * body, with uvm_pager_put's cluster being the page (uvn_cluster allows
 * MAXBSIZE, the object is one page) and uvm_pager_dropcluster's error
 * handling inlined.  uvn_put and uvn_io below it are the kernel's.  This is
 * a model of 90 lines of the kernel: targets that need the real function
 * (REAL_FLUSH, sync_detach_flush2) say so, and the other targets are only as
 * good as this copy.  Differences: no CLEANCHK pass, AGAIN is asserted
 * absent (vget never fails, pagermapin never fails), PEND cannot occur
 * (uvn_io is synchronous), a second object (U2) has no pages.
 */
boolean_t
ws_uvn_flush(struct uvm_object *uobj, voff_t start, voff_t stop, int flags)
{
	struct vm_page *pp;
	boolean_t retval = TRUE, needs_clean;
	int result;

	KASSERT(rw_write_held(uobj->vmobjlock));
	__CPROVER_assert((flags & PGO_ALLPAGES) != 0 &&
	    (flags & PGO_SYNCIO) == 0, "ws_uvn_flush: modelled form");
	if (uobj != &U.u_obj || Pg == NULL)
		return retval;
	uvm_lock_pageq();
again:
	pp = Pg;
	if (pp == NULL) {
		uvm_unlock_pageq();
		return retval;
	}
	if ((flags & PGO_CLEANIT) == 0 || (pp->pg_flags & PG_BUSY) != 0) {
		needs_clean = FALSE;
	} else {
		if ((pp->pg_flags & PG_CLEAN) != 0 &&
		    (flags & PGO_FREE) != 0 &&
		    (pp->pg_flags & PQ_ACTIVE) != 0)
			pmap_page_protect(pp, PROT_NONE);
		if ((pp->pg_flags & PG_CLEAN) != 0 && pmap_is_modified(pp))
			atomic_clearbits_int(&pp->pg_flags, PG_CLEAN);
		atomic_setbits_int(&pp->pg_flags, PG_CLEANCHK);
		needs_clean = ((pp->pg_flags & PG_CLEAN) == 0);
	}
	if (!needs_clean) {
		if (flags & PGO_DEACTIVATE) {
			uvm_unlock_pageq();
			uvm_pagedeactivate(pp);
			uvm_lock_pageq();
		} else if (flags & PGO_FREE) {
			if (pp->pg_flags & PG_BUSY) {
				uvm_unlock_pageq();
				uvm_pagewait(pp, uobj->vmobjlock, "uvn_flsh");
				rw_enter(uobj->vmobjlock, RW_WRITE);
				uvm_lock_pageq();
				goto again;
			} else {
				pmap_page_protect(pp, PROT_NONE);
				if (pp->pg_flags & (PQ_ACTIVE|PQ_INACTIVE))
					uvm_pagedequeue(pp);
				uvm_pagefree(pp);
			}
		}
		uvm_unlock_pageq();
		return retval;
	}
	atomic_setbits_int(&pp->pg_flags, PG_BUSY);
	pmap_page_protect(pp, PROT_READ);
	uvm_unlock_pageq();
	/*
	 * UPC tree: uvn_put (uvn_put_finish) clears the slot, marks the page
	 * clean, frees it for PGO_FREE and unbusies it (uvm_page_unbusy,
	 * modelled below).  pp must not be used afterwards.
	 */
	result = uvn_put(uobj, &pp, 1, flags | PGO_DOACTCLUST);
	__CPROVER_assert(result != VM_PAGER_AGAIN && result != VM_PAGER_PEND,
	    "ws_uvn_flush: AGAIN and PEND are not modelled");
	if (result != VM_PAGER_OK)
		retval = FALSE;
	return retval;
}
#endif

/* ---- initial state ---- */
/*
 * U is a writeable uvn (on uvn_wlist, a writable shared mapping made it),
 * VALID, with nrefs mapping references; canpersist is the CANPERSIST bit
 * (uvm_mmap's uvm_vnp_uncache clears it after a writable shared attach).
 * Pg is its clean page of version 0, mapped by the writer, and the file
 * holds version 0.
 */
static void
ws_init(int nrefs, int canpersist, int with_u2)
{
	U.u_obj.vmobjlock = &vmlock;
	U.u_obj.pgops = &uvm_vnodeops;
	U.u_obj.uo_npages = 1;
	U.u_obj.uo_refs = nrefs;
	U.u_vnode = &V;
	U.u_size = PAGE_SIZE;
	U.u_flags = UVM_VNODE_VALID | UVM_VNODE_WRITEABLE |
	    (canpersist ? UVM_VNODE_CANPERSIST : 0);
	V.v_uvm = &U;
	V.v_mount = &MP;
	V.v_type = VREG;
	V.v_usecount = 1;	/* UPC tree: uvn_alloc asserts it (252) */
	v_use = 1;
	if (with_u2) {
		have_u2 = 1;
		U2.u_obj.vmobjlock = &vmlock2;
		U2.u_obj.pgops = &uvm_vnodeops;
		U2.u_obj.uo_refs = 2;
		U2.u_vnode = &V2;
		U2.u_flags = UVM_VNODE_VALID | UVM_VNODE_WRITEABLE;
		V2.v_uvm = &U2;
		V2.v_mount = &MP;
		V2.v_type = VREG;
		V2.v_usecount = 1;
		v_use++;
		TAILQ_INSERT_HEAD(&uvn_wlist, &U2, u_wlist);
	}
	TAILQ_INSERT_HEAD(&uvn_wlist, &U, u_wlist);
	Pg = CBMC_NEW(struct vm_page);
	Pg->uobject = &U.u_obj;
	Pg->offset = 0;
	Pg->pg_flags = PG_CLEAN | PQ_ACTIVE;
}

/*
 * ---- environment threads ----
 * kinds:
 *  M   a mapper of U with one reference: store through the mapping
 *      (page dirty, version 1), then munmap = uvn_detach.
 *  W   write(2): vn_write's vnode lock, ffs_write's buffer, the
 *      uvm_vnp_uncache(_range) call, then the data into the buffer
 *      (version 2), releasing both.
 *  SY  a copy of uvm_vnp_sync's statements for U, one step per lock
 *      section (used where R is not uvm_vnp_sync).
 *  X   another process that maps the file (uvn_attach) and later unmaps.
 */
#define K_M	1
#define K_W	2
#define K_SY	3
#define K_X	4

static int env_pc[ENV_NTHR];
static const int env_kind[ENV_NTHR] = ENV_KINDS;

static int
page_busy(void)
{
	return Pg != NULL && (Pg->pg_flags & PG_BUSY) != 0;
}

/* does flushing U with cleaning now write the page? */
static int
page_needs_io(void)
{
	/* a busy page is skipped by a flush that does not free */
	return Pg != NULL && !page_busy() &&
	    ((Pg->pg_flags & PG_CLEAN) == 0 || pmap_mod);
}

static int
io_free(void)
{
	return vn_owner == 0 && buf_owner == 0;
}

/*
 * Would uvn_detach(U), called by an environment thread now, sleep?  It
 * sleeps if it must flush with PGO_FREE a busy page, or write a page while
 * the vnode lock or the buffer is held.  What it flushes: the last
 * reference (kill, unless CANPERSIST), or, in the fixed code, sync's
 * reference being the only one left.
 */
static int
detach_blocks(void)
{
	int refs = U.u_obj.uo_refs - 1;
	int flush = 0;

	if (vmlock.rwl_owner != 0)
		return 1;
	if (refs != 0) {
#ifndef WS_TREE
		flush = refs == 1 && U.u_syncref &&
		    (U.u_flags & UVM_VNODE_CANPERSIST) == 0;
#endif
	} else if ((U.u_flags & UVM_VNODE_CANPERSIST) == 0)
		flush = 1;
	if (!flush)
		return 0;
	if (page_busy())
		return 1;
	if (page_needs_io() && !io_free())
		return 1;
	return 0;
}

/* would uvm_vnp_uncache(_range) as W calls it take its killing path? */
static int
uncache_kills(void)
{
	return (U.u_flags & UVM_VNODE_VALID) != 0 &&
	    (U.u_flags & UVM_VNODE_BLOCKED) == 0 && U.u_obj.uo_refs == 0;
}

static void
m_store(void)
{
	/* the write fault of the first store: the page is dirty */
	Pg->pg_flags &= ~PG_CLEAN;
	pmap_mod = 1;
	pg_ver = 1;
	if (newest < 1)
		newest = 1;
}

static void
x_attach(void)
{
	(void)uvn_attach(&V, PROT_READ);
	x_attached = 1;
}

/* SY: pc 0 lock and queue U, 1 flush and branch 1, 2 detach and unlock, 3 done */
static int sy_queued, sy_detach;

static int
env_done(int t)
{
	switch (env_kind[t]) {
	case K_M: return env_pc[t] == 2;
	case K_W: return env_pc[t] == 4;
	case K_SY: return env_pc[t] == 3;
	case K_X: return env_pc[t] == 2;
	}
	return 1;
}

static int
env_enabled(int t)
{
	int pc = env_pc[t];

	switch (env_kind[t]) {
	case K_M:
		if (pc == 0)	/* the store: a write fault on the page */
			return vmlock.rwl_owner == 0 && Pg != NULL &&
			    !page_busy();
		return kl_depth == 0 && !detach_blocks();
	case K_W:
		if (kl_depth != 0)
			return 0;
#ifdef W_AFTER_M
		if (pc == 0 && !m_fin)
			return 0;
#endif
		if (pc == 0)
			return vn_owner == 0;
		if (pc == 1)
			return buf_owner == 0;
		if (pc == 2)
			return vmlock.rwl_owner == 0;
		return 1;
	case K_SY:
		if (pc == 0)
			return uvn_sync_lock.rwl_owner == 0 && kl_depth == 0;
		if (pc == 1)
			return kl_depth == 0 && vmlock.rwl_owner == 0 &&
			    (!page_needs_io() || io_free());
		return kl_depth == 0 && !detach_blocks();
	case K_X:
		if (pc == 0)
			return vmlock.rwl_owner == 0 &&
			    (U.u_flags & UVM_VNODE_BLOCKED) == 0;
		return kl_depth == 0 && !detach_blocks();
	}
	return 0;
}

static void
env_step_pc(int t, int pc)
{
	switch (env_kind[t]) {
	case K_M:
		if (pc == 0) {
			m_store();
		} else {
			uvn_detach(&U.u_obj);
			m_fin = 1;
		}
		break;
	case K_W:
		if (pc == 0) {
			vn_owner = cur;
		} else if (pc == 1) {
			buf_owner = cur;
		} else if (pc == 2) {
			KERNEL_LOCK();
			w_in_uncache = 1;
			__CPROVER_assert(!uncache_kills(),
			    "scope: the uncache of W would take the persisting-uvn path");
#ifdef WS_TREE
			(void)uvm_vnp_uncache(&V);
#else
			(void)uvm_vnp_uncache_range(&V, 0, PAGE_SIZE);
#endif
			w_in_uncache = 0;
			KERNEL_UNLOCK();
		} else {
			/* ffs_write: data into the buffer, bdwrite */
			B_ver = 2;
			newest = 2;
			buf_owner = 0;
			vn_owner = 0;
			w_fin = 1;
		}
		break;
	case K_SY:
		/* uvm_vnp_sync's statements for the uvn U: pc 0 steps 1 and 2 */
		if (pc == 0) {
			rw_enter_write(&uvn_sync_lock);
			KERNEL_LOCK();
			if ((U.u_flags & UVM_VNODE_WRITEABLE) != 0 &&
			    (U.u_flags & UVM_VNODE_BLOCKED) == 0) {
				if (atomic_inc_int_nv(&U.u_obj.uo_refs) == 1)
					vref(&V);
#ifndef WS_TREE
				U.u_syncref = 1;
#endif
				sync_unit = 1;
				sy_queued = 1;
			}
			KERNEL_UNLOCK();
			if (!sy_queued) {
				rw_exit_write(&uvn_sync_lock);
				env_pc[t] = 3;
				return;
			}
		} else if (pc == 1) {
			/* step 3 up to the drop of the reference */
			KERNEL_LOCK();
			rw_enter(U.u_obj.vmobjlock, RW_WRITE);
			uvn_flush(&U.u_obj, 0, 0,
			    PGO_CLEANIT|PGO_ALLPAGES|PGO_DOACTCLUST);
			if (U.u_obj.uo_refs == 1 &&
			    (U.u_flags & UVM_VNODE_WRITEABLE)) {
				TAILQ_REMOVE(&uvn_wlist, &U, u_wlist);
				U.u_flags &= ~UVM_VNODE_WRITEABLE;
			}
#ifdef WS_TREE
			rw_exit(U.u_obj.vmobjlock);
			sy_detach = 1;
#else
			if (U.u_obj.uo_refs > 1) {
				U.u_syncref = 0;
				sync_unit = 0;
				atomic_dec_int(&U.u_obj.uo_refs);
				rw_exit(U.u_obj.vmobjlock);
			} else {
				rw_exit(U.u_obj.vmobjlock);
				sy_detach = 1;
			}
#endif
			KERNEL_UNLOCK();
			if (!sy_detach) {
				rw_exit_write(&uvn_sync_lock);
				env_pc[t] = 3;
				return;
			}
		} else {
			sync_unit = 0;
			uvn_detach(&U.u_obj);
			rw_exit_write(&uvn_sync_lock);
		}
		break;
	case K_X:
		if (pc == 0) {
			x_attach();
		} else {
			uvn_detach(&U.u_obj);
			x_attached = 0;
		}
		break;
	}
	env_pc[t] = pc + 1;
}

static void
env_step(int t)
{
	env_step_pc(t, env_pc[t]);
}

/* the steps that need no kernel lock, for R's points while it holds it */
static int
env_nokl_enabled(int t)
{
	if (env_kind[t] == K_M && env_pc[t] == 0)
		return vmlock.rwl_owner == 0 && Pg != NULL && !page_busy();
	if (env_kind[t] == K_X && env_pc[t] == 0)
		return vmlock.rwl_owner == 0 &&
		    (U.u_flags & UVM_VNODE_BLOCKED) == 0;
	return 0;
}

static void
env_run_nokl(void)
{
	int i, t;

	for (i = 0; i < ENV_BURST; i++) {
		if (!nondet_int())
			continue;
		for (t = 0; t < ENV_NTHR; t++) {
			if (nondet_bool() && env_nokl_enabled(t)) {
				in_env = 1;
				cur = TID_ENV(t);
				lw_ev(40 + t);
				env_step_pc(t, 0);
				cur = TID_R;
				in_env = 0;
				break;
			}
		}
	}
}

/* a step at a known pc, for a finish whose order the harness knows */
static void
env_do_at(int t, int pc)
{
	if (env_pc[t] != pc)
		return;
	__CPROVER_assert(env_enabled(t), "harness: finish step is enabled");
	in_env = 1;
	cur = TID_ENV(t);
	lw_ev(60 + t);
	env_step_pc(t, pc);
	__CPROVER_assert(kl_env == 0, "harness: env step gives up the kernel lock");
	cur = TID_R;
	in_env = 0;
}
