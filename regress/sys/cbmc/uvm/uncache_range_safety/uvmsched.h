/*
 * Explicit interleaving for the uvm reference-count targets.  Include
 * after the kernel file.  Sequential C: cbmc.sh runs it with its usual
 * --pointer-check, so a use after free(9) of an object is reported by
 * CBMC itself.
 *
 * One thread, R, runs real kernel code from start to end.  The other
 * threads ("environment" threads) are the harness's: each is a program
 * counter and a step function; one step is what the kernel does between
 * two synchronisation points (a lock taken and released, one atomic
 * operation), written with the kernel's own statements, or one call of a
 * real kernel function that is atomic at this granularity.  A step runs
 * only when every lock it takes is free (env_enabled), so the steps of a
 * thread are atomic with respect to R exactly as the kernel's locks make
 * them.
 *
 * Interleaving points: every lock operation, sleep and atomic operation
 * R performs calls env_run() first, which runs an arbitrary number (up to
 * ENV_BURST) of enabled environment steps chosen nondeterministically.
 * Plain loads and stores of R are not interleaving points: R's plain
 * accesses to shared state are atomic in this model (a data race that is
 * not at a lock or atomic operation is not found; see the target's
 * harness comment for which accesses that concerns).
 *
 * R sleeping (msleep_nsec, rwsleep_nsec): R gives up the interlock, then
 * environment steps run until one of them calls wakeup(9) on R's channel
 * (env_wakeup); if no environment step is enabled and none woke R, that
 * is a lost wakeup, reported.  R takes the interlock back unless
 * PNORELOCK.
 *
 * Locks of R: mutex and rwlock owner fields record R (1) or nobody (0).
 * An environment step never holds a lock after it returns, so R never
 * waits for one.  rw_exit/mtx_leave assert the owner.  Kernel lock:
 * recursive, R's depth.
 *
 * Atomic operations: on amd64 they are inline asm that CBMC ignores (the
 * value is not changed at all), so the target's replace file maps them to
 * these models (one read-modify-write each; same types as the amd64
 * inlines, which return unsigned long).
 *
 * The harness provides:
 *	#define ENV_NTHR	number of environment threads
 *	static int env_enabled(int t)	may thread t take its next step
 *	static void env_step(int t)	take it (only if enabled)
 *	static int env_done(int t)	thread t has finished
 */

#ifndef ENV_BURST
#define ENV_BURST	2
#endif

static int	in_env;		/* an environment step is running */
static int	env_off;	/* set-up and probes: no interleaving */
static int	rw_enter_calls;	/* for probes */
static int	r_sleeping;	/* R waits on r_chan */
static const volatile void *r_chan;
static int	r_woken;

