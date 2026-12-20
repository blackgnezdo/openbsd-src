/*
 * uvm/fault_objref_real: uvm/fault_objref with the real lower fault
 * path and the real anonymous-object pager.  uvm_fault() keeps the
 * object of the entry it faults on alive while another thread unmaps
 * the entry and drops the entry's reference.
 *
 * R runs the real code of uvm_fault.c and uvm_aobj.c: uvm_fault,
 * uvm_fault_upper_lookup, uvm_fault_lower, uvm_fault_lower_lookup,
 * uvm_fault_lower_upgrade, uvm_fault_lower_io, uvmfault_unlockall,
 * uvmfault_unlockmaps, uvmfault_relock; and, through the object's
 * aobj_pager, uao_get (PGO_LOCKED lookup and the PGO_SYNCIO path with
 * page allocation, waits for busy pages and swap-in), uao_reference,
 * uao_detach and uao_free.  uvm_fault_check is a model (below), unless
 * REAL_CHECK is 1 (uvm/fault_objref_check): then uvm_fault_check and
 * uvmfault_lookup are real too, and uvm_map_lookup_entry is the model.
 *
 * Other threads, at R's interleaving points (env_run: before R blocks
 * on the map or object lock, and in every sleep: uvm_wait,
 * uvm_pagewait, uvm_swap_get, tsleep; up to ENV_BURST steps each):
 *  U  munmap(2) of the entry, as in uvm/fault_objref:
 *     U1 with the map write-locked (R holds no map lock): remove the
 *        entry, bump map->timestamp;
 *     U2 pgo_detach of the entry's reference: the count drops;
 *     U3 at count 0, what uao_detach does next, in one step that needs
 *        the object lock (R holds it in neither mode) and no busy page:
 *        free the resident page, then the object, its swap slot array
 *        and its lock;
 *  P  the page daemon (P_ROUNDS times, default 1): with the object
 *     write-locked, makes the resident page busy; later un-busies it,
 *     or frees it.
 * U finishes after R returns.
 *
 * Models of R's leaf functions (the "replace" file):
 *  - REAL_CHECK 0 only: uvm_fault_check: takes the map read lock (an
 *    interleaving point),
 *    EFAULT with nothing locked if the entry is gone, may return
 *    ERESTART unlocked (needs-copy); else the map stays read-locked,
 *    ufi->mapv = map->timestamp and flt is set up as uvm_fault_check
 *    does for one page of a shared (not copy-on-write) entry with no
 *    amap: lower_lock_type RW_WRITE for a write fault (uvm_fault.c 845),
 *    else as uvm_fault() left it (RW_READ on amd64, RW_WRITE after a
 *    failed upgrade); after MAXRESTART restarts it returns EFAULT;
 *    its outcomes (EFAULT with nothing locked, ERESTART unlocked,
 *    0 locked) are some of the real ones; EACCES, wired entries and
 *    the case 0 fault are not produced;
 *  - REAL_CHECK 1 only: uvm_map_lookup_entry (uvm_map.c): the map is
 *    at least read-locked (asserted).  Real outcomes: FALSE (no entry
 *    at the address, or a hole entry), TRUE with *entry the entry
 *    containing the address, and *entry is some entry or NULL when it
 *    returns FALSE (its only caller, uvmfault_lookup, does not read it
 *    then).  Model: *entry = &E always, TRUE while the
 *    entry is present, FALSE once U1 removed it, and FALSE after
 *    MAXRESTART+1 lookups (a bound on the restart loop: uvm_fault then
 *    returns EFAULT with nothing locked); no hole entries, and a
 *    lookup outside [E.start, E.end) is asserted absent;
 *  - rw_enter/rw_exit/rw_status on the object lock: R's mode is ghost
 *    state; RW_UPGRADE|RW_NOSLEEP may fail (another reader); each call
 *    reads the lock through R's pointer, so a freed lock is a pointer
 *    failure, as is reading uobj->vmobjlock of a freed object;
 *  - vm_map_lock_read/vm_map_unlock_read: ghost state;
 *  - uvm_pagelookup, uvm_pagealloc (busy, PG_FAKE; may fail once),
 *    uvm_pagefree, _rb_root (the object's page tree): one page, at
 *    offset 0;
 *  - uvm_pagewait: drops the object lock, sleeps, returns once the
 *    page daemon released the page; uvm_wait, tsleep_nsec: sleep;
 *    uvm_swap_get: sleep, may fail; uao_set_swslot: sets the slot
 *    (its KASSERT on the lock); uvm_pagewire: its KASSERT on the lock;
 *  - pmap_enter: may fail;
 *  - uvm_obj_destroy: frees the lock;
 *  - atomic operations are plain C (R's steps between interleaving
 *    points are atomic in this model).
 *
 * Properties:
 *  - no use of freed memory (pointer checks), the KASSERTs of the real
 *    code (DIAGNOSTIC), and the lock models' asserts (no recursion,
 *    release only when held);
 *  - "pmap_enter with the map and the object locked": the page R maps
 *    is in the object and the entry is still there;
 *  - "pgo_reference by a holder", "pgo_detach with nothing locked"
 *    (as in uvm/fault_objref; checked in front of the real
 *    uao_reference and uao_detach);
 *  - "uvm_fault returns with nothing locked" (no map or object lock,
 *    no page busy by R);
 *  - "munmap finishes", "object freed when the last holder goes",
 *    "count equals the holders".
 *
 * Not covered:
 *  - REAL_CHECK 0: uvm_fault_check and uvmfault_lookup (real in
 *    uvm/fault_objref_check, with the entry's protection arbitrary
 *    between read and read/write, and with WIRE_FAULT a wired count
 *    of 0 or 1);
 *  - REAL_CHECK 1: needs-copy entries (vm_map_upgrade, amap_copy: the
 *    entry's etype is 0), amaps, submaps, hole entries, entries of
 *    more than one page (nback = nforw = 0, so the MADV_SEQUENTIAL
 *    flush is not entered), a map other than one pageable map
 *    covering [0, 2 * PAGE_SIZE) with one entry, the case 0 fault
 *    (an entry with neither amap nor object), more than MAXRESTART+1
 *    lookups per fault (the model of uvm_map_lookup_entry returns FALSE);
 *  - the upper (anon) fault, amaps, promotion
 *    (copy-on-write entries), wired faults unless WIRE_FAULT is 1
 *    (uvm/fault_objref_wired), other pagers (uvn, udv:
 *    see uvm/fault_objref for the pgo_fault branch);
 *  - one object of one page, one entry, U, P and at most one other
 *    holder that does not go away; ENV_BURST, MAXRESTART and P_ROUNDS
 *    (each can be set by a target that includes this file); other
 *    readers of the object lock only as upgrade failures;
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
 * The real uao_reference and uao_detach are renamed (only where they
 * are defined or called, a function-like macro); aobj_pager points to
 * the uao_reference and uao_detach below, which check the ghost state
 * and call the real ones.
 */
