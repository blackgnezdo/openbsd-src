/*
 * uvm/fault_objref: uvm_fault() keeps the backing object of the entry
 * it faults on alive for as long as it uses it, while another thread
 * unmaps the entry and drops the entry's reference.
 *
 * R is the real uvm_fault() (the ERESTART loop and the lines around
 * the lower fault; the patch that takes a reference there is
 * patch.diff).  U is a thread doing munmap(2) of the entry, two steps:
 *  U1  with the map write-locked: remove the entry, bump the map
 *      version (uvm_unmap_remove; the entry structure itself is not
 *      freed here, R reads it only with the map locked);
 *  U2  pgo_detach() of the entry's reference: the count drops; at 0
 *      the object is freed once no thread holds its lock and no page
 *      of it is busy (uao_detach, uvn_detach and udv_detach all take
 *      vmobjlock; uao_detach and uvn_detach wait for busy pages).
 * U1 runs only while R holds no map lock, U2 (the free) only while R
 * holds no object lock and no busy page.  U steps run at R's
 * interleaving points (env_run): before R takes a lock, at each of
 * its sleeps, and before its pgo_detach; up to ENV_BURST steps each;
 * U finishes after R returns.
 *
 * The callees of uvm_fault() are models of what they do with the map,
 * the object and its lock, from reading uvm_fault.c 1.174 (line numbers
 * of that file):
 *  - uvm_fault_check: returns EFAULT if the entry is gone, with
 *    nothing locked (uvmfault_lookup); otherwise 0 with the map
 *    read-locked and ufi->mapv set; may return ERESTART unlocked
 *    (needs-copy, 750);
 *  - uvm_fault_upper_lookup: FALSE (no anon: the lower fault, which is
 *    the branch the patch changes);
 *  - uvm_fault_lower: object lock taken with the map locked; then
 *    either a resident page (unlockall, 0), or uvm_fault_lower_io:
 *    map unlocked (1603), pgo_get with the object locked (1613), which
 *    may drop the object lock and sleep (uao_get: uvm_wait,
 *    uvm_pagewait; uvn_get: uvm_wait) and takes it again, and returns
 *    with it unlocked; VM_PAGER_AGAIN: sleep, ERESTART (1624); error:
 *    EIO (1628); OK: a busy page; relock of the map (1636), the
 *    object lock again (1650), the page un-busied (1664), ERESTART if
 *    the map version changed (1672), else unlockall and 0;
 *  - pgo_fault (udv_fault, drm_fault): called with map and object
 *    locked; unlockall; may sleep in uvm_wait and return ERESTART.
 * Every use of the object by R in these models is a real access
 * through R's pointer (uobj->vmobjlock), so a use after U2 freed the
 * object is CBMC's own pointer failure.
 *
 * Properties:
 *  - no use of the object after it is freed (pointer checks);
 *  - "pgo_reference by a holder": when R references the object the
 *    count is above 0 (the pagers' KASSERT) and R holds the map lock
 *    with the entry present, so the entry's reference is still held;
 *  - "pgo_detach with nothing locked": R holds no map and no object
 *    lock and no busy page when it detaches (the detach functions take
 *    vmobjlock and may sleep);
 *  - "object freed when the last holder goes": after U finishes, the
 *    object is freed iff no holder is left, and otherwise the count
 *    equals the holders.
 *
 * Not covered:
 *  - the models above stand for uvm_fault_check, uvm_fault_lower(_io)
 *    and the pagers' pgo_get and pgo_fault; their lock and return
 *    behaviour is from reading; the upper (anon) fault is not run;
 *  - one object, one entry, one unmapping thread, at most one other
 *    holder (a second mapping) that does not go away; ENV_BURST;
 *  - R's restarts are bounded (MAXRESTART); the kernel lock is not
 *    modelled (U's steps need the object lock whenever R holds the
 *    kernel lock, in the pgo_fault branch);
 *  - sequential consistency.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <uvm/uvm.h>
#include "cbmc_harness.h"

#include "uvm_fault.c"

#ifndef ENV_BURST
#define ENV_BURST	2
#endif
#define MAXRESTART	2

struct uvmexp uvmexp;

static struct vm_map map;
static struct vm_map_entry E;
static struct uvm_object *O;
static int freed;		/* U2 freed O */
static int extra;		/* another mapping holds a reference */

