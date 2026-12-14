/*
 * fix3 (uvm_pc_alloc_reserve_flag): who gets the pages reclaim frees while
 * a page fault waits at the kernel reserve.
 *
 * uvm_pc_alloc_reserve_flag() is copied verbatim by extract.sh (copies_fix.c);
 * -DTREE uses the tree's constant UVM_PGA_USERESERVE.  The page allocator's
 * admission test is uvm_pmr_getpages() for one page (uvm_pmemrange.c):
 * fail if free <= reserve_kernel + 1 without UVM_PLA_USERESERVE, or
 * free <= reserve_pagedaemon + 1 outside the pagedaemon.
 *
 * State: free, uvmpd_fault_waiters (the fix's counter; the fault's
 * increment and decrement are each atomic and paired on every path, which
 * model3.c checks as BALANCE).  Each step the environment picks one event:
 *   - reclaim frees one page;
 *   - a page cache window allocation (the code under test);
 *   - the fault F starts waiting (after reading free <= reserve_kernel + 1),
 *     wakes (its decrement follows msleep at once; any free wakes it,
 *     since it sleeps on &uvmexp.free), or refaults and retries its page
 *     allocation with flags 0, waiting again on failure;
 *   - -DKALLOC: a kernel-object or other UVM_PGA_USERESERVE allocation.
 * -DRACY lets any other event run between each shared load in the page
 * cache allocation and its admission test (the flag is read without the
 * fpageq lock that the admission test holds).  -DRACY_ONLY=n restricts
 * those to event n, to name the window behind a counterexample.
 *
 * RSV   a page cache allocation does not take a page from the kernel
 *       reserve (free <= reserve_kernel + 1 before it) while F sleeps.
 * RSV_INFAULT (-DRSV_INFAULT) nor between F's wakeup and its retry.
 *
 * -DHOLD is a variant, not the diff: the fault stays counted from its
 * first wait until its allocation succeeds (or it fails), instead of only
 * while asleep.
 * PROG  once free >= reserve_kernel + 1 while F waits, and reclaim then
 *       frees a page, F's retry right after that free succeeds.
 */
#include <assert.h>

typedef unsigned int u_int;
#define UPC
#define UVM_PGA_USERESERVE	0x1

#ifndef NSTEPS
#define NSTEPS	8
#endif

int nondet_int(void);

static struct {
	int free;
	int reserve_kernel;
	int reserve_pagedaemon;
} uvmexp;
static unsigned int uvmpd_fault_waiters;

static int f_waiting;		/* F is between its increment and decrement */
static int f_waking;		/* F woke and has not retried yet */
static int f_armed;		/* F waits and free reached reserve_kernel + 1 */
static int last_free;		/* the previous event freed a page after arming */
static int in_hook;

static void env_step(int);

static int
hook_load_free(void)
{
#ifdef RACY
	env_step(1);
#endif
	return uvmexp.free;
}
static unsigned int
hook_load_waiters(void)
{
#ifdef RACY
	env_step(1);
#endif
	return uvmpd_fault_waiters;
}
#define atomic_load_sint(p)	hook_load_free()
#define atomic_load_int(p)	hook_load_waiters()

#ifdef TREE
static int uvm_pc_alloc_reserve_flag(void) { return UVM_PGA_USERESERVE; }
#else
#include "copies_flag.c"
#endif

/* uvm_pmr_getpages() admission for one page, under the fpageq lock. */
static int
pmr_take(int userreserve)
{
	last_free = 0;		/* PROG: F's retry was not the next attempt */
	if (uvmexp.free <= uvmexp.reserve_kernel + 1 && !userreserve)
		return 0;
	if (uvmexp.free <= uvmexp.reserve_pagedaemon + 1)
		return 0;
	uvmexp.free--;
	return 1;
}

static void
pcache_alloc(void)
{
	int flag, before, took;

	flag = uvm_pc_alloc_reserve_flag();
#ifdef RACY
	env_step(1);
#endif
	before = uvmexp.free;
	took = pmr_take(flag & UVM_PGA_USERESERVE);
	assert(!(took && before <= uvmexp.reserve_kernel + 1 && f_waiting) &&
	    "RSV: page cache took a reserve page while a fault sleeps");
#ifdef RSV_INFAULT
	assert(!(took && before <= uvmexp.reserve_kernel + 1 && f_waking) &&
	    "RSV_INFAULT: page cache took a reserve page between the "
	    "fault's wakeup and its retry");
#endif
}

static void
check_arm(void)
{
	if ((f_waiting || f_waking) &&
	    uvmexp.free >= uvmexp.reserve_kernel + 1)
		f_armed = 1;
}

/* One event.  Nested (from a hook): no page cache allocation of its own. */
static void
env_step(int nested)
{
	int e = nondet_int(), was_free = last_free, armed = f_armed, got;

	last_free = 0;
#ifdef RACY_ONLY
	if (nested)
		__CPROVER_assume(e == 0 || e == RACY_ONLY);
#endif
	switch (e) {
	case 0:		/* nothing */
		last_free = was_free;
		break;
	case 1:		/* reclaim frees one page */
		uvmexp.free++;
		last_free = armed;	/* freed after F was armed */
		break;
	case 2:		/* F reads free at the reserve and starts waiting */
		__CPROVER_assume(!f_waiting &&
		    uvmexp.free <= uvmexp.reserve_kernel + 1);
		f_waiting = 1;
		uvmpd_fault_waiters++;
		break;
	case 3:		/* F's 125 ms sleep ends or a free wakes it */
		__CPROVER_assume(f_waiting);
#ifndef HOLD
		uvmpd_fault_waiters--;
#endif
		f_waiting = 0;
		f_waking = 1;
		last_free = was_free;
		break;
	case 5:		/* F refaults and retries its allocation with flags 0 */
		__CPROVER_assume(f_waking);
		f_waking = 0;
		got = pmr_take(0);
		if (was_free)
			assert(got && "PROG: F lost the page reclaim freed");
		if (!got) {	/* free <= reserve_kernel + 1: wait again */
			f_waiting = 1;
#ifndef HOLD
			uvmpd_fault_waiters++;
#endif
		} else {
			f_armed = 0;
#ifdef HOLD
			uvmpd_fault_waiters--;
#endif
		}
		break;
#ifdef KALLOC
	case 4:		/* a kernel allocation with the reserve */
		(void)pmr_take(1);
		break;
#endif
	default:
		__CPROVER_assume(!nested);
		pcache_alloc();
		break;
	}
	check_arm();
}

int
main(void)
{
	int i;

	uvmexp.reserve_pagedaemon = 32;		/* uvm_page.c */
	uvmexp.reserve_kernel = 64;
	uvmexp.free = nondet_int();
	__CPROVER_assume(uvmexp.free >= 0 && uvmexp.free <= 70);
	for (i = 0; i < NSTEPS; i++)
		env_step(0);
	return 0;
}
