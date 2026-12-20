/*
 * lwsched.h: explicit interleaving with blocking, for liveness and
 * deadlock properties.  An extension of the skill's uvmsched.h.
 *
 * As there, the program is sequential (cbmc.sh's --pointer-check holds):
 * thread R runs one real kernel function; environment threads are a
 * program counter and a step function, a step being the kernel's
 * statements between two blocking points, or a call of a real kernel
 * function that cannot block in the state the step's guard requires.
 * R's lock acquisitions, sleeps and atomic operations are interleaving
 * points (env_run: up to ENV_BURST enabled environment steps).  Releases
 * are not: a step of another thread right after a release commutes back
 * to R's next acquisition point (a left mover), so no schedule of
 * lock-protected code is lost.
 *
 * What is new against uvmsched.h:
 *  - Locks have an owner thread (TID_R, or TID_ENV(t)), and an
 *    environment thread may hold a lock across its steps (a vnode lock,
 *    a buffer, a busy page, uvn_sync_lock).  R may then have to wait.
 *  - R waiting (a lock held by another thread, a sleep): R gives up the
 *    kernel lock and its interlock, and environment steps run until the
 *    condition holds.  If no environment step is enabled while R waits,
 *    every thread is blocked: "deadlock" is reported.  Waiting for a lock
 *    the waiter holds itself is reported at once.
 *  - Lock order: at every blocking acquisition (and at every wait for a
 *    busy page) the waiter may hold only locks of a lower rank.  The
 *    ranks are the harness's (lw_max_rank); the check is on the order
 *    alone, so an inversion is found even where the bounded schedules do
 *    not reach the deadlock it allows.
 *  - wakeup(9) wakes R and environment sleepers (env_wake, harness).
 *  - The kernel lock: R's depth, given up while R waits or sleeps, as
 *    mi_switch does.  An environment step takes it only inside the step
 *    (it is given up at every step boundary, i.e. every step boundary is
 *    treated as a possible sleep: more schedules, not fewer).
 *  - env_finish() returns how the environment ended: all done, stuck
 *    (no thread enabled: deadlock or lost wakeup), or bound exhausted.
 *
 * The harness provides (before #include "lwsched.h"):
 *	#define ENV_NTHR, ENV_FINISH, ENV_BURST (and optional R_WAITN)
 *	static int env_enabled(int t), env_done(int t);
 *	static void env_step(int t);
 *	static void env_wake(const volatile void *chan);
 *	static int lw_max_rank(int tid);	-- highest lock rank tid holds
 *	static int lw_rw_rank(struct rwlock *);	-- rank of rwl
 *	(With #define LW_CONTEND: static int lw_contended(struct rwlock *);)
 *
 * Optional hooks (either define them in the harness, or #define LW_DEFAULTS
 * before including lwsched.h for no-op defaults on non-UVM targets):
 *	static void lw_ev(int code);		-- trace event recorder
 *	static int env_evcode(int t);		-- event code for thread t's step
 *	static unsigned long lw_obj_owner(void);-- owner of per-step object lock (0 if none)
 *	static int kl_env;			-- env step's kernel-lock depth
 */

#include "cbmc_harness.h"

#define TID_R		1
#define TID_ENV(t)	((t) + 2)

static int	cur = TID_R;	/* the running thread */
static int	in_env;		/* an environment step is running */
static int	env_off;	/* set-up: no interleaving */
static int	r_sleeping;
static const volatile void *r_chan;
static int	r_woken;
static int	r_waits;	/* R is blocked (lock or sleep) */
static int	stuck;		/* some wait found no thread enabled */
static int	kl_env;		/* tentative definition; merges if harness declared it earlier */

/*
 * Thread indices are constants in every unrolled iteration below, so a
 * guard that is constant-false at an interleaving point (R holds the
 * kernel lock, say) removes that thread's step from the formula.
 */