static int r_map;		/* R holds the map (read) */
static int r_obj;		/* R holds O's vmobjlock */
static int r_busy;		/* R holds a busy page of O */
static int restarts;

static int entry_present = 1;
static unsigned int map_ts;
static int u_pc;		/* 0: U1 next, 1: U2 next, 2: free pending, 3: done */

/* the part of pgo_detach the free waits for */
static int
u_enabled(void)
{
	switch (u_pc) {
	case 0:
		return (!r_map);
	case 1:
		return (!r_obj);
	case 2:
		return (!r_obj && !r_busy);
	default:
		return (0);
	}
}

static void
obj_free(void)
{
	free(O->vmobjlock, M_TEMP, sizeof(struct rwlock));
	free(O, M_TEMP, sizeof(*O));
	freed = 1;
}

static void
u_step(void)
{
	switch (u_pc) {
	case 0:
		entry_present = 0;
		map_ts++;
		u_pc = 1;
		break;
	case 1:
		__CPROVER_assert(O->uo_refs > 0, "detach: count above 0");
		O->uo_refs--;
		u_pc = O->uo_refs == 0 ? 2 : 3;
		break;
	case 2:
		obj_free();
		u_pc = 3;
		break;
	}
}

static void
env_run(void)
{
	int k;

	for (k = 0; k < ENV_BURST; k++)
		if (nondet_bool() && u_enabled())
			u_step();
}

/* R's object lock: rw_enter/rw_exit of uobj->vmobjlock */
int
model_rw_enter(struct rwlock *rwl, int flags)
{
	(void)flags;
	env_run();
	__CPROVER_assert(!r_obj, "object lock not taken twice");
	__CPROVER_assert(rwl != NULL, "object lock exists");
	r_obj = 1;
	return (0);
}

void
model_rw_exit(struct rwlock *rwl)
{
	(void)rwl;
	__CPROVER_assert(r_obj, "object lock released only when held");
	r_obj = 0;
}

static void
r_unlockall(struct uvm_object *uobj)
{
	if (r_obj)
		rw_exit(uobj->vmobjlock);
	r_map = 0;
}

int
model_fault_check(struct uvm_faultinfo *ufi, struct uvm_faultctx *flt,
    struct vm_anon ***ranons, vm_fault_t fault_type)
{
	(void)ranons;
	(void)fault_type;
	env_run();
	if (!entry_present)
		return (EFAULT);
	if (restarts < MAXRESTART && nondet_bool()) {
		restarts++;
		return (ERESTART);
	}
	r_map = 1;
	ufi->map = ufi->orig_map;
	ufi->entry = &E;
	ufi->mapv = map_ts;
	flt->npages = 1;
	flt->centeridx = 0;
	flt->startva = ufi->orig_rvaddr;
	return (0);
}

boolean_t
model_upper_lookup(struct uvm_faultinfo *ufi, const struct uvm_faultctx *flt,
    struct vm_anon **anons, struct vm_page **pages)
{
	(void)ufi;
	(void)flt;
	(void)anons;
	(void)pages;
	__CPROVER_assert(r_map, "upper lookup with the map locked");
	return (FALSE);
}

int
model_fault_lower(struct uvm_faultinfo *ufi, struct uvm_faultctx *flt,
    struct vm_page **pages)
{
	struct uvm_object *uobj = ufi->entry->object.uvm_obj;
	int locked;

	(void)flt;
	(void)pages;
	__CPROVER_assert(r_map, "lower fault with the map locked");
	rw_enter(uobj->vmobjlock, RW_WRITE);
	if (nondet_bool()) {
		/* resident page: mapped, everything unlocked */
		r_unlockall(uobj);
		return (0);
	}