static void
env_one(void)
{
	int t = nondet_int();

	if (t >= 0 && t < ENV_NTHR && !env_done(t) && env_enabled(t)) {
		in_env = 1;
		env_step(t);
		in_env = 0;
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

/* one step of some enabled thread; 0 if none is enabled */
static int
env_progress(void)
{
	int t, k, first = nondet_int();

	if (first < 0 || first >= ENV_NTHR)
		first = 0;
	for (k = 0; k < ENV_NTHR; k++) {
		t = (first + k) % ENV_NTHR;
		if (!env_done(t) && env_enabled(t)) {
			in_env = 1;
			env_step(t);
			in_env = 0;
			return 1;
		}
	}
	return 0;
}

/* let the environment finish (main, after R returned) */
static int
env_finish(void)
{
	int i, t, all;

	for (i = 0; i < ENV_FINISH; i++)
		if (!env_progress())
			break;
	all = 1;
	for (t = 0; t < ENV_NTHR; t++)
		if (!env_done(t))
			all = 0;
	return all;
}

/* wakeup(9) from an environment step */
static void
env_wakeup(const volatile void *chan)
{
	if (r_sleeping && chan == r_chan)
		r_woken = 1;
}

void
wakeup_n(const volatile void *chan, int n)
{
	env_wakeup(chan);
}

void
wakeup(const volatile void *chan)
{
	env_wakeup(chan);
}

static void
r_sleep(const volatile void *chan)
{
	int i;

	r_sleeping = 1;
	r_chan = chan;
	r_woken = 0;
	for (i = 0; i < ENV_FINISH && !r_woken; i++)
		if (!env_progress())
			break;
	__CPROVER_assert(r_woken, "sleep: R is woken (no lost wakeup)");
	r_sleeping = 0;
}

void
mtx_enter(struct mutex *m)
{
	env_run();
	if (in_env) {
		__CPROVER_assert(m->mtx_owner == 0,
		    "harness: env step takes a free mutex");
		m->mtx_owner = 2;
		return;
	}
	__CPROVER_assert(m->mtx_owner != 1, "mtx_enter: recursion");
	m->mtx_owner = 1;
}

void
mtx_leave(struct mutex *m)
{
	if (in_env) {
		__CPROVER_assert(m->mtx_owner == 2, "mtx_leave: owner (env)");
		m->mtx_owner = 0;
		return;
	}
	__CPROVER_assert(m->mtx_owner == 1, "mtx_leave: owner");
	m->mtx_owner = 0;
	env_run();
}

int
rw_enter(struct rwlock *rwl, int flags)
{
	env_run();
	rw_enter_calls++;
	__CPROVER_assert((flags & RW_OPMASK) == RW_WRITE,
	    "rw_enter: modelled op (write)");
	if (in_env) {
		__CPROVER_assert(rwl->rwl_owner == 0,
		    "harness: env step takes a free rwlock");
		rwl->rwl_owner = 2;
		return 0;
	}
	__CPROVER_assert(rwl->rwl_owner != 1, "rw_enter: recursion");
	rwl->rwl_owner = 1;
	return 0;
}

void
rw_exit(struct rwlock *rwl)
{
	if (in_env) {
		__CPROVER_assert(rwl->rwl_owner == 2, "rw_exit: owner (env)");
		rwl->rwl_owner = 0;
		return;
	}
	__CPROVER_assert(rwl->rwl_owner == 1, "rw_exit: owner");
	rwl->rwl_owner = 0;
	env_run();
}

/* UPC tree: uvm_vnp_uncache's fast path takes the object lock with these */
void
rw_enter_write(struct rwlock *rwl)
{
	(void)rw_enter(rwl, RW_WRITE);
}

void
rw_exit_write(struct rwlock *rwl)
{
	rw_exit(rwl);
}

int
rw_status(struct rwlock *rwl)
{
	if (rwl->rwl_owner == (in_env ? 2 : 1))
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
		/* an environment step is atomic: it must not sleep */
		__CPROVER_assert(0, "harness: env steps do not sleep");
		return 0;
	}
	SLEEP_MODELLED(prio, nsecs);
	__CPROVER_assert(mtx->mtx_owner == 1, "msleep: interlock held");
	mtx->mtx_owner = 0;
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
		__CPROVER_assert(0, "harness: env steps do not sleep");
		return 0;
	}
	SLEEP_MODELLED(prio, nsecs);
	__CPROVER_assert(rwl->rwl_owner == 1, "rwsleep: interlock held");
	rwl->rwl_owner = 0;
	r_sleep(chan);
	if ((prio & PNORELOCK) == 0)
		rw_enter(rwl, RW_WRITE);
	return 0;
}

static int	kl_depth;	/* R's kernel lock depth */
static int	kl_env;		/* an env step's depth */

void
_kernel_lock(void)
{
	if (in_env) {
		__CPROVER_assert(kl_depth == 0,
		    "harness: env step takes a free kernel lock");
		kl_env++;
		return;
	}
	if (kl_depth++ == 0)
		env_run();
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
	if (--kl_depth == 0)
		env_run();
}

int
_kernel_lock_held(void)
{
	return in_env ? kl_env : kl_depth > 0;
}

/* replace: _atomic_add_int_nv:model_atomic_add_int_nv etc. */
static int	atomic_calls;	/* for probes */

unsigned long
model_atomic_add_int_nv(volatile unsigned int *p, unsigned int v)
{
	unsigned int r;

	env_run();
	atomic_calls++;
	r = *p + v;
	*p = r;
	return r;
}

unsigned long
model_atomic_sub_int_nv(volatile unsigned int *p, unsigned int v)
{
	unsigned int r;

	env_run();
	atomic_calls++;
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