#define uao_reference(u)	real_uao_reference(u)
#define uao_detach(u)		real_uao_detach(u)
#include "uvm_aobj.c"
#undef uao_reference
#undef uao_detach

#ifndef ENV_BURST
#define ENV_BURST	2
#endif
#ifndef MAXRESTART
#define MAXRESTART	2
#endif
#ifndef WIRE_FAULT
#define WIRE_FAULT	0	/* 1: the fault may be a VM_FAULT_WIRE fault */
#endif
#ifndef REAL_CHECK
#define REAL_CHECK	0	/* 1: uvm_fault_check is real (see above) */
#endif
#ifndef P_ROUNDS
#define P_ROUNDS	1	/* times the page daemon busies the page */
#endif

struct uvmexp uvmexp;


static struct vm_map map;
static struct vm_map_entry E;
static struct uvm_aobj *A;
static struct uvm_object *O;
static struct rwlock *L;	/* O's lock */
static struct vm_page PG;	/* O's page at offset 0 */
static int resident;		/* PG is in O */
static int freed;		/* O was freed */
static int extra;		/* another mapping holds a reference */

static int r_map;		/* R holds the map (read) */
static int r_obj;		/* R's mode on O's lock: 0, RW_READ, RW_WRITE */
static int iters;		/* uvm_fault_check calls */
static int allocfail;

static int entry_present = 1;
static int u_pc;	/* 0: U1 next, 1: U2, 2: U3, 3: done */
static int p_pc;	/* 0: may busy, 1: holds the page busy, 2: done */
static int p_rounds;

