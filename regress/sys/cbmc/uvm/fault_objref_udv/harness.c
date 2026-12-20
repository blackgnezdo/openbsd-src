/*
 * uvm/fault_objref_udv: uvm/fault_objref with the real uvm_fault()
 * pgo_fault branch and the real device pager.  uvm_fault() keeps the
 * device object of the entry it faults on alive while another thread
 * unmaps the entry, and while another thread attaches the same device
 * (udv_attach's UVM_DEVICE_HOLD protocol).
 *
 * R runs the real code of uvm_fault.c and uvm_device.c: uvm_fault
 * (the ERESTART loop; the pgo_fault branch with rw_enter(vmobjlock,
 * RW_WRITE) and KERNEL_LOCK; with the patch the pgo_reference before
 * it and the pgo_detach after it), uvm_fault_upper_lookup (no amap: it
 * returns FALSE and sets pages[0] = NULL), uvmfault_unlockall,
 * uvmfault_unlockmaps, and, through uvm_deviceops, udv_fault, and
 * (as the pgo_reference and pgo_detach of the object, behind the
 * checking wrappers below) udv_reference and udv_detach with its
 * UVM_DEVICE_HOLD/WANTED handling, LIST_REMOVE and free.
 * uvm_fault_check is a model.  udv_attach is real code that R does not
 * call; thread A below does what its found-existing path does, in
 * steps.
 *
 * Other threads, at R's interleaving points (env_run: before R blocks
 * on the map or object lock, in uvm_wait and msleep, and before the
 * pgo_detach; up to ENV_BURST steps each, none is allowed too):
 *  U  munmap(2) of the entry: the entry's pgo_detach as a step
 *     machine, each step atomic and enabled when the locks the real
 *     code holds at that point are free:
 *     U1 (R holds no map lock): remove the entry, map->timestamp++;
 *     U2 (R does not hold the object lock): rw_enter, decrement; if
 *        the count is not 0, rw_exit and done; else U3 follows with
 *        the object lock held (R's rw_enter then waits: it runs U3);
 *     U3 (udv_lock free): mtx_enter; if UVM_DEVICE_HOLD: set WANTED,
 *        increment again, rw_exit, mtx_leave and sleep (U4);
 *        else LIST_REMOVE, mtx_leave, rw_exit, free the lock and the
 *        object;
 *     U4: enabled when HOLD is clear: goes on at U2.
 *  A  udv_attach of the same device by another mmap, at most once:
 *     A0 (udv_lock free): if the device is no longer on udv_list A is
 *        done without a reference (the real code would make a new
 *        object, which is not this one); else set HOLD (HOLD set by
 *        someone else: A would sleep, it is not enabled; HOLD is only
 *        ever set by A here, so it does not happen);
 *     A1 (R does not hold the object lock, U not in U3): rw_enter,
 *        uo_refs++, rw_exit; A now holds a reference;
 *     A2 (udv_lock free): clear WANTED and HOLD.
 *  An extra holder: another mapping of the object with its own
 *  reference that never goes away (nondeterministic).
 * U and A finish after R returns (final order nondeterministic).
 *
 * Models of R's leaf functions (the "replace" file), real outcomes and
 * model:
 *  - uvm_fault_check: real: EFAULT with nothing locked (entry gone,
 *    protection, ...), ERESTART with nothing locked (needs-copy), or 0
 *    with the map read-locked and ufi, flt set up; EACCES, amaps,
 *    copy-on-write promotion and wired faults.  Model: takes the map
 *    read lock (an interleaving point); EFAULT if the entry is gone;
 *    nondeterministic ERESTART; after MAXRESTART restarts EFAULT
 *    (a bound); else 0 with the map locked, ufi->entry = &E,
 *    ufi->mapv, flt: one page (npages 1, centeridx 0, narrow), no
 *    amap, enter_prot = the entry's.  The entry's etype is
 *    copy-on-write or not (nondeterministic), which uvm_fault_check
 *    would resolve with an amap; here there is none, so the
 *    copy-on-write entry reaches the udv_fault test for it;
 *  - rw_enter, rw_exit, rw_status on the object lock: real: blocking
 *    acquisition, release, ownership; model: R's mode is ghost state,
 *    the call reads the lock through R's pointer (a freed lock is a
 *    pointer failure), env_run() before the acquisition, a waiting
 *    acquisition runs U3 if U holds the lock; RW_UPGRADE is not used
 *    by this code and is asserted absent;
 *  - vm_map_lock_read_ln, vm_map_unlock_read_ln: ghost state, with
 *    env_run() before the lock (real: blocks while a writer holds it);
 *  - mtx_enter, mtx_leave on udv_lock: real: spin for the mutex;
 *    model: ghost r_udv, asserts not recursive and held on release;
 *    no env_run, since R does not block there (the steps of U and A
 *    are atomic and take the mutex only inside a step);
 *  - msleep_nsec (only from udv_detach, with PNORELOCK): real: sleep
 *    and wake up at the wakeup of udv_attach's step A2 or of
 *    udv_detach; model: R gives up udv_lock (asserts it holds it and
 *    holds no object lock and no map lock), env_run(), and is woken
 *    only when HOLD is clear: if A still holds HOLD, A (or U) runs
 *    until it is clear.  Not covered: wakeups without HOLD clear (the
 *    code retries at "again" either way);
 *  - uvm_wait: sleep without locks (asserted), env_run();
 *  - pmap_enter: real: 0 or failure with PMAP_CANFAIL; model: asserts
 *    the map and the object are locked by R and the entry is present,
 *    nondeterministic 0 or ENOMEM;
 *  - uvm_obj_destroy: real: rw_obj_free of the lock; model: frees the
 *    lock (asserts the object has no pages);
 *  - cdevsw[0].d_mmap (the device's mmap routine, called by udv_fault
 *    for the page): returns -1 or a page address, nondeterministically;
 *  - atomic operations are plain C; the other functions without body
 *    are in "nobody": counters_inc, uvmfault_update_stats (statistics
 *    through per-CPU counters), pmap_update (nothing to model),
 *    wakeup (the sleepers are modelled by the enabling conditions);
 *  - major(x) is redefined as 0 for uvm_device.c, so udv_fault's
 *    cdevsw[major(device)] is cdevsw[0] (the device is major 0): with the
 *    index computed from the object's u_device, which U may have freed on
 *    some paths, CBMC 6.8 aborts (boolbv_map invariant) in the solver
 *    conversion; the read of u_device itself is still checked;
 *  - the call through mapfn is bound to model_mmap (fptargets: udv_fault
 *    has one function pointer call), not to enodev and nullop, whose
 *    addresses udv_attach takes;
 *  - KERNEL_LOCK, KERNEL_UNLOCK, KERNEL_ASSERT_LOCKED are empty
 *    without MULTIPROCESSOR.
 *
 * Properties:
 *  - no use of freed memory (pointer checks: reads of the lock and of
 *    the object through R's, U's and A's pointers), the KASSERTs of
 *    the real code (DIAGNOSTIC), the lock models' asserts;
 *  - "pmap_enter with the map and the object locked";
 *  - "pgo_reference by a holder" (the map locked, the entry present,
 *    count above 0) and "pgo_detach with nothing locked" (no map,
 *    object lock or udv_lock held by R), checked in front of the real
 *    udv_reference and udv_detach;
 *  - "msleep with only udv_lock", "woken when HOLD is clear";
 *  - "uvm_fault returns with nothing locked" (map, object lock,
 *    udv_lock);
 *  - "munmap finishes", "attach finishes", "object freed when the last
 *    holder goes" (freed iff neither the extra holder nor A's
 *    reference is left), "count equals the holders".
 *
 * Not covered:
 *  - drm objects (udv_attach_drm, NDRM 0), MULTIPROCESSOR and the
 *    kernel lock (U's steps are enabled by the object lock alone),
 *    the creation of a device object by udv_attach (A does only the
 *    found-existing path);
 *  - uvm_fault_check (a model), the anon fault, amaps, copy-on-write
 *    promotion, wired faults, the lower fault with uvn or aobj
 *    objects (uvm/fault_objref_real for aobj; the other pagers only
 *    at model level in uvm/fault_objref);
 *  - bounds: one object, one entry, one page (npages 1), one unmapping
 *    thread, one attaching thread, at most one extra holder; ENV_BURST
 *    steps at each blocking point; MAXRESTART restarts; interleavings
 *    other than at those points (steps of U and A are atomic, R is
 *    atomic between them);
 *  - sequential consistency.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/conf.h>
#include <sys/atomic.h>
#include <sys/queue.h>
#include <uvm/uvm.h>
#include <uvm/uvm_device.h>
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
 * The real udv_reference and udv_detach (static) are renamed, only
 * where they are defined, declared or called (a function-like macro);
 * uvm_deviceops names them without a call, so it points to the
 * wrappers below, which are declared here first.
 */
