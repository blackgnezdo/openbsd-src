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
 *    "count equals the holders";
 *  - with sources rewritten by lockcheck.pl (run.sh), lock discipline:
 *    "map entry accessed with the map locked", "map timestamp read
 *    with the map locked", "object accessed while R keeps it from
 *    being freed" (vmobjlock, pgops, memt, uo_refs; R holds a
 *    reference, the object lock, the map with the entry, or the busy
 *    page), "page flags accessed with the object locked".  These make
 *    the other threads' steps commute with R's steps between its
 *    interleaving points, for the state those fields are.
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
 *  - sequential consistency, no MULTIPROCESSOR; R's accesses to state
 *    the other threads change, other than the fields lockcheck.pl
 *    wraps, are not checked to be protected.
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

/*
 * Lock-discipline check (run.sh, lockcheck.pl): an instrumented copy of
 * uvm_fault.c and uvm_aobj.c wraps each access to state the other
 * threads change in one of these; each asserts R holds what protects
 * that state, and returns its argument.
 */
struct vm_map_entry *ld_entry(struct vm_map_entry *);
struct vm_map *ld_map(struct vm_map *);
struct uvm_object *ld_obj(struct uvm_object *);
struct vm_page *ld_pg(struct vm_page *);
#define LD_ENTRY(e)	ld_entry(e)
#define LD_MAP(m)	ld_map(m)
#define LD_OBJ(o)	ld_obj(o)
#define LD_PG(pg)	ld_pg(pg)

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

#ifndef COW
#define COW		0	/* 1: copy-on-write entry with an amap */
#endif
#if COW
#include "uvm_anon.c"
#endif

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
static struct vm_map_entry *EP;	/* the entry: &E, or allocated (COW) */
static struct uvm_aobj *A;
static struct uvm_object *O;
static struct rwlock *L;	/* O's lock */
static struct vm_page PG;	/* O's page at offset 0 */
static int resident;		/* PG is in O */
static int freed;		/* O was freed */
static int extra;		/* another mapping holds a reference */

static int r_map;		/* R holds the map (read) */
static int r_obj;		/* R's mode on O's lock: 0, RW_READ, RW_WRITE */
static int r_ref;		/* references to O R took (pgo_reference) */
static int iters;		/* uvm_fault_check calls */
static int allocfail;

static int entry_present = 1;
static int u_pc;	/* 0: U1 next, 1: U2, 2: U3, 3: done */
static int p_pc;	/* 0: may busy, 1: holds the page busy, 2: done */
static int p_rounds;

#if COW
static struct vm_amap *AM;	/* the entry's amap */
static struct rwlock *AL;	/* its lock */
static struct vm_anon *SLOT;	/* its anon at offset 0 */
static int r_amap;		/* R's mode on AL */
static int amap_freed;
static struct vm_page PGA;	/* the anon page R allocates */
static int pga_alloc;
static int anonallocfail;
static int f_done;		/* F added an anon */
#endif

static int
r_busy(void)
{
	return (resident && (PG.pg_flags & PG_BUSY) && p_pc != 1);
}

/* the lock-discipline assertions (see LD_ENTRY above) */
struct vm_map_entry *
ld_entry(struct vm_map_entry *e)
{
	__CPROVER_assert(r_map, "map entry accessed with the map locked");
	return (e);
}

struct vm_map *
ld_map(struct vm_map *m)
{
	__CPROVER_assert(r_map, "map timestamp read with the map locked");
	return (m);
}

/*
 * O cannot be freed while R holds a reference, holds its lock, holds
 * the map with the entry (the entry's reference) or holds its page
 * busy (uao_detach waits for busy pages before uao_free).
 */
struct uvm_object *
ld_obj(struct uvm_object *o)
{
	if (o == O)
		__CPROVER_assert(r_ref > 0 || r_obj ||
		    (r_map && entry_present) || r_busy(),
		    "object accessed while R keeps it from being freed");
	return (o);
}

struct vm_page *
ld_pg(struct vm_page *pg)
{
	if (pg == &PG)
		__CPROVER_assert(r_obj,
		    "page flags accessed with the object locked");
	return (pg);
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
#if COW
		return (!r_amap);
#else
		return (1);
#endif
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
#if COW
		/* uvm_unmap_detach: amap_unref (last reference) */
		if (SLOT != NULL) {
			if (SLOT->an_page == &PGA)
				pga_alloc = 0;
			free(SLOT, M_TEMP, 0);
			SLOT = NULL;
		}
		free(AL, M_TEMP, 0);
		free(AM, M_TEMP, 0);
		amap_freed = 1;
#endif
		__CPROVER_assert(O->uo_refs > 0, "detach: count above 0");
		O->uo_refs--;
		u_pc = O->uo_refs == 0 ? 2 : 3;
#if COW
		/* uvm_mapent_free */
		free(EP, M_TEMP, 0);
#endif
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

#if COW
/* F: another thread's fault puts an anon at offset 0 (amap_add) */
static int
f_enabled(void)
{
	return (!f_done && entry_present && !r_amap && SLOT == NULL);
}

static void
f_step(void)
{
	SLOT = CBMC_NEW(struct vm_anon);
	SLOT->an_lock = AL;
	SLOT->an_ref = 1;
	f_done = 1;
}
#endif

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
#if COW
		else if (nondet_bool()) {
			if (f_enabled())
				f_step();
		}
#endif
	}
}