static int
r_busy(void)
{
	return (resident && (PG.pg_flags & PG_BUSY) && p_pc != 1);
}

static void
obj_free(void)
{
	mtx_enter(&uao_list_lock);
	LIST_REMOVE(A, u_list);
	mtx_leave(&uao_list_lock);
	free(A->u_swslots, M_UVMAOBJ, sizeof(int));
	free(L, M_TEMP, 0);
	free(A, M_TEMP, 0);
	freed = 1;
}

static int
u_enabled(void)
{
	switch (u_pc) {
	case 0:
		return (!r_map);
	case 1:
		return (1);
	case 2:
		return (!r_obj && !(resident && (PG.pg_flags & PG_BUSY)));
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
		u_pc = O->uo_refs == 0 ? 2 : 3;
		break;
	case 2:
		resident = 0;
		obj_free();
		u_pc = 3;
		break;
	}
}

static int
p_enabled(void)
{
	if (freed || r_obj)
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
			resident = 0;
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

/* O's lock, as R sees it */
int
model_rw_enter(struct rwlock *rwl, int flags)
{
	int op = flags & RW_OPMASK;

	(void)rwl->rwl_owner;
	__CPROVER_assert(rwl == L, "object lock");
	if (op == RW_UPGRADE) {
		__CPROVER_assert(r_obj == RW_READ, "upgrade of a read lock");
		if ((flags & RW_NOSLEEP) && nondet_bool())
			return (EBUSY);
		r_obj = RW_WRITE;
		return (0);
	}
	__CPROVER_assert(op == RW_READ || op == RW_WRITE, "rw_enter op");
	__CPROVER_assert(!r_obj, "object lock not taken twice");
	env_run();
	(void)rwl->rwl_owner;
	r_obj = op;
	return (0);
}

void
model_rw_exit(struct rwlock *rwl)
{
	(void)rwl->rwl_owner;
	__CPROVER_assert(rwl == L, "object lock");
	__CPROVER_assert(r_obj, "object lock released only when held");
	r_obj = 0;
}

int
model_rw_status(struct rwlock *rwl)
{
	(void)rwl->rwl_owner;
	__CPROVER_assert(rwl == L, "object lock");
	return (r_obj);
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

#if REAL_CHECK
/*
 * uvm_map_lookup_entry: see the top comment for the outcomes.
 * "restart bound": the code restarts only through uvm_fault_lower's
 * paths; a lookup beyond MAXRESTART+1 fails, so the loop ends.
 */
boolean_t
model_map_lookup_entry(struct vm_map *m, vaddr_t address,
    struct vm_map_entry **entry)
{
	__CPROVER_assert(m == &map, "the map");
	__CPROVER_assert(r_map, "uvm_map_lookup_entry with the map locked");
	__CPROVER_assert(address >= E.start && address < E.end,
	    "lookup inside the entry");
	/*
	 * *entry is &E on both outcomes: uvmfault_lookup reads it only on
	 * TRUE, and a pointer that is NULL on one path makes CBMC lose
	 * that ufi->entry is &E where the lookup succeeded.
	 */
	*entry = &E;
	if (!entry_present || iters++ > MAXRESTART)
		return (FALSE);
	return (TRUE);
}
#else
int
model_fault_check(struct uvm_faultinfo *ufi, struct uvm_faultctx *flt,
    struct vm_anon ***ranons, vm_fault_t fault_type)
{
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
	if (fault_type == VM_FAULT_WIRE) {
		/* uvm_fault.c 719-727 */
		flt->wired = TRUE;
		flt->access_type = flt->enter_prot;
		flt->upper_lock_type = RW_WRITE;
		flt->lower_lock_type = RW_WRITE;
	}
	if ((flt->access_type & PROT_WRITE) != 0)
		flt->lower_lock_type = RW_WRITE;
	return (0);
}
#endif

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
	(void)obj->uo_npages;
	(void)anon;
	(void)flags;
	__CPROVER_assert(obj == O && off == 0, "the page of O");
	__CPROVER_assert(r_obj == RW_WRITE,
	    "pagealloc with the object write-locked");
	__CPROVER_assert(!resident, "pagealloc of a resident page");
	if (allocfail == 0 && nondet_bool()) {
		allocfail = 1;
		return (NULL);
	}
	resident = 1;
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
	resident = 0;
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
model_swap_get(struct vm_page *pg, int slot, int flags)
{
	(void)pg;
	(void)slot;
	(void)flags;
	env_run();
	return (nondet_bool() ? VM_PAGER_OK : VM_PAGER_ERROR);
}

/* the KASSERT of uao_set_swslot; returns the old slot */
int
model_set_swslot(struct uvm_object *uobj, int pageidx, int slot)
{
	int old;

	(void)uobj->uo_refs;
	__CPROVER_assert(uobj == O && pageidx == 0, "the page of O");
	__CPROVER_assert(r_obj == RW_WRITE || uobj->uo_refs == 0,
	    "set_swslot with the object write-locked");
	old = A->u_swslots[0];
	A->u_swslots[0] = slot;
	return (old);
}

/* the KASSERT of uvm_pagewire (the page queues are not modelled) */
void
model_pagewire(struct vm_page *pg)
{
	__CPROVER_assert(pg == &PG && resident && r_obj == RW_WRITE,
	    "pagewire of O's page with the object write-locked");
	pg->wire_count++;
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

void
model_obj_destroy(struct uvm_object *uo)
{
	__CPROVER_assert(!resident, "obj_destroy with no pages");
	free(uo->vmobjlock, M_TEMP, 0);
	freed = 1;
}

/* aobj_pager's pgo_reference and pgo_detach */
void
uao_reference(struct uvm_object *uobj)
{
	__CPROVER_assert(r_map && entry_present,
	    "pgo_reference by a holder");
	real_uao_reference(uobj);
}

void
uao_detach(struct uvm_object *uobj)
{
	env_run();
	__CPROVER_assert(!r_map && !r_obj && !r_busy(),
	    "pgo_detach with nothing locked");
	real_uao_detach(uobj);
}

int
main(void)
{
	int k;
	vm_prot_t access_type = nondet_bool() ? PROT_WRITE : PROT_READ;

	ci0.ci_curproc = &p0;
	uvm_aobj_pool.pr_size = sizeof(struct uvm_aobj);

	A = CBMC_NEW(struct uvm_aobj);
	O = &A->u_obj;
	L = CBMC_NEW(struct rwlock);
	O->vmobjlock = L;
	O->pgops = &aobj_pager;
	extra = nondet_bool();
	O->uo_refs = 1 + extra;
	A->u_pages = 1;
	A->u_flags = 0;
	A->u_swslots = CBMC_NEW(int);
	A->u_swslots[0] = nondet_bool() ? 0 : 7;
	LIST_INSERT_HEAD(&uao_list, A, u_list);
	resident = nondet_bool();
	if (resident) {
		PG.uobject = O;
		PG.offset = 0;
		PG.pg_flags = PG_CLEAN;
	}

	E.start = 0;
	E.end = PAGE_SIZE;
	E.offset = 0;
	E.protection = PROT_READ | PROT_WRITE;
#if REAL_CHECK
	map.flags |= VM_MAP_PAGEABLE;
	map.min_offset = 0;
	map.max_offset = 2 * PAGE_SIZE;
	if (nondet_bool())
		E.protection = PROT_READ;
	if (WIRE_FAULT && nondet_bool())
		E.wired_count = 1;
#endif
	E.etype = 0;
	E.advice = MADV_NORMAL;
	E.object.uvm_obj = O;

	(void)uvm_fault(&map, 0, WIRE_FAULT && nondet_bool() ?
	    VM_FAULT_WIRE : VM_FAULT_INVALID, access_type);

	__CPROVER_assert(!r_map && !r_obj && !r_busy(),
	    "uvm_fault returns with nothing locked");
	/* U and P finish */
	for (k = 0; k < 3; k++) {
		if (p_pc == 1 && p_enabled())
			p_step();
		if (u_enabled())
			u_step();
	}
	__CPROVER_assert(u_pc == 3, "munmap finishes");
	__CPROVER_assert(freed == !extra,
	    "object freed when the last holder goes");
	if (!freed) {
		__CPROVER_assert(O->uo_refs == extra,
		    "count equals the holders");
		obj_free();
	}
	return (0);
}