static void udv_reference(struct uvm_object *);
static void udv_detach(struct uvm_object *);
#define udv_reference(u)	real_udv_reference(u)
#define udv_detach(u)		real_udv_detach(u)
/* the device's major is 0: cdevsw[major(device)] is cdevsw[0] */
#undef major
#define major(x)	((void)(x), 0)
#include "uvm_device.c"
#undef udv_reference
#undef udv_detach

#ifndef ENV_BURST
#define ENV_BURST	2
#endif
#ifndef MAXRESTART
#define MAXRESTART	2
#endif

#define DEV		0	/* the device: major 0, minor 0 */

struct uvmexp uvmexp;

/* the device switch: one device */
paddr_t model_mmap(dev_t, off_t, int);
struct cdevsw cdevsw[1] = { { .d_mmap = model_mmap } };

static struct vm_map map;
static struct vm_map_entry E;
static struct uvm_device *UD;
static struct uvm_object *O;
static struct rwlock *L;	/* O's lock */
static int freed;		/* O was freed */
static int extra;		/* another mapping holds a reference */

static int r_map;		/* R holds the map (read) */
static int r_obj;		/* R's mode on O's lock: 0, RW_READ, RW_WRITE */
static int r_udv;		/* R holds udv_lock */
static int iters;		/* uvm_fault_check calls */
static int entry_present = 1;