#ifdef LW_DEFAULTS
static void lw_ev(int code) { (void)code; }
static int env_evcode(int t) { return t; }
static unsigned long lw_obj_owner(void) { return 0; }
#else
static void lw_ev(int code);
static int env_evcode(int t);
static unsigned long lw_obj_owner(void);
#endif

static void
env_do(int t)
{
	in_env = 1;
	cur = TID_ENV(t);
	lw_ev(env_evcode(t));
	env_step(t);
	__CPROVER_assert(kl_env == 0,
	    "harness: env step gives up the kernel lock");
	__CPROVER_assert(lw_obj_owner() != cur,
	    "harness: env step gives up the vmobjlock");
	cur = TID_R;
	in_env = 0;
}

/* one step of an enabled thread chosen nondeterministically, or none */
static void
env_one(void)
{
	int t;

	for (t = 0; t < ENV_NTHR; t++)
		if (nondet_bool() && !env_done(t) && env_enabled(t)) {
			env_do(t);
			return;
		}
}

/* an interleaving point of R */
static void
env_run(void)
{
	int i;

	if (in_env || env_off)
		return;
	for (i = 0; i < ENV_BURST; i++)
		if (nondet_int())
			env_one();
}

/*
 * one step of some enabled thread, any of them; 0 if none is enabled.
 * Thread t is taken if it is enabled and either the choice says so or
 * no later thread is enabled: one call site of env_do per thread.
 */
static int
env_progress(void)
{
	int t, u, later, e[ENV_NTHR];

	for (t = 0; t < ENV_NTHR; t++)
		e[t] = !env_done(t) && env_enabled(t);
	for (t = 0; t < ENV_NTHR; t++) {
		if (!e[t])
			continue;
		later = 0;
		for (u = t + 1; u < ENV_NTHR; u++)
			later |= e[u];
		if (!later || nondet_bool()) {
			env_do(t);
			return 1;
		}
	}
	return 0;
}

static int
env_all_done(void)
{
	int t;

	for (t = 0; t < ENV_NTHR; t++)
		if (!env_done(t))
			return 0;
	return 1;
}

/* let the environment finish: 1 all done, 0 stuck, -1 bound exhausted */
#define ENV_ALLDONE	1
#define ENV_STUCK	0
#define ENV_BOUND	(-1)
static int
env_finish(void)
{
	int i;

	for (i = 0; i < ENV_FINISH; i++) {
		if (env_all_done())
			return ENV_ALLDONE;
		if (!env_progress())
			return ENV_STUCK;
	}
	return env_all_done() ? ENV_ALLDONE : ENV_BOUND;
}

/*
 * R's kernel lock: R gives it up while it waits (mi_switch does), and
 * takes it back after; environment steps never hold it across a step,
 * so it is free then.
 */
static int	kl_depth;	/* R's */
static int	kl_saved;

static void
r_block_begin(void)
{
	lw_ev(9);
	kl_saved = kl_depth;
	kl_depth = 0;
	r_waits = 1;
}

static void
r_block_end(void)
{
	r_waits = 0;
	lw_ev(8);
	kl_depth = kl_saved;
}

/*
 * R waits until COND.  Every step that can run runs, in any order; if
 * none is enabled and COND is false, every thread is blocked.
 */
#ifndef R_WAITN
#define R_WAITN	4
#endif
#define R_WAIT(cond, deadlock_msg) do {					\
	int i_, p_ = 1;							\
	r_block_begin();						\
	for (i_ = 0; i_ < R_WAITN && !(cond) && p_; i_++)		\
		p_ = env_progress();					\
	if (!(cond) && !p_)						\
		stuck = 1;						\
	__CPROVER_assert((cond) || !p_,					\
	    "harness: R_WAITN bounds R's wait");			\
	__CPROVER_assert((cond), deadlock_msg);				\
	r_block_end();							\
} while (0)

/* lock order: everything the current thread holds ranks below RANK */
#define ORDER_CHECK(rank, msg) \
	__CPROVER_assert(lw_max_rank(cur) < (rank), msg)

/* wakeup(9), from anyone */
void
wakeup_n(const volatile void *chan, int n)
{
	if (r_sleeping && chan == r_chan)
		r_woken = 1;
	env_wake(chan);
}

