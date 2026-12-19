/*
 * Harness (fixed uao_swap_off, run with CBMC_OVERRIDE_DIR set to a directory
 * holding the fixed uvm_aobj.c):
 * as uvm/uao_detach_mt, but S's first step is the fixed code: the real
 * uao_list_ref(LIST_FIRST(&uao_list)), which skips an object whose last
 * reference is gone; if it finds none, S is done.
 *
 * uao_detach() of sys/uvm/uvm_aobj.c against a concurrent
 * uao_swap_off() and a concurrent holder, by explicit interleaving
 * (../uvmsched.h): uao_detach is real code (thread R), the others are
 * environment steps.
 *
 * Set-up: one anonymous object X on uao_list as uao_create leaves it
 * (uo_refs 1, no pages); that reference is R's (the last mapping or user
 * going away).  With hold (nondet) a holder H has one more (uo_refs 2).
 *
 * R: uao_detach(X).
 * Environment:
 *   S (t 0): swapctl(SWAP_OFF) walking uao_list in uao_swap_off, written
 *	with its statements in one step per lock section:
 *	  0 [uao_list_lock] aobj = LIST_FIRST(&uao_list); if there is one,
 *	    the real uao_reference(aobj) ("hold a reference on it, so it
 *	    cannot disappear"); X is the only object, so LIST_NEXT is NULL
 *	  1 [vmobjlock] rw_enter, uao_pagein (no pages: nothing), rw_exit
 *	  2 uao_detach(aobj), first step: atomic_dec_int_nv, no lock
 *	  3 (only if that reached 0) uao_detach's second step: the rest of
 *	    its statements [uao_list_lock, then vmobjlock]: LIST_REMOVE,
 *	    (no pages), uao_free
 *	If the list is empty at step 0, S is done.  uao_detach is split the
 *	same way as the kernel's: its decrement takes no lock.
 *   H (t 1, only with hold): a fault on H's mapping as the patch adds it
 *	to uvm_fault: the real uao_reference(X), then uao_detach(X)'s
 *	decrement (never the last reference: H keeps its own).
 *
 * Models: uao_free (replace) does what the kernel's does to the object
 * (KASSERT write lock held, rw_exit, uvm_obj_destroy, pool_put) without
 * the swap slot tables (X has none in use); free is CBMC's free, so any
 * access to X after it is a pointer-check failure.  RBT_ROOT of the
 * page tree is NULL (no pages).
 *
 * Properties:
 *   - no access to X after it is freed, no double free (pointer-check);
 *   - uao_reference's KASSERT(uo_refs > 0) (patch);
 *   - lock owners (uvmsched.h);
 *   - at the end, all threads done: X freed if and only if no reference
 *     is left (S drops its own), otherwise uo_refs is H's one and X is on
 *     uao_list.
 * With NO_SWAPOFF defined (target uvm/uao_holder_mt) S does not run:
 * only R and the holder H, both of which hold a reference.
 *
 * Not modelled: pages and swap slots, more than one object on uao_list,
 * the kernel object, interleaving inside S's and H's uao_detach.
 */
#include "cbmc_harness.h"

/*
 * uvmsched.h's mutexes record their owner as 1 (thread R) or 2 (the
 * environment), not a cpu: MUTEX_ASSERT_LOCKED checks that someone does.
 */
#include <sys/mutex.h>
#undef MUTEX_ASSERT_LOCKED
#define MUTEX_ASSERT_LOCKED(mtx)					\
	__CPROVER_assert((mtx)->mtx_owner != 0, "MUTEX_ASSERT_LOCKED")

#include "uvm_aobj.c"

#define ENV_NTHR	2
#define ENV_FINISH	7
#define ENV_BURST	6
static int env_enabled(int);
static void env_step(int);
static int env_done(int);
#include "../uvmsched.h"


/* replace _atomic_cas_uint: an interleaving point like the other atomics */
unsigned int
model_atomic_cas_uint(volatile unsigned int *p, unsigned int e,
    unsigned int n)
{
	unsigned int o;

	env_run();
	o = *p;
	if (o == e)
		*p = n;
	return o;
}

#undef free
void free(void *);		/* CBMC's, with the double-free check */

void
uvm_obj_init(struct uvm_object *uobj, const struct uvm_pagerops *pgops,
    int refs)
{
	uobj->vmobjlock = malloc(sizeof(struct rwlock), M_TEMP,
	    M_WAITOK | M_ZERO);
	uobj->pgops = pgops;
	RBT_INIT(uvm_objtree, &uobj->memt);
	uobj->uo_npages = 0;
	uobj->uo_refs = refs;
}

