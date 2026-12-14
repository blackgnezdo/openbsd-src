/*
 * O3 fault-wait fix (fix4.diff = upc-fault-wait.diff; fix3.diff with
 * FIX=fix3.diff sh mk-copies.sh): bounded liveness, victim choice and
 * swap safety over every memory retry path of a fault.
 *
 * The policy functions are copied verbatim by extract.sh into
 * copies_fix.c (patched tree) or copies_tree.c (UPC without the diff,
 * -DTREE): uvmpd_fault_small, uvm_reclaim_fault_expired, uvm_reclaim_wait,
 * uvmpd_reclaim_wait, uvm_fault_anon_retry, uvm_fault_pmap_retry and
 * uvm_fault_amap_retry.  Everything they call is modelled below.
 *
 * Environment (more executions than the kernel has): every read of
 * uvmexp.free, pdfreed, the scan counters' increments, the worker
 * status, the expected-pages estimate and the resident size is chosen
 * afresh.  The 125 ms sleep returns 0 or EWOULDBLOCK.  Which retry path a
 * fault takes on each call is chosen afresh too.
 *
 * Exhaustion (E, an assumption that removes executions):
 *   swap full on every check; the pagedaemon completes >= 3 active and
 *   >= 3 inactive rounds between calls; pmap_enter fails with ENOMEM,
 *   not EBUSY (-DALLOW_EBUSY lifts this).  -DLOWFREE also assumes
 *   free <= reserve_kernel + 1 on every read (model2.c's E); without it
 *   free is arbitrary, which reaches the fallback waits.
 *
 * Actors: H is resident in >= npages/8 (the hog), S in less.  Each has a
 * fault that never succeeds, so it calls one retry path per round;
 * rounds are round robin in nondet order.  S starts in a nondet round
 * no earlier than H.  -DSONLY: S alone.  -DHIDLE: H holds its memory
 * but does not fault.
 *
 * LIVE_H  under E, H's fault gets ENOMEM within NROUNDS calls.
 * LIVE_S  (-DSONLY) under E, S's fault gets ENOMEM within NROUNDS.
 * VICTIM  under E, S's fault does not get ENOMEM while H is alive.
 * SWAP    always: no ENOMEM from a call whose last swap check found room.
 * COUNT   always: each retry call adds at most one to waits.
 * STEP    under E, each retry call returns ENOMEM or adds one to waits.
 *         With COUNT and ENOMEM at waits > limit this is the inductive
 *         form of LIVE: it gives the bound for any number of rounds,
 *         and is cheap to check (2 rounds).
 * BALANCE always: every return path leaves uvmpd_fault_waiters,
 *         uvmpd_reclaim_waiters and uvm_wait_counter as it found them
 *         (each update is one atomic op, so with this the count equals
 *         the number of faults inside msleep, on any interleaving).
 */
#include <assert.h>
#include <stddef.h>

typedef unsigned int u_int;
typedef unsigned long vaddr_t;
typedef int boolean_t;
#define TRUE	1
#define ENOMEM	12
#define EBUSY	16
#define EFAULT	14
#define EWOULDBLOCK	35
#define ERESTART	-1
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define KASSERT(x)	do { } while (0)
#define PVM	4
#define PNORELOCK	0x100
#define MSEC_TO_NSEC(m)	((m) * 1000000ULL)
#define RW_WRITE	1
#define PG_WANTED	0x2
#define PG_BUSY		0x1
#define PG_FAKE		0x4
#define UVM_PGA_USERESERVE	0x1
#define UPC
#define UVMPD_FAULT_WAITS	40
#define UVMPD_FAULT_SMALL	8
#define UVMPD_FAULT_SMALLX	4

#ifndef NROUNDS
#define NROUNDS	45
#endif

int nondet_int(void);
u_int nondet_uint(void);

