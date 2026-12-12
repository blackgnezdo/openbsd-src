/*
 * O3, second fix (fix2.diff): which process the fault path kills.
 *
 * uvmpd_reclaim_wait() and uvm_reclaim_fault_expired() are copied from the
 * UPC tree with fix2.diff applied.  Every counter they read is chosen by
 * the environment on each read, as in model.c.
 *
 * Two faulting processes: H, resident in at least 1/8 of memory (the
 * hog), and S, small (a heartbeat's vmstat).  Each keeps one fault
 * failing (no page it allocates ever sticks) and so calls in once per
 * 125 ms sleep: rounds are round robin, in nondet order within a round.
 * Each call is either the reclaim wait or one of the fault's fallback
 * waits (uvm_anwait, pmap_populate, amap_populate), which only count.
 * S's fault starts in a nondet round, no earlier than H's.
 *
 * Exhaustion (E): free <= minfree on every read, swap full, the
 * pagedaemon scans >= 3 rounds between calls; all else unconstrained.
 *
 * VICTIM  under E, S does not get ENOMEM while H is alive.
 * LIVE_H  under E, H gets ENOMEM within NROUNDS rounds.
 * LIVE_S  (-DSONLY) under E with no H, S gets ENOMEM within NROUNDS.
 * SWAP    without E, no call returns ENOMEM when its last swap check
 *         found room (fix2's extra check can read room and the tree's
 *         later check full; ENOMEM then follows the later read).
 * -DTREE  runs the tree without the fix (LIVE_H fails).
 */
#include <assert.h>

typedef unsigned int u_int;
#define ENOMEM	12
#define MAX(a, b) ((a) > (b) ? (a) : (b))

#ifndef NROUNDS
#define NROUNDS	45
#endif
#define UVMPD_FAULT_WAITS	40
#define UVMPD_FAULT_SMALL	8
#define UVMPD_FAULT_SMALLX	4

struct uvm_reclaim_state {
	u_int active, inactive;
	u_int freed, completion;
	int free;
	u_int phase, rounds;
	u_int waits;
};

int nondet_int(void);
u_int nondet_uint(void);

static int env_minfree, env_exhaust;
static u_int env_active, env_inactive;
static int cur_large;		/* curproc's resident size >= npages/8 */
static int swap_seen_free;	/* SWAP: a check in this call found room */

static void
uvmpd_reclaim_snapshot(u_int *active, u_int *inactive, u_int *freed)
{
	*active = env_active;
	*inactive = env_inactive;
	*freed = nondet_uint();
}
static int
env_free(void)
{
	int f = nondet_int();
	__CPROVER_assume(f >= 0 && f < 1000000);
	if (env_exhaust)
		__CPROVER_assume(f <= env_minfree);
	return f;
}
#define atomic_load_sint(p)	env_free()
#define atomic_load_int(p)	nondet_uint()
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
	swap_seen_free = !full;	/* the last check decides */
	return full;
}
static int
uvmpd_fault_small(void)
{
	return !cur_large;
}

#ifndef TREE
int
uvm_reclaim_fault_expired(struct uvm_reclaim_state *state)
{
	u_int limit = UVMPD_FAULT_WAITS;

	if (!uvm_swapisfull())
		return 0;
	if (uvmpd_fault_small())
		limit *= UVMPD_FAULT_SMALLX;
	return ++state->waits > limit;
}
#else
int
uvm_reclaim_fault_expired(struct uvm_reclaim_state *state)
{
	return 0;
}
#endif