void
wakeup(const volatile void *chan)
{
	wakeup_n(chan, -1);
}

static void
r_sleep(const volatile void *chan)
{
	r_sleeping = 1;
	r_chan = chan;
	r_woken = 0;
	R_WAIT(r_woken,
	    "deadlock or lost wakeup: R sleeps and no thread can wake it");
	r_sleeping = 0;
}

/*
 * mutexes (spinning): R or an environment step, never across a wait.
 * Not interleaving points: the only one here, the page queue lock, is
 * taken with the vmobjlock held.  A harness in which R takes a mutex
 * with no such lock held must call env_run() here (when !in_env), or
 * the schedules that switch at that point are not explored.
 */
static int	mtx_held_r;

void
mtx_enter(struct mutex *m)
{
	__CPROVER_assert(m->mtx_owner == 0, "mtx_enter: free (no recursion)");
	m->mtx_owner = cur;
	if (!in_env)
		mtx_held_r++;
}

void
mtx_leave(struct mutex *m)
{
	__CPROVER_assert(m->mtx_owner == (unsigned long)cur, "mtx_leave: owner");
	m->mtx_owner = 0;
	if (!in_env)
		mtx_held_r--;
}

/* rwlocks, write only; rank from the harness (lw_rw_rank) */
static int lw_rw_rank(struct rwlock *);
#ifdef LW_CONTEND
static int lw_contended(struct rwlock *);
#ifndef LW_CONTENDN
#define LW_CONTENDN	6	/* environment steps while R sleeps there */
#endif
#endif

static void
lw_rw_take(struct rwlock *rwl)
{
	__CPROVER_assert(rwl->rwl_owner != (unsigned long)cur,
	    "deadlock: rw_enter of a lock the thread holds");
	ORDER_CHECK(lw_rw_rank(rwl),
	    "lock order: rwlock taken while holding a higher-ranked lock");
	if (in_env) {
		__CPROVER_assert(rwl->rwl_owner == 0,
		    "harness: env step would block on an rwlock");
	} else {
		__CPROVER_assert(mtx_held_r == 0, "R blocks holding a mutex");
#ifdef LW_CONTEND
		/*
		 * A thread outside the model (a fault, the page daemon)
		 * may hold the lock for a while: R sleeps, giving up the
		 * kernel lock, and other threads run meanwhile.
		 */
		if (lw_contended(rwl) && nondet_bool()) {
			int i_;

			r_block_begin();
			for (i_ = 0; i_ < LW_CONTENDN && nondet_bool(); i_++)
				if (!env_progress())
					break;
			r_block_end();
		}
#endif
		/*
		 * No environment step ends holding an rwlock R takes (the
		 * vmobjlock: env_do asserts it; uvn_sync_lock: only S takes
		 * it, and S is R or environment, not both), so R never has
		 * to wait here; a thread outside the model is LW_CONTEND.
		 */
		__CPROVER_assert(rwl->rwl_owner == 0,
		    "harness: R finds the rwlock free");
	}
	rwl->rwl_owner = cur;
}

int
rw_enter(struct rwlock *rwl, int flags)
{
	if (!in_env)
		env_run();
	__CPROVER_assert((flags & RW_OPMASK) == RW_WRITE,
	    "rw_enter: modelled op (write)");
	lw_rw_take(rwl);
	return 0;
}

void
rw_enter_write(struct rwlock *rwl)
{
	(void)rw_enter(rwl, RW_WRITE);
}

void
rw_exit(struct rwlock *rwl)
{
	__CPROVER_assert(rwl->rwl_owner == (unsigned long)cur, "rw_exit: owner");
	rwl->rwl_owner = 0;
}

void
rw_exit_write(struct rwlock *rwl)
{
	rw_exit(rwl);
}

int
rw_status(struct rwlock *rwl)
{
	if (rwl->rwl_owner == (unsigned long)cur)
		return RW_WRITE;
	if (rwl->rwl_owner != 0)
		return RW_WRITE_OTHER;
	return 0;
}