struct uvm_reclaim_state {
	u_int active, inactive;
	u_int freed, completion;
	int free;
	u_int phase, rounds;
	u_int waits;
};
struct vmspace { int dummy; };
struct proc { struct vmspace *p_vmspace; };
struct vm_aref { int dummy; };
struct vm_map_entry { struct vm_aref aref; vaddr_t start; };
struct vm_map { struct pmap *pmap; };
struct uvm_faultinfo {
	struct vm_map *orig_map;
	struct vm_map_entry *entry;
	vaddr_t orig_rvaddr;
};
struct uvm_faultctx {
	boolean_t narrow;
	struct uvm_reclaim_state reclaim;
};
struct rwlock { int dummy; };
struct vm_amap { struct rwlock *am_lock; };
struct uvm_object { struct rwlock *vmobjlock; };
struct vm_anon { int an_ref; struct rwlock *an_lock; };
struct vm_page { int pg_flags; };

static struct {
	int free;
	u_int pdfreed;
	int reserve_kernel;
	int npages;
} uvmexp;
static struct proc proc_h, proc_s, pagedaemon;
static struct proc *curproc;
static struct { struct proc *pagedaemon_proc; int pagedaemon; int fpageqlock; } uvm;
static int uvmpd_reclaim_wait(struct uvm_reclaim_state *, const char *,
    int, int, int);
static int nowake;
static unsigned int uvm_wait_counter, uvmpd_reclaim_waiters;
static unsigned int uvmpd_fault_waiters, uvmpd_wait_generation;
static unsigned int uvmpd_fault_woken;
static int uvmpd_fault_woke, ticks, hz = 100;
#define UVMPD_FAULT_GRACE	MAX(2, hz / 50)	/* race.c checks its use */
#define MUTEX_ASSERT_LOCKED(m)	do { } while (0)

/* environment */
static int env_exhaust;
static u_int env_active, env_inactive;
static int cur_large;
static int swap_seen_free;	/* SWAP: the last check found room */

static int
env_free(void)
{
	int f = nondet_int();
	__CPROVER_assume(f >= 0 && f < 1000000);
#ifdef LOWFREE
	if (env_exhaust)
		__CPROVER_assume(f <= uvmexp.reserve_kernel + 1);
#endif
	return f;
}
#define atomic_load_sint(p)	env_free()
#define atomic_load_int(p)	nondet_uint()
#define atomic_inc_int(p)	((*(p))++)
#define atomic_dec_int(p)	((*(p))--)

static void
uvmpd_reclaim_snapshot(u_int *active, u_int *inactive, u_int *freed)
{
	*active = env_active;
	*inactive = env_inactive;
	*freed = nondet_uint();
}
static int
uvmpd_expected_pages(void)
{
	int p = nondet_int();
	__CPROVER_assume(p >= 0);
	return p;
}
static void
uvm_pc_reclaim_status(u_int *c, u_int *p)
{
	*c = nondet_uint();
	*p = nondet_uint();
}
static int
uvm_swapisfull(void)
{
	int full = nondet_int() != 0;
	if (env_exhaust)
		__CPROVER_assume(full);
	swap_seen_free = !full;
	return full;
}
static int
vm_resident_count(struct vmspace *vm)
{
	int r = nondet_int();
	__CPROVER_assume(r >= 0);
	if (cur_large)
		__CPROVER_assume(r >= uvmexp.npages / UVMPD_FAULT_SMALL);
	else
		__CPROVER_assume(r < uvmexp.npages / UVMPD_FAULT_SMALL);
	return r;
}
static void uvm_lock_fpageq(void) { }
static void uvm_unlock_fpageq(void) { }
static void wakeup(void *p) { }
static int
msleep_nsec(void *ident, void *mtx, int prio, const char *wmsg,
    unsigned long long nsecs)
{
	return nondet_int() ? EWOULDBLOCK : 0;
}
static void tsleep_nsec(void *ident, int prio, const char *wmsg,
    unsigned long long nsecs) { }