enum { U1, U2, U3, U4, UDONE };
enum { A0, A1, A2, ADONE };
static int u_pc, a_pc;
static int a_ref;		/* A holds a reference */
static struct uvm_device *a_u;	/* the object A found */

static int
a_enabled(void)
{
	struct uvm_device *lcv;

	switch (a_pc) {
	case A0:
		if (r_udv)
			return (0);
		LIST_FOREACH(lcv, &udv_list, u_list) {
			if (DEV == lcv->u_device)
				break;
		}
		return (lcv == NULL || !(lcv->u_flags & UVM_DEVICE_HOLD));
	case A1:
		return (!r_obj && u_pc != U3);
	case A2:
		return (!r_udv);
	default:
		return (0);
	}
}

static void
a_step(void)
{
	struct uvm_device *lcv;

	switch (a_pc) {
	case A0:
		LIST_FOREACH(lcv, &udv_list, u_list) {
			if (DEV == lcv->u_device)
				break;
		}
		if (lcv == NULL) {
			a_pc = ADONE;
		} else {
			lcv->u_flags |= UVM_DEVICE_HOLD;
			a_u = lcv;
			a_pc = A1;
		}
		break;
	case A1:
		/* rw_enter(lcv->u_obj.vmobjlock), count++, rw_exit */
		(void)a_u->u_obj.vmobjlock->rwl_owner;
		a_u->u_obj.uo_refs++;
		a_ref = 1;
		a_pc = A2;
		break;
	case A2:
		a_u->u_flags &= ~(UVM_DEVICE_WANTED|UVM_DEVICE_HOLD);
		a_pc = ADONE;
		break;
	}
}