/* R's mode on a lock: O's lock, or (COW) the amap's */
static int *
lockmode(struct rwlock *rwl)
{
#if COW
	if (rwl == AL)
		return (&r_amap);
#endif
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
	__CPROVER_assert(address >= EP->start && address < EP->end,
	    "lookup inside the entry");
	/*
	 * *entry is &E on both outcomes: uvmfault_lookup reads it only on
	 * TRUE, and a pointer that is NULL on one path makes CBMC lose
	 * that ufi->entry is &E where the lookup succeeded.
	 */
	*entry = EP;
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
	ufi->entry = EP;
	ufi->mapv = map.timestamp;
	if (nondet_bool()) {
		/* needs-copy: everything unlocked, restart */
		vm_map_unlock_read(ufi->map);
		return (ERESTART);
	}
	flt->enter_prot = EP->protection;
	flt->pa_flags = 0;
	flt->narrow = TRUE;
	flt->npages = 1;
	flt->centeridx = 0;
	flt->startva = ufi->orig_rvaddr;
#if !COW
	*ranons = NULL;
#endif
	if (fault_type == VM_FAULT_WIRE) {
		/* uvm_fault.c 719-727 */
		flt->wired = TRUE;
		flt->access_type = flt->enter_prot;
		flt->upper_lock_type = RW_WRITE;
		flt->lower_lock_type = RW_WRITE;
	}
	if ((flt->access_type & PROT_WRITE) != 0)
		flt->lower_lock_type = RW_WRITE;
#if COW
	/* uvm_fault.c 828-835: the amap locked, its anon looked up */
	if ((flt->access_type & PROT_WRITE) != 0)
		flt->upper_lock_type = RW_WRITE;
	amap_lock(AM, flt->upper_lock_type);
	(*ranons)[0] = SLOT;
#endif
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
	(void)flags;
#if COW
	if (obj == NULL) {
		/* a page for R's new anon (uvmfault_promote) */
		__CPROVER_assert(anon != NULL && anon->an_lock == AL &&
		    r_amap == RW_WRITE,
		    "anon pagealloc with the amap write-locked");
		if (anonallocfail == 0 && nondet_bool()) {
			anonallocfail = 1;
			return (NULL);
		}
		__CPROVER_assert(!pga_alloc, "one anon page");
		pga_alloc = 1;
		PGA.uobject = NULL;
		PGA.uanon = anon;
		PGA.pg_flags = PG_BUSY | PG_FAKE | PG_CLEAN;
		anon->an_page = &PGA;
		return (&PGA);
	}
#endif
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
	resident = 1;
	PG.uobject = obj;
	PG.offset = off;
	PG.pg_flags = PG_BUSY | PG_FAKE | PG_CLEAN;
	return (&PG);
}