static int
uvmpd_reclaim_wait(struct uvm_reclaim_state *state, const char *wmsg,
    int minfree, int sleepflags, int fault)
{
	u_int active, inactive, freed, completion, pending;
	int error, free, paging, progress, small = 0;

#ifndef TREE
	if (fault) {
		if (uvm_reclaim_fault_expired(state))
			return ENOMEM;
		small = uvmpd_fault_small();
	}
#endif

	/*
	 * Inactive scan completion follows the update to the freed-page count.
	 */
	uvmpd_reclaim_snapshot(&active, &inactive, &freed);
	free = atomic_load_sint(&uvmexp.free);
	paging = uvmpd_expected_pages();
	/* The worker mutex protects completed and pending physical jobs. */
	uvm_pc_reclaim_status(&completion, &pending);
	/* A scan can finish while the worker slots are being observed. */
	freed = atomic_load_int(&uvmexp.pdfreed);
	free = MAX(free, atomic_load_sint(&uvmexp.free));
	paging = MAX(paging, uvmpd_expected_pages());

	progress = state->phase == 0 || free > state->free ||
	    freed != state->freed || completion != state->completion;
	if (progress || free > minfree || (fault && !uvm_swapisfull())) {
		/* Counting starts after the worker reports progress. */
		uvmpd_reclaim_snapshot(&active, &inactive, &freed);
		state->phase = 1;
		state->rounds = 0;
		state->active = active;
		state->inactive = inactive;
	} else {
		if (state->phase == 1 && active - state->active >= 3) {
			state->phase = 2;
			state->inactive = inactive;
		} else if (state->phase == 2 &&
		    inactive - state->inactive >= 3) {
			if (state->rounds < 2)
				state->rounds++;
			state->phase = 1;
			state->active = active;
		}
		/* Pending I/O delays a verdict but is not itself progress. */
		if (state->rounds == 2 && pending == 0 && paging == 0) {
			/*
			 * Physical jobs may have changed while sampling scan
			 * and completion counters.
			 */
			uvm_pc_reclaim_status(&completion, &pending);
			freed = atomic_load_int(&uvmexp.pdfreed);
			free = MAX(free, atomic_load_sint(&uvmexp.free));
			paging = uvmpd_expected_pages();
			if (freed != state->freed ||
			    completion != state->completion || free > state->free ||
			    free > minfree || (fault && !uvm_swapisfull())) {
				uvmpd_reclaim_snapshot(&active, &inactive, &freed);
				state->phase = 1;
				state->rounds = 0;
				state->active = active;
				state->inactive = inactive;
			} else if (pending == 0 && paging == 0 && !small)
				return ENOMEM;
		}
	}

	state->free = free;
	state->freed = freed;
	state->completion = completion;

	return 0;
}

/* One wait of process `large`'s fault: the reclaim wait or a fallback. */
static int
one_wait(struct uvm_reclaim_state *st, int large)
{
	int r;

	cur_large = large;
	swap_seen_free = 0;
	if (nondet_int())
		r = uvmpd_reclaim_wait(st, "flt", env_minfree, 0, 1);
	else
		r = uvm_reclaim_fault_expired(st) ? ENOMEM : 0;
	assert(!(r == ENOMEM && swap_seen_free) &&
	    "SWAP: ENOMEM although swap had room");
	return r;
}

int
main(void)
{
	struct uvm_reclaim_state h = { 0 }, s = { 0 };	/* fault memsets */
	int h_alive, s_alive, s_start, i, n, hfirst;

	env_minfree = nondet_int();
	__CPROVER_assume(env_minfree > 0 && env_minfree < 1000);
	env_exhaust = nondet_int() != 0;
	env_active = nondet_uint();
	env_inactive = nondet_uint();
	s_start = nondet_int();
	__CPROVER_assume(s_start >= 0 && s_start < NROUNDS);
#ifdef SONLY
	h_alive = 0;
#else
	h_alive = 1;
#endif
	s_alive = 1;

	for (i = 0; i < NROUNDS; i++) {
		hfirst = nondet_int() != 0;
		if (hfirst && h_alive && one_wait(&h, 1) == ENOMEM)
			h_alive = 0;
		if (s_alive && i >= s_start && one_wait(&s, 0) == ENOMEM) {
			s_alive = 0;
			assert(!(env_exhaust && h_alive) &&
			    "VICTIM: small process killed while the hog lives");
		}
		if (!hfirst && h_alive && one_wait(&h, 1) == ENOMEM)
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
#ifdef SONLY
	assert(!(env_exhaust && s_start == 0 && s_alive) &&
	    "LIVE_S: small process never failed under exhaustion");
#else
	assert(!(env_exhaust && h_alive) &&
	    "LIVE_H: hog never failed under exhaustion");
#endif
	return 0;
}