static void uvm_wait(const char *wmsg) { }
static void uvm_anwait(void) { }
static void amap_populate(struct vm_aref *aref, vaddr_t off) { }
static void amap_lock(struct vm_amap *a, int how) { }
static void amap_drop(struct vm_amap *a) { }
static void amap_hold(struct vm_amap *a) { }
static void uvm_page_busy_leave(struct vm_page *pg, int f) { }
#define UVM_PAGE_OWN(pg, s)	do { } while (0)
static void uvm_anfree(struct vm_anon *a) { }
#define counters_inc(c, i)	do { } while (0)
static void rw_exit(struct rwlock *l) { }
static void uvmfault_unlockall(struct uvm_faultinfo *u, struct vm_amap *a,
    struct uvm_object *o) { }

#ifdef TREE
static int uvm_reclaim_fault_expired(struct uvm_reclaim_state *s) { return 0; }
#include "copies_tree.c"
#else
#ifndef COPIES
#define COPIES "copies_fix.c"	/* -DCOPIES='"mut/x/copies_fix.c"' */
#endif
#include COPIES
#endif

/* One memory retry of `large`'s fault, on a path the environment picks. */
static int
one_retry(struct uvm_faultctx *flt, int large)
{
	struct vm_map map = { 0 };
	struct vm_map_entry entry = { 0 };
	struct uvm_faultinfo ufi = { &map, &entry, 0 };
	struct rwlock lk;
	struct vm_amap amap = { &lk };
	struct vm_anon anon = { 1, &lk };
	struct vm_page pg = { PG_BUSY };
	u_int before = flt->reclaim.waits;
	int path = nondet_int(), error, r;

	curproc = large ? &proc_h : &proc_s;
	cur_large = large;
	swap_seen_free = 0;
	switch (path) {
	case 0:		/* page allocation failed (flt_noram3) */
		r = uvm_fault_anon_retry(flt, 0);
		break;
	case 1:		/* anon/amap metadata allocation failed */
		r = uvm_fault_anon_retry(flt, 1);
		break;
	case 2:		/* pmap_enter failed (flt_pmfail1/2) */
		error = nondet_int();
#ifdef ALLOW_EBUSY
		__CPROVER_assume(error == ENOMEM || error == EBUSY ||
		    (env_exhaust ? 0 : error == EFAULT));
#else
		__CPROVER_assume(error == ENOMEM ||
		    (env_exhaust ? 0 : error == EFAULT || error == EBUSY));
#endif
		r = uvm_fault_pmap_retry(&ufi, flt, error, "flt_pmfail1");
		break;
	default:	/* amap_add failed (flt_noamap) */
		r = uvm_fault_amap_retry(&ufi, flt, &amap, NULL, &anon, &pg);
		break;
	}
	assert(flt->reclaim.waits - before <= 1 &&
	    "COUNT: one retry counted more than once");
	assert(!(env_exhaust && r != ENOMEM && flt->reclaim.waits == before) &&
	    "STEP: a retry under exhaustion was not counted");
	assert(uvmpd_fault_waiters == 0 && uvmpd_reclaim_waiters == 0 &&
	    uvm_wait_counter == 0 &&
	    "BALANCE: a waiter count left raised or lowered");
	assert(!(r == ENOMEM && swap_seen_free) &&
	    "SWAP: ENOMEM although swap had room");
	return r;
}

static void
env_setup(void)
{
	uvm.pagedaemon_proc = &pagedaemon;
	proc_h.p_vmspace = (struct vmspace *)&proc_h;
	proc_s.p_vmspace = nondet_int() ? (struct vmspace *)&proc_s : NULL;
	uvmexp.reserve_kernel = nondet_int();
	__CPROVER_assume(uvmexp.reserve_kernel > 0 &&
	    uvmexp.reserve_kernel < 1000);
	uvmexp.npages = nondet_int();
	__CPROVER_assume(uvmexp.npages >= 8 && uvmexp.npages < 100000000);
	env_exhaust = nondet_int() != 0;
	env_active = nondet_uint();
	env_inactive = nondet_uint();
}