/*
 * The sleep models below return 0 after a matching wakeup and nothing
 * else.  A timeout (EWOULDBLOCK without a wakeup) and a signal (EINTR
 * or ERESTART with PCATCH), and the caller's error path after either,
 * are not explored.  The form that is modelled is asserted, so that
 * code which sleeps another way fails here instead of passing.
 */
#define SLEEP_MODELLED(prio, nsecs)					\
	__CPROVER_assert((nsecs) == INFSLP && ((prio) & PCATCH) == 0,	\
	    "sleep: modelled form (no timeout, no PCATCH)")

int
msleep_nsec(const volatile void *chan, struct mutex *mtx, int prio,
    const char *wmesg, uint64_t nsecs)
{
	if (in_env) {
		__CPROVER_assert(0, "harness: env step would sleep");
		return 0;
	}
	SLEEP_MODELLED(prio, nsecs);
	__CPROVER_assert(mtx->mtx_owner == TID_R, "msleep: interlock held");
	mtx->mtx_owner = 0;
	mtx_held_r--;
	__CPROVER_assert(mtx_held_r == 0, "R sleeps holding a mutex");
	r_sleep(chan);
	if ((prio & PNORELOCK) == 0)
		mtx_enter(mtx);
	return 0;
}

int
rwsleep_nsec(const volatile void *chan, struct rwlock *rwl, int prio,
    const char *wmesg, uint64_t nsecs)
{
	if (in_env) {
		__CPROVER_assert(0, "harness: env step would sleep");
		return 0;
	}
	SLEEP_MODELLED(prio, nsecs);
	__CPROVER_assert(rwl->rwl_owner == TID_R, "rwsleep: interlock held");
	rwl->rwl_owner = 0;
	__CPROVER_assert(mtx_held_r == 0, "R sleeps holding a mutex");
	r_sleep(chan);
	if ((prio & PNORELOCK) == 0)
		lw_rw_take(rwl);
	return 0;
}

int
tsleep_nsec(const volatile void *chan, int prio, const char *wmesg,
    uint64_t nsecs)
{
	if (in_env) {
		__CPROVER_assert(0, "harness: env step would sleep");
		return 0;
	}
	SLEEP_MODELLED(prio, nsecs);
	__CPROVER_assert(mtx_held_r == 0, "R sleeps holding a mutex");
	r_sleep(chan);
	return 0;
}

/* the kernel lock (kl_env is declared by the harness) */

void
_kernel_lock(void)
{
	if (in_env) {
		__CPROVER_assert(kl_depth == 0,
		    "harness: env step takes a free kernel lock");
		kl_env++;
		return;
	}
	if (kl_depth == 0)
		env_run();
	kl_depth++;
}

void
_kernel_unlock(void)
{
	if (in_env) {
		__CPROVER_assert(kl_env > 0, "KERNEL_UNLOCK: held (env)");
		kl_env--;
		return;
	}
	__CPROVER_assert(kl_depth > 0, "KERNEL_UNLOCK: held");
	kl_depth--;
}

int
_kernel_lock_held(void)
{
	return in_env ? kl_env > 0 : kl_depth > 0;
}

/* atomics: replace _atomic_add_int_nv:model_atomic_add_int_nv etc. */
unsigned long
model_atomic_add_int_nv(volatile unsigned int *p, unsigned int v)
{
	unsigned int r;

	if (!in_env)
		env_run();
	r = *p + v;
	*p = r;
	return r;
}

unsigned long
model_atomic_sub_int_nv(volatile unsigned int *p, unsigned int v)
{
	unsigned int r;

	if (!in_env)
		env_run();
	r = *p - v;
	*p = r;
	return r;
}

void
model_atomic_inc_int(volatile unsigned int *p)
{
	(void)model_atomic_add_int_nv(p, 1);
}

void
model_atomic_dec_int(volatile unsigned int *p)
{
	(void)model_atomic_sub_int_nv(p, 1);
}