static int
u_enabled(void)
{
	switch (u_pc) {
	case U1:
		return (!r_map);
	case U2:
		return (!r_obj);
	case U3:
		return (!r_udv);
	case U4:
		return (!freed && !(UD->u_flags & UVM_DEVICE_HOLD));
	default:
		return (0);
	}
}

static void
u_step(void)
{
	switch (u_pc) {
	case U1:
		entry_present = 0;
		map.timestamp++;
		u_pc = U2;
		break;
	case U2:
		/* rw_enter(vmobjlock, RW_WRITE); atomic_dec_int_nv */
		(void)UD->u_obj.vmobjlock->rwl_owner;
		__CPROVER_assert(UD->u_obj.uo_refs > 0,
		    "detach: count above 0");
		UD->u_obj.uo_refs--;
		u_pc = UD->u_obj.uo_refs != 0 ? UDONE : U3;
		break;
	case U3:
		/* mtx_enter(&udv_lock) with the object lock held */
		if (UD->u_flags & UVM_DEVICE_HOLD) {
			UD->u_flags |= UVM_DEVICE_WANTED;
			UD->u_obj.uo_refs++;
			u_pc = U4;
		} else {
			LIST_REMOVE(UD, u_list);
			free(L, M_TEMP, 0);
			free(UD, M_TEMP, sizeof(*UD));
			freed = 1;
			u_pc = UDONE;
		}
		break;
	case U4:
		u_pc = U2;
		break;
	}
}

static void
env_run(void)
{
	int k, u, a;

	for (k = 0; k < ENV_BURST; k++) {
		if (nondet_bool())
			continue;
		u = u_enabled();
		a = a_enabled();
		if (u && a) {
			if (nondet_bool())
				u_step();
			else
				a_step();
		} else if (u)
			u_step();
		else if (a)
			a_step();
	}
}

