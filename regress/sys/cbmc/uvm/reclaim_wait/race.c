/*
 * The reserve rule of fix4.diff: page cache window allocations
 * (UVM_PGA_USERESERVE | UVM_PGA_PCRESERVE) leave the kernel reserve to a
 * page fault that sleeps in uvmpd_reclaim_wait() or woke from it within
 * UVMPD_FAULT_GRACE ticks.  Who gets the pages reclaim frees.
 *
 * UVMPD_FAULT_GRACE and uvmpd_fault_yield() are copied verbatim by
 * extract.sh (copies_flag.c).  pmr_take() is the admission test of
 * uvm_pmr_getpages() for one page as fix4.diff leaves it, written by hand:
 * it runs under the fpageq lock, as do the fault's increment, and its
 * decrement with the wakeup time, so each event below is atomic.
 * -DTREE: page cache passes UVM_PGA_USERESERVE alone (the UPC tree).
 * fix3.diff's version (flag read outside the lock, no grace) is in the
 * history of this file; its results are in README-fix3.txt.
 *
 * Events, one per step, chosen by the environment:
 *   reclaim frees a page; a clock tick; a page cache allocation (the code
 *   under test); fault F starts waiting (it read free <= reserve_kernel
 *   + 1), wakes (any free can wake it: it sleeps on &uvmexp.free), or
 *   refaults and retries with flags 0, waiting again on failure;
 *   -DKALLOC another UVM_PGA_USERESERVE allocation (kernel objects).
 * hz, ticks (wrapping), and the last wakeup of any earlier fault are
 * arbitrary at the start.
 * -DPROMPT assumes F retries within UVMPD_FAULT_GRACE ticks of waking.
 *
 * RSV          no page cache allocation takes a page with free <=
 *              reserve_kernel + 1 while F sleeps.
 * RSV_INFAULT  ... nor between F's wakeup and its retry, within the grace.
 * PROG         once free >= reserve_kernel + 1 while F is in its fault
 *              and reclaim then frees a page, F's retry, if it is the
 *              next allocation, gets it.
 */
#include <assert.h>

typedef unsigned int u_int;
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MUTEX_ASSERT_LOCKED(m)	do { } while (0)
#define UVM_PLA_USERESERVE	0x0040
#define UVM_PLA_PCRESERVE	0x0080

#ifndef NSTEPS
#define NSTEPS	12
#endif

int nondet_int(void);
u_int nondet_uint(void);

static struct {
	int free;
	int reserve_kernel;
	int reserve_pagedaemon;
} uvmexp;
static struct { int fpageqlock; } uvm;
static int hz, ticks;
static unsigned int uvmpd_fault_waiters;	/* [F] */
static unsigned int uvmpd_fault_woken;		/* [F] */
static int uvmpd_fault_woke;			/* [F] */

#ifndef TREE
#ifndef FLAGCOPY
#define FLAGCOPY "copies_flag.c"	/* -DFLAGCOPY='"mut/x/copies_flag.c"' */
#endif
#include FLAGCOPY
#endif

static int f_waiting;		/* F sleeps (counted) */
static int f_waking;		/* F woke and has not retried */
static int f_woke_at;
static int f_armed;		/* F in its fault and free reached rk + 1 */
static int last_free;		/* the last event freed a page after arming */

/* uvm_pmr_getpages() admission for one page, fpageq locked. */
static int
pmr_take(int flags)
{
	last_free = 0;
	if (uvmexp.free <= uvmexp.reserve_kernel + 1 &&
	    (!(flags & UVM_PLA_USERESERVE)
#ifndef TREE
	    || ((flags & UVM_PLA_PCRESERVE) && uvmpd_fault_yield())
#endif
	    ))
		return 0;
	if (uvmexp.free <= uvmexp.reserve_pagedaemon + 1)
		return 0;
	uvmexp.free--;
	return 1;
}

static int
in_grace(void)
{
	return (u_int)ticks - (u_int)f_woke_at <= (u_int)MAX(2, hz / 50);
}

static void
pcache_alloc(void)
{
	int before = uvmexp.free, took;

#ifdef TREE
	took = pmr_take(UVM_PLA_USERESERVE);
#else
	took = pmr_take(UVM_PLA_USERESERVE | UVM_PLA_PCRESERVE);
#endif
	assert(!(took && before <= uvmexp.reserve_kernel + 1 && f_waiting) &&
	    "RSV: page cache took a reserve page while a fault sleeps");
	assert(!(took && before <= uvmexp.reserve_kernel + 1 && f_waking &&
	    in_grace()) &&
	    "RSV_INFAULT: page cache took a reserve page between the "
	    "fault's wakeup and its retry");
}

static void
fault_sleep(void)
{
	f_waiting = 1;
	uvmpd_fault_waiters++;
}

static void
env_step(void)
{
	int e = nondet_int(), was_free = last_free, armed = f_armed, got;

	last_free = 0;
	switch (e) {
	case 0:		/* reclaim frees one page */
		uvmexp.free++;
		last_free = armed;
		break;
	case 1:		/* a clock tick */
		ticks = (int)((u_int)ticks + 1);	/* wraps, as in hardclock */
#ifdef PROMPT
		__CPROVER_assume(!(f_waking && !in_grace()));
#endif
		last_free = was_free;
		break;
	case 2:		/* F read free at the reserve and sleeps */
		__CPROVER_assume(!f_waiting && !f_waking &&
		    uvmexp.free <= uvmexp.reserve_kernel + 1);
		fault_sleep();
		break;
	case 3:		/* F wakes: timeout or a free */
		__CPROVER_assume(f_waiting);
		f_waiting = 0;
		uvmpd_fault_waiters--;
		uvmpd_fault_woken = ticks;
		uvmpd_fault_woke = 1;
		f_waking = 1;
		f_woke_at = ticks;
		last_free = was_free;
		break;
	case 4:		/* F refaults and retries with flags 0 */
		__CPROVER_assume(f_waking);
		f_waking = 0;
		got = pmr_take(0);
		if (was_free)
			assert(got && "PROG: F lost the page reclaim freed");
		if (got)
			f_armed = 0;
		else
			fault_sleep();
		break;
#ifdef KALLOC
	case 5:
		(void)pmr_take(UVM_PLA_USERESERVE);
		break;
#endif
	default:
		pcache_alloc();
		break;
	}
	if ((f_waiting || f_waking) &&
	    uvmexp.free >= uvmexp.reserve_kernel + 1)
		f_armed = 1;
}

int
main(void)
{
	int i;

	uvmexp.reserve_pagedaemon = 32;		/* uvm_page.c */
	uvmexp.reserve_kernel = 64;
	uvmexp.free = nondet_int();
	__CPROVER_assume(uvmexp.free >= 0 && uvmexp.free <= 70);
	hz = nondet_int();
	__CPROVER_assume(hz >= 1 && hz <= 10000);
	ticks = nondet_int();
	uvmpd_fault_woken = nondet_uint();
	uvmpd_fault_woke = nondet_int() != 0;
	for (i = 0; i < NSTEPS; i++)
		env_step();
	return 0;
}