	/* uvm_fault_lower_io: map unlocked, pgo_get with the object */
	r_map = 0;
	if (nondet_bool()) {
		/* pgo_get sleeps: object lock dropped and taken again */
		rw_exit(uobj->vmobjlock);
		env_run();
		rw_enter(uobj->vmobjlock, RW_WRITE);
	}
	switch (nondet_uint() % 3) {
	case 0:
		/* VM_PAGER_AGAIN: pgo_get returned unlocked; sleep */
		rw_exit(uobj->vmobjlock);
		env_run();
		if (restarts < MAXRESTART) {
			restarts++;
			return (ERESTART);
		}
		return (EIO);
	case 1:
		rw_exit(uobj->vmobjlock);
		return (EIO);
	default:
		/* VM_PAGER_OK: a busy page, the object unlocked */
		r_busy = 1;
		rw_exit(uobj->vmobjlock);
		break;
	}

	/* uvmfault_relock */
	env_run();
	locked = ufi->mapv == map_ts;
	if (locked)
		r_map = 1;
	/* pg->uobject's lock; the page is released */
	rw_enter(uobj->vmobjlock, RW_WRITE);
	r_busy = 0;
	if (!locked || restarts >= MAXRESTART) {
		rw_exit(uobj->vmobjlock);
		r_map = 0;
		if (!locked && restarts < MAXRESTART) {
			restarts++;
			return (ERESTART);
		}
		return (EFAULT);
	}
	r_unlockall(uobj);
	return (0);
}

/* udv_fault, drm_fault: unlock everything, may sleep and restart */
static int
model_pgo_fault(struct uvm_faultinfo *ufi, vaddr_t vaddr,
    vm_page_t *pps, int npages, int centeridx, vm_fault_t fault_type,
    vm_prot_t access_type, int flags)
{
	struct uvm_object *uobj = ufi->entry->object.uvm_obj;

	__CPROVER_assert(r_map && r_obj, "pgo_fault with map and object locked");
	r_unlockall(uobj);
	if (nondet_bool()) {
		env_run();	/* uvm_wait("udv_fault") */
		if (restarts < MAXRESTART) {
			restarts++;
			return (ERESTART);
		}
	}
	return (nondet_bool() ? 0 : EACCES);
}

static void
model_pgo_reference(struct uvm_object *uobj)
{
	__CPROVER_assert(uobj->uo_refs > 0, "pgo_reference: count above 0");
	__CPROVER_assert(r_map && entry_present,
	    "pgo_reference by a holder");
	uobj->uo_refs++;
}

static void
model_pgo_detach(struct uvm_object *uobj)
{
	env_run();
	__CPROVER_assert(!r_map && !r_obj && !r_busy,
	    "pgo_detach with nothing locked");
	__CPROVER_assert(uobj->uo_refs > 0, "detach: count above 0");
	uobj->uo_refs--;
	if (uobj->uo_refs == 0)
		obj_free();
}

static const struct uvm_pagerops ops_get = {
	.pgo_reference = model_pgo_reference,
	.pgo_detach = model_pgo_detach,
};

static const struct uvm_pagerops ops_fault = {
	.pgo_reference = model_pgo_reference,
	.pgo_detach = model_pgo_detach,
	.pgo_fault = model_pgo_fault,
};

int
main(void)
{
	int error, k;

	O = CBMC_NEW(struct uvm_object);
	O->vmobjlock = CBMC_NEW(struct rwlock);
	O->pgops = nondet_bool() ? &ops_get : &ops_fault;
	extra = nondet_bool();
	O->uo_refs = 1 + extra;
	E.object.uvm_obj = O;

	error = uvm_fault(&map, 0, VM_FAULT_INVALID, PROT_READ);
	(void)error;

	__CPROVER_assert(!r_map && !r_obj && !r_busy,
	    "uvm_fault returns with nothing locked");
	/* U finishes */
	for (k = 0; k < 3; k++)
		if (u_enabled())
			u_step();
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