/* O's lock, as R sees it */
int
model_rw_enter(struct rwlock *rwl, int flags)
{
	int op = flags & RW_OPMASK;

	(void)rwl->rwl_owner;
	__CPROVER_assert(rwl == L, "object lock");
	__CPROVER_assert(op == RW_READ || op == RW_WRITE, "rw_enter op");
	__CPROVER_assert(!r_obj, "object lock not taken twice");
	env_run();
	/* U holds the lock in U3: R waits until it lets go */
	if (u_pc == U3)
		u_step();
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

void
model_mtx_enter(struct mutex *mtx)
{
	__CPROVER_assert(mtx == &udv_lock, "udv_lock");
	__CPROVER_assert(!r_udv, "udv_lock not taken twice");
	r_udv = 1;
}

void
model_mtx_leave(struct mutex *mtx)
{
	__CPROVER_assert(mtx == &udv_lock, "udv_lock");
	__CPROVER_assert(r_udv, "udv_lock released only when held");
	r_udv = 0;
}

/* only udv_detach sleeps here, with PNORELOCK: R gives up udv_lock */
int
model_msleep(const volatile void *ident, struct mutex *mtx, int prio,
    const char *wmesg, uint64_t nsecs)
{
	int k;

	(void)wmesg;
	(void)nsecs;
	__CPROVER_assert(mtx == &udv_lock && ident == UD, "msleep on udv");
	__CPROVER_assert(prio & PNORELOCK, "msleep with PNORELOCK");
	__CPROVER_assert(r_udv && !r_obj && !r_map,
	    "msleep with only udv_lock");
	r_udv = 0;
	env_run();
	/* woken up when HOLD is clear: the holder runs to its end */
	for (k = 0; k < 4 && (UD->u_flags & UVM_DEVICE_HOLD); k++) {
		if (a_enabled())
			a_step();
		else if (u_enabled())
			u_step();
	}
	__CPROVER_assert(!(UD->u_flags & UVM_DEVICE_HOLD),
	    "woken when HOLD is clear");
	return (0);
}

void
model_uvm_wait(const char *wmsg)
{
	(void)wmsg;
	__CPROVER_assert(!r_map && !r_obj && !r_udv, "uvm_wait with no locks");
	env_run();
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
	__CPROVER_assert(r_map && entry_present && r_obj == RW_WRITE,
	    "pmap_enter with the map and the object locked");
	return (nondet_bool() ? 0 : ENOMEM);
}

void
model_obj_destroy(struct uvm_object *uo)
{
	__CPROVER_assert(uo->uo_npages == 0, "obj_destroy with no pages");
	free(uo->vmobjlock, M_TEMP, 0);
	freed = 1;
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
	return (0);
}

/* cdevsw[0].d_mmap: a page address or -1 */
paddr_t
model_mmap(dev_t dev, off_t off, int prot)
{
	(void)dev;
	(void)off;
	(void)prot;
	return (nondet_bool() ? (paddr_t)-1 : (paddr_t)PAGE_SIZE);
}

/* uvm_deviceops' pgo_reference and pgo_detach */
static void
udv_reference(struct uvm_object *uobj)
{
	__CPROVER_assert(r_map && entry_present && uobj->uo_refs > 0,
	    "pgo_reference by a holder");
	real_udv_reference(uobj);
}

static void
udv_detach(struct uvm_object *uobj)
{
	env_run();
	__CPROVER_assert(!r_map && !r_obj && !r_udv,
	    "pgo_detach with nothing locked");
	real_udv_detach(uobj);
}

/* U and A run to the end, in a nondeterministic order */
static void
finish_all(void)
{
	int k, u, a;

	for (k = 0; k < 10; k++) {
		u = (!freed || u_pc == UDONE) ? u_enabled() : 0;
		a = a_enabled();
		if (u && a) {
			if (nondet_bool())
				u_step();
			else
				a_step();
		} else if (u)
			u_step();
		else if (a)
			a_step();
	}
}

int
main(void)
{
	int holders;
	vm_prot_t access_type = nondet_bool() ? PROT_WRITE : PROT_READ;

	ci0.ci_curproc = &p0;

	UD = CBMC_NEW(struct uvm_device);
	O = &UD->u_obj;
	L = CBMC_NEW(struct rwlock);
	O->vmobjlock = L;
	O->pgops = &uvm_deviceops;
	extra = nondet_bool();
	O->uo_refs = 1 + extra;
	UD->u_flags = 0;
	UD->u_device = DEV;
	LIST_INSERT_HEAD(&udv_list, UD, u_list);

	E.start = 0;
	E.end = PAGE_SIZE;
	E.offset = 0;
	E.protection = PROT_READ | PROT_WRITE;
	E.etype = UVM_ET_OBJ | (nondet_bool() ? UVM_ET_COPYONWRITE : 0);
	E.advice = MADV_NORMAL;
	E.object.uvm_obj = O;
	map.flags |= VM_MAP_PAGEABLE;

	(void)uvm_fault(&map, 0, VM_FAULT_INVALID, access_type);

	__CPROVER_assert(!r_map && !r_obj && !r_udv,
	    "uvm_fault returns with nothing locked");
	finish_all();
	__CPROVER_assert(u_pc == UDONE, "munmap finishes");
	__CPROVER_assert(a_pc == ADONE, "attach finishes");
	holders = extra + a_ref;
	__CPROVER_assert(freed == (holders == 0),
	    "object freed when the last holder goes");
	if (!freed) {
		__CPROVER_assert(O->uo_refs == holders,
		    "count equals the holders");
		LIST_REMOVE(UD, u_list);
		free(L, M_TEMP, 0);
		free(UD, M_TEMP, sizeof(*UD));
	}
	return (0);
}