void
model_pagefree(struct vm_page *pg)
{
#if COW
	if (pg == &PGA) {
		__CPROVER_assert(pga_alloc && r_amap == RW_WRITE,
		    "anon pagefree with the amap write-locked");
		pga_alloc = 0;
		PGA.pg_flags = 0;
		if (PGA.uanon != NULL)		/* uvm_page.c 949 */
			PGA.uanon->an_page = NULL;
		PGA.uanon = NULL;
		return;
	}
#endif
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
#if COW
	if (pga_alloc && pa == PGA.phys_addr) {
		__CPROVER_assert(r_map && entry_present && r_amap == RW_WRITE,
		    "pmap_enter of the anon page with the map and the amap locked");
		return (nondet_bool() ? 0 : ENOMEM);
	}
#endif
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

#if COW
/* the anon fault (uvm_fault_upper) is not run: it maps and unlocks */
int
model_fault_upper(struct uvm_faultinfo *ufi, struct uvm_faultctx *flt,
    struct vm_anon **anons)
{
	(void)flt;
	(void)anons;
	__CPROVER_assert(r_map && r_amap, "upper fault with map and amap locked");
	uvmfault_unlockall(ufi, ufi->entry->aref.ar_amap, NULL);
	return (0);
}

/* amap_lookup: the anon at offset 0, with the amap locked */
struct vm_anon *
model_amap_lookup(struct vm_aref *aref, vaddr_t offset)
{
	(void)aref->ar_amap->am_ref;
	__CPROVER_assert(aref->ar_amap == AM && offset == 0, "O's amap slot");
	__CPROVER_assert(r_amap, "amap_lookup with the amap locked");
	return (SLOT);
}

/*
 * amap_add (replace 0): puts the anon in the slot, with the amap
 * write-locked; returns 1 when amap_chunk_get cannot allocate the
 * chunk (PR_NOWAIT, an amap of more than UVM_AMAP_CHUNK slots).
 */
int
model_amap_add(struct vm_aref *aref, vaddr_t offset, struct vm_anon *anon,
    boolean_t replace)
{
	(void)aref->ar_amap->am_ref;
	__CPROVER_assert(aref->ar_amap == AM && offset == 0 && !replace,
	    "O's amap slot");
	__CPROVER_assert(r_amap == RW_WRITE,
	    "amap_add with the amap write-locked");
	__CPROVER_assert(anon->an_lock == AL, "anon has the amap's lock");
	if (nondet_bool())
		return (1);
	__CPROVER_assert(SLOT == NULL, "amap_add: slot free");
	SLOT = anon;
	return (0);
}

/*
 * amap_populate: reads aref->ar_amap; a small amap (at most
 * UVM_AMAP_CHUNK slots) is left alone; otherwise amap_chunk_get
 * allocates a chunk (pool_get PR_WAITOK: may sleep) and links it into
 * the amap's chunk list and buckets.
 */
void
model_amap_populate(struct vm_aref *aref, vaddr_t offset)
{
	struct vm_amap *am = aref->ar_amap;

	(void)offset;
	(void)am->am_nslot;
	if (nondet_bool())
		return;
	env_run();
	__CPROVER_assert(r_amap == RW_WRITE,
	    "amap chunk list changed with the amap write-locked");
	am->am_ncused++;
}

void
model_pagecopy(struct vm_page *src, struct vm_page *dst)
{
	__CPROVER_assert(src == &PG && resident && r_obj && dst == &PGA,
	    "pagecopy of O's page with the object locked");
}
#endif

/* aobj_pager's pgo_reference and pgo_detach */
void
uao_reference(struct uvm_object *uobj)
{
	__CPROVER_assert(r_map && entry_present,
	    "pgo_reference by a holder");
	real_uao_reference(uobj);
	r_ref++;
}

void
uao_detach(struct uvm_object *uobj)
{
	env_run();
	__CPROVER_assert(!r_map && !r_obj && !r_busy(),
	    "pgo_detach with nothing locked");
	real_uao_detach(uobj);
	r_ref--;
}

int
main(void)
{
	int k;
	vm_prot_t access_type = nondet_bool() ? PROT_WRITE : PROT_READ;

	ci0.ci_curproc = &p0;
#if COW
	EP = CBMC_NEW(struct vm_map_entry);
	uvm_anon_pool.pr_size = sizeof(struct vm_anon);
	AL = CBMC_NEW(struct rwlock);
	AM = CBMC_NEW(struct vm_amap);
	AM->am_lock = AL;
	AM->am_ref = 1;
	AM->am_nslot = 1;
	PGA.phys_addr = 2 * PAGE_SIZE;
#else
	EP = &E;
#endif
	PG.phys_addr = PAGE_SIZE;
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

	EP->start = 0;
	EP->end = PAGE_SIZE;
	EP->offset = 0;
	EP->protection = PROT_READ | PROT_WRITE;
#if REAL_CHECK
	map.flags |= VM_MAP_PAGEABLE;
	map.min_offset = 0;
	map.max_offset = 2 * PAGE_SIZE;
	if (nondet_bool())
		EP->protection = PROT_READ;
	if (WIRE_FAULT && nondet_bool())
		EP->wired_count = 1;
#endif
	EP->etype = 0;
	EP->advice = MADV_NORMAL;
	EP->object.uvm_obj = O;
#if COW
	EP->etype = UVM_ET_COPYONWRITE;
	EP->aref.ar_pageoff = 0;
	EP->aref.ar_amap = AM;
#endif

	(void)uvm_fault(&map, 0, WIRE_FAULT && nondet_bool() ?
	    VM_FAULT_WIRE : VM_FAULT_INVALID, access_type);

	__CPROVER_assert(!r_map && !r_obj && !r_busy(),
	    "uvm_fault returns with nothing locked");
#if COW
	__CPROVER_assert(!r_amap, "uvm_fault returns with the amap unlocked");
#endif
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
