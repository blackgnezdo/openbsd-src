/*
 * O3: fault-path liveness of uvmpd_reclaim_wait() (UPC, uvm_pdaemon.c).
 *
 * The body of uvmpd_reclaim_wait() below is copied from the UPC tree
 * (check_copy.sh compares it).  Everything it reads from the rest of the
 * kernel is a nondet value chosen by the environment on each read:
 * uvmexp.free, uvmexp.pdfreed, the scan cohort counters, the uvm_pc
 * completion/pending counters, uvmexp.paging and uvm_swapisfull().
 *
 * Environment of O3 (no swap, anon exhaustion, file writers running):
 *   E1 every observation of free is <= minfree (the faulter never sees a
 *      page it could take);
 *   E2 swap is full;
 *   E3 the pagedaemon keeps scanning: the active and inactive cohort
 *      counters each advance by >= 3 between consecutive calls;
 *   pdfreed, completion, pending, paging, and free below minfree are
 *   unconstrained (writers keep producing and consuming clean pages).
 *
 * LIVE: under E1-E3, the waiter returns ENOMEM within NCALLS calls.
 * SAFE: a call never returns ENOMEM if any observation it made had
 *       free > minfree, or swap not full on the fault path.
 *
 * -DFIX selects the proposed change (see fix.diff).
 */
#include <assert.h>

typedef unsigned int u_int;
#define ENOMEM	12
#define ERESTART -1
#define MAX(a, b) ((a) > (b) ? (a) : (b))

#ifndef NCALLS
#define NCALLS	20
#endif
#define UVMPD_RECLAIM_RESETS	8

struct uvm_reclaim_state {
	u_int active, inactive;
	u_int freed, completion;
	int free;
	u_int phase, rounds;
#ifdef FIX
	u_int resets;
#endif
};

int nondet_int(void);
u_int nondet_uint(void);

/* environment */
static int env_minfree;
static int env_live;		/* impose E1-E3 */
static u_int env_active, env_inactive;
static int saw_avail;		/* SAFE: this call observed availability */
static int fault_arg;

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
	if (env_live)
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
	if (env_live)
		__CPROVER_assume(full);
	if (fault_arg && !full)
		saw_avail = 1;
	return full;
}

/*
 * SAFE is over the values the code decides on.  Note that MAX() reads
 * uvmexp.free twice, so the value kept can be below the one compared.
 */
#define NOTE_FREE(f)	do { if ((f) > minfree) saw_avail = 1; } while (0)

static int
uvmpd_reclaim_wait(struct uvm_reclaim_state *state, const char *wmsg,
    int minfree, int sleepflags, int fault)
{
	u_int active, inactive, freed, completion, pending;
	int error, free, paging, progress;
#ifdef FIX
	int avail;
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
	NOTE_FREE(free);
	paging = MAX(paging, uvmpd_expected_pages());

#ifndef FIX
	progress = state->phase == 0 || free > state->free ||
	    freed != state->freed || completion != state->completion;
	if (progress || free > minfree || (fault && !uvm_swapisfull())) {
#else
	progress = state->phase == 0 || free > state->free ||
	    freed != state->freed || completion != state->completion;
	avail = free > minfree || (fault && !uvm_swapisfull());
	if (avail)
		state->resets = 0;
	if (avail || (progress && state->resets < UVMPD_RECLAIM_RESETS)) {
		if (!avail)
			state->resets++;
#endif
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
#ifndef FIX
		if (state->rounds == 2 && pending == 0 && paging == 0) {
#else
		/* Waiting for pending I/O uses the same budget. */
		if (state->rounds == 2 && (pending != 0 || paging != 0) &&
		    state->resets < UVMPD_RECLAIM_RESETS)
			state->resets++;
		else if (state->rounds == 2) {
#endif
			/*
			 * Physical jobs may have changed while sampling scan
			 * and completion counters.
			 */
			uvm_pc_reclaim_status(&completion, &pending);
			freed = atomic_load_int(&uvmexp.pdfreed);
			free = MAX(free, atomic_load_sint(&uvmexp.free));
			NOTE_FREE(free);
			paging = uvmpd_expected_pages();
#ifndef FIX
			if (freed != state->freed ||
			    completion != state->completion || free > state->free ||
			    free > minfree || (fault && !uvm_swapisfull())) {
#else
			avail = free > minfree || (fault && !uvm_swapisfull());
			if (avail)
				state->resets = 0;
			if (avail || ((freed != state->freed ||
			    completion != state->completion ||
			    free > state->free) &&
			    state->resets < UVMPD_RECLAIM_RESETS)) {
				if (!avail)
					state->resets++;
#endif
				uvmpd_reclaim_snapshot(&active, &inactive, &freed);
				state->phase = 1;
				state->rounds = 0;
				state->active = active;
				state->inactive = inactive;
#ifndef FIX
			} else if (pending == 0 && paging == 0)
#else
			} else if ((pending == 0 && paging == 0) ||
			    state->resets >= UVMPD_RECLAIM_RESETS)
				return ENOMEM;
			else
				state->resets++;
			if (0)
#endif
				return ENOMEM;
		}
	}

	state->free = free;
	state->freed = freed;
	state->completion = completion;

	return 0;	/* the 125 ms sleep; EINTR/ERESTART not modelled */
}

int
main(void)
{
	struct uvm_reclaim_state st = { 0 };	/* uvm_fault memsets it */
	int i, r, n;

	env_minfree = nondet_int();
	__CPROVER_assume(env_minfree > 0 && env_minfree < 1000);
	env_live = nondet_int() != 0;
	fault_arg = 1;
	env_active = nondet_uint();
	env_inactive = nondet_uint();

	for (i = 0; i < NCALLS; i++) {
		saw_avail = 0;
		r = uvmpd_reclaim_wait(&st, "flt", env_minfree, 0, fault_arg);
		assert(!(r == ENOMEM && saw_avail) &&
		    "SAFE: ENOMEM although a page or swap was available");
		if (r == ENOMEM)
			return 0;
		/* the pagedaemon's scans between two waits */
		n = nondet_int();
		__CPROVER_assume(n >= 0 && n < 100);
		if (env_live)
			__CPROVER_assume(n >= 3);
		env_active += n;
		n = nondet_int();
		__CPROVER_assume(n >= 0 && n < 100);
		if (env_live)
			__CPROVER_assume(n >= 3);
		env_inactive += n;
	}
	assert(!env_live &&
	    "LIVE: no ENOMEM after NCALLS waits with no page and full swap");
	return 0;
}