void
uvm_obj_destroy(struct uvm_object *uobj)
{
	free(uobj->vmobjlock);
}

/* replace _rb_root: the object has no pages */
void *
model_rb_root(const struct rb_type *t, struct rb_tree *rbt)
{
	return NULL;
}

static struct uvm_aobj *X;
static int	X_freed;

/* replace uao_free */
void
model_uao_free(struct uvm_aobj *aobj)
{
	struct uvm_object *uobj = &aobj->u_obj;

	KASSERT(UVM_OBJ_IS_AOBJ(uobj));
	KASSERT(rw_write_held(uobj->vmobjlock));
	rw_exit(uobj->vmobjlock);
	uvm_obj_destroy(uobj);
	if (aobj == X)
		X_freed = 1;
	free(aobj);
}

static int	hold;
static int	s_pc;
static struct uvm_aobj *s_aobj;
static int	h_pc;

static int
env_done(int t)
{
#ifdef NO_SWAPOFF
	if (t == 0)
		return 1;
#endif
	return t == 0 ? s_pc == 4 : h_pc == 2;
}

static int
env_enabled(int t)
{
	if (t == 0) {
		if (s_pc == 0)
			return uao_list_lock.mtx_owner == 0;
		if (s_pc == 1)
			return s_aobj->u_obj.vmobjlock->rwl_owner == 0;
		if (s_pc == 2)
			return 1;	/* atomic decrement */
		return uao_list_lock.mtx_owner == 0 &&
		    s_aobj->u_obj.vmobjlock->rwl_owner == 0;
	}
	return 1;		/* uao_reference, the decrement: no lock */
}

/*
 * uao_detach in two environment steps, its own statements: the
 * decrement (returns 1 if it was the last reference), then the rest.
 */
static int
env_uao_detach_dec(struct uvm_aobj *aobj)
{
	return atomic_dec_int_nv(&aobj->u_obj.uo_refs) == 0;
}

static void
env_uao_detach_destroy(struct uvm_aobj *aobj)
{
	mtx_enter(&uao_list_lock);
	LIST_REMOVE(aobj, u_list);
	mtx_leave(&uao_list_lock);
	rw_enter(aobj->u_obj.vmobjlock, RW_WRITE);
	/* no pages: RBT_ROOT is NULL */
	uao_free(aobj);
}

static void
env_step(int t)
{
	if (t == 0) {
		switch (s_pc) {
		case 0:
			mtx_enter(&uao_list_lock);
			if ((s_aobj = uao_list_ref(LIST_FIRST(&uao_list))) ==
			    NULL) {
				mtx_leave(&uao_list_lock);
				s_pc = 4;
				break;
			}
			__CPROVER_assert(LIST_NEXT(s_aobj, u_list) == NULL,
			    "harness: one aobj");
			mtx_leave(&uao_list_lock);
			s_pc = 1;
			break;
		case 1:
			rw_enter(s_aobj->u_obj.vmobjlock, RW_WRITE);
			rw_exit(s_aobj->u_obj.vmobjlock);
			s_pc = 2;
			break;
		case 2:
			s_pc = env_uao_detach_dec(s_aobj) ? 3 : 4;
			break;
		case 3:
			env_uao_detach_destroy(s_aobj);
			s_pc = 4;
			break;
		}
	} else {
		if (h_pc == 0)
			uao_reference(&X->u_obj);
		else
			__CPROVER_assert(!env_uao_detach_dec(X),
			    "H: not the last reference");
		h_pc++;
	}
}

int
main(void)
{
	env_off = 1;
	X = malloc(sizeof(*X), M_TEMP, M_WAITOK | M_ZERO);
	X->u_pages = 1;
	uvm_obj_init(&X->u_obj, &aobj_pager, 1);
	LIST_INSERT_HEAD(&uao_list, X, u_list);
	hold = nondet_int() & 1;
	if (hold)
		X->u_obj.uo_refs++;
	h_pc = hold ? 0 : 2;
	env_off = 0;

	uao_detach(&X->u_obj);			/* R */

	if (env_finish()) {
		if (!hold) {
			__CPROVER_assert(X_freed, "X freed when unreferenced");
		} else {
			__CPROVER_assert(!X_freed, "X alive while referenced");
			__CPROVER_assert(X->u_obj.uo_refs == 1,
			    "X: uo_refs == holders");
			__CPROVER_assert(LIST_FIRST(&uao_list) == X,
			    "X on uao_list");
		}
	} else
		__CPROVER_assert(0, "harness: environment finishes");
	return 0;
}