#ifdef INDUCT
/*
 * One retry from an arbitrary state (any waits, phase, rounds, snapshots):
 * a superset of the states a fault reaches.  With STEP and COUNT this
 * proves the bounds for any number of rounds:
 * EXPIRE  under E, a call that starts with waits >= limit returns ENOMEM
 *         (limit 40 for H, 160 for S), so H fails by its 41st call and S
 *         by its 161st;
 * EARLY   under E, S gets ENOMEM only from expiry (waits >= 160 before
 *         the call), so S outlives H when S starts no earlier than H and
 *         H faults at least once per round as S does.
 */
int
main(void)
{
	struct uvm_faultctx f;
	u_int before;
	int large = nondet_int() != 0, r;

	env_setup();
	f.narrow = 0;
	f.reclaim.active = nondet_uint();
	f.reclaim.inactive = nondet_uint();
	f.reclaim.freed = nondet_uint();
	f.reclaim.completion = nondet_uint();
	f.reclaim.free = nondet_int();
	f.reclaim.phase = nondet_uint();
	__CPROVER_assume(f.reclaim.phase <= 2);
	f.reclaim.rounds = nondet_uint();
	__CPROVER_assume(f.reclaim.rounds <= 2);
	f.reclaim.waits = before = nondet_uint();
	__CPROVER_assume(before <= UVMPD_FAULT_WAITS * UVMPD_FAULT_SMALLX);
	r = one_retry(&f, large);
	assert(!(env_exhaust && before >= (large ? UVMPD_FAULT_WAITS :
	    UVMPD_FAULT_WAITS * UVMPD_FAULT_SMALLX) && r != ENOMEM) &&
	    "EXPIRE: a fault past its limit was not failed");
	assert(!(env_exhaust && !large && r == ENOMEM &&
	    before < UVMPD_FAULT_WAITS * UVMPD_FAULT_SMALLX) &&
	    "EARLY: a small process failed before its limit");
	return 0;
}
#else
int
main(void)
{
	struct uvm_faultctx h = { 0 }, s = { 0 };	/* uvm_fault memsets */
	int h_alive, s_alive, s_start, i, n, hfirst, r;

	env_setup();
	s_start = nondet_int();
	__CPROVER_assume(s_start >= 0 && s_start < NROUNDS);
#if defined(SONLY) || defined(HIDLE)
	h_alive = 0;
#else
	h_alive = 1;
#endif
	s_alive = 1;

	for (i = 0; i < NROUNDS; i++) {
		hfirst = nondet_int() != 0;
		if (hfirst && h_alive && one_retry(&h, 1) == ENOMEM)
			h_alive = 0;
		if (s_alive && i >= s_start) {
			r = one_retry(&s, 0);
			if (r == ENOMEM) {
				s_alive = 0;
#ifdef HIDLE
				assert(!env_exhaust &&
				    "VICTIM: small process killed while the "
				    "idle hog lives");
#else
				assert(!(env_exhaust && h_alive) &&
				    "VICTIM: small process killed while the "
				    "hog lives");
#endif
			}
		}
		if (!hfirst && h_alive && one_retry(&h, 1) == ENOMEM)
			h_alive = 0;
		/* the pagedaemon's scans during the 125 ms sleeps */
		n = nondet_int();
		__CPROVER_assume(n >= 0 && n < 100);
		if (env_exhaust)
			__CPROVER_assume(n >= 3);
		env_active += n;
		n = nondet_int();
		__CPROVER_assume(n >= 0 && n < 100);
		if (env_exhaust)
			__CPROVER_assume(n >= 3);
		env_inactive += n;
	}
#if defined(SONLY)
	assert(!(env_exhaust && s_start == 0 && s_alive) &&
	    "LIVE_S: small process never failed under exhaustion");
#elif !defined(HIDLE)
	assert(!(env_exhaust && h_alive) &&
	    "LIVE_H: hog never failed under exhaustion");
#endif
	return 0;
}
#endif
