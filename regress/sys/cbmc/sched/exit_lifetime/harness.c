/*
 * sched/exit_lifetime: a struct process is not freed while one of its
 * threads will still use it.
 *
 * Actors, interleaved step by step by main() below:
 *  - M, the main thread of process pr, in exit1() past the point where
 *    it left pr->ps_threads (ps_threadcnt 0, ps_exitcnt 2):
 *     M0  leaves the "thrdeath" wait (kern_exit.c:179); enabled only
 *         when ps_threadcnt + ps_exitcnt <= 1, which over-approximates
 *         being woken (any wakeup, spurious or not, then re-checks);
 *     M1  the rest of exit1() and sched_exit(): needs the kernel lock,
 *         sets PS_NOZOMBIE or not (kern_exit.c:244), p_stat = SDEAD,
 *         puts M on CPU 0's spc_deadproc (kern_sched.c:230), releases
 *         the kernel lock (sched_toidle, kern_sched.c:247);
 *     M2  CPU 0's idle thread drains spc_deadproc (kern_sched.c:185-187,
 *         copied) and calls the real exit2(M).
 *  - T, a second thread of pr, in exit1() after cpu_exit is called,
 *    holding the kernel lock:
 *     T0  nothing if exit2() counts T out of ps_exitcnt (86dee9de7,
 *         reverted); if it does not (the tree, mutant_prefix/), the
 *         copy below of exit1()'s kern_exit.c:393-401: ps_exitcnt--
 *         under ps_mtx and the wakeup of M.  Which of the two is
 *         decided by probe() before any step: the real exit2() on a
 *         spare thread of a spare process, looking at whether its
 *         ps_exitcnt went down;
 *     T1  sched_exit(): T onto CPU 1's spc_deadproc and the kernel
 *         lock released (cpu_exit and pmap_deactivate do not use pr);
 *     T2  CPU 1's idle drain and the real exit2(T).  Inside exit2(),
 *         before each mtx_enter(&pr->ps_mtx) of T, any steps of the
 *         other actors may run (others()): every use of pr by
 *         exit2() is under pr->ps_mtx, so these are the points where
 *         the order between T's uses of pr and the others matters.
 *  - R, the reaper: the real reaper(), when deadproc is not empty.  It
 *    runs at most two iterations (the model of mtx_enter ends the path
 *    at its third entry on deadproc_mutex, the model of msleep_nsec
 *    when deadproc is empty): T and M may both be queued.  Its turn is
 *    taken at one of the points where M may run (others()).
 *
 * The property, asserted where the reaper handles M:
 *    "pr may be freed: T is done with it"
 * process_zap(pr) (PS_NOZOMBIE) frees pr at once; otherwise the
 * reaper makes pr a zombie and posts SIGCHLD (prsignal), after which
 * the parent's wait4() may call process_zap(pr) (kern_exit.c:797)
 * with nothing to wait for, so both models assert it.  T is done with
 * pr after its last use of it: once exit2(T) has returned if exit2()
 * uses pr (probe() sees it take the spare process's ps_mtx), else
 * after T0, the decrement in exit1() (the tree since 7d0e7b4dfdc:
 * exit2() only queues the thread).  The drain and the reaper's
 * handling of a P_THREAD thread, uvm_uarea_free and proc_free, do
 * not use pr.
 *
 * Models (replace file): mtx_enter, msleep_nsec, proc_free,
 * process_zap, prsignal, wakeup (does nothing: M's progress is by the
 * enabling condition of M0 instead).  No body: uvm_exit,
 * uvm_uarea_free, knote_processexit, tuagg_add_process,
 * _kernel_lock/_kernel_unlock (the kernel lock is the ghost klock).
 *
 * Bounds: one process, two threads, all steps of every actor; the
 * reaper's two iterations.
 */
#define PS_NTHR 2
#define PS_WITH_EXIT
#include "procsched.h"

enum { A_NONE, A_T, A_M, A_R };
static int actor;			/* who runs now */
static int tpc, mpc;			/* steps done */
static int t_done;			/* exit2(T) has returned */
static int stopped, t_done_at_stop;	/* the reaper's turn, see main() */
static int klock = A_T;			/* kernel lock holder */
static int r_entries;
static struct proc thrM, thrT, thrP;
static struct proc *M = &thrM, *T = &thrT;
static struct process *pr = &ps_pr;
static int yielding;
static int uncount_in_exit1;		/* see probe() */
static int exit2_uses_pr;		/* see probe() */
static int probing;
static struct process probe_pr;

static void others(void);

void
h_mtx_enter(struct mutex *mtx)
{
	if (probing && mtx == &probe_pr.ps_mtx)
		exit2_uses_pr = 1;
	if (actor == A_T && mtx == &pr->ps_mtx && !yielding)
		others();
	if (actor == A_R && mtx == &deadproc_mutex && ++r_entries == 3)
		__CPROVER_assume(0);	/* two iterations are done */
	ps_mtx_enter(mtx);
}

int
h_msleep_nsec(const volatile void *ident, struct mutex *mtx,
    int priority, const char *wmesg, uint64_t nsecs)
{
	__CPROVER_assert(actor == A_R && ident == &deadproc,
	    "msleep: only the reaper sleeps here");
	__CPROVER_assume(0);		/* deadproc empty: iteration over */
	return 0;
}

void
h_wakeup(const volatile void *chan)
{
}

void
h_proc_free(struct proc *p)
{
}

static void
freeable(void)
{
	__CPROVER_assert(t_done_at_stop,
	    "pr may be freed: T is done with it");
}

void
h_process_zap(struct process *zpr)
{
	__CPROVER_assert(zpr == pr && actor == A_R,
	    "zap: pr, by the reaper");
	freeable();
}

void
h_prsignal(struct process *ppr, int signum)
{
	/* the reaper's SIGCHLD to the parent of a zombie */
	if (actor == A_R && ppr == pr->ps_pptr &&
	    (pr->ps_flags & PS_ZOMBIE))
		freeable();
}

/* kern_sched.c:185-187, copied */
static void
drain(struct schedstate_percpu *spc)
{
	struct proc *dead;

	while ((dead = TAILQ_FIRST(&spc->spc_deadproc))) {
		TAILQ_REMOVE(&spc->spc_deadproc, dead, p_runq);
		exit2(dead);
	}
}

static int
m_enabled(void)
{
	switch (mpc) {
	case 0:
		return pr->ps_threadcnt + pr->ps_exitcnt <= 1;
	case 1:
		return klock == A_NONE;
	case 2:
		return 1;
	}
	return 0;
}

static void
m_step(void)
{
	int save = actor;

	actor = A_M;
	switch (mpc) {
	case 0:
		break;
	case 1:
		klock = A_M;
		if (nondet_int() & 1)
			atomic_setbits_int(&pr->ps_flags, PS_NOZOMBIE);
		M->p_stat = SDEAD;
		TAILQ_INSERT_TAIL(&ps_cpu[0]->ci_schedstate.spc_deadproc, M,
		    p_runq);
		klock = A_NONE;
		break;
	case 2:
		drain(&ps_cpu[0]->ci_schedstate);
		break;
	}
	mpc++;
	actor = save;
}

/*
 * Steps of M, then possibly the reaper's turn: the reaper ends the
 * path, so its run is deferred to the end of main() and the state is
 * frozen here (no more steps of M or T; stopped).  What it may see is
 * what is queued now; whether T is done with pr is recorded now.  A
 * part of exit2(T) still running when the turn is taken here may add
 * T to the tail of deadproc, after what the reaper would see now; the
 * reaper handles M from what is queued now either way.
 */
static void
others(void)
{
	int k;

	if (stopped)
		return;
	yielding = 1;
	for (k = 0; k < 3; k++)
		if ((nondet_int() & 1) && m_enabled())
			m_step();
	if ((nondet_int() & 1) && TAILQ_FIRST(&deadproc) != NULL) {
		stopped = 1;
		t_done_at_stop = t_done;
	}
	yielding = 0;
}

static void
t_step(void)
{
	int save = actor;

	if (stopped)
		return;
	actor = A_T;
	switch (tpc) {
	case 0:
		/* kern_exit.c:393-401, copied */
		if (uncount_in_exit1 && (T->p_flag & P_THREAD)) {
			mtx_enter(&pr->ps_mtx);
			pr->ps_exitcnt--;
			if (pr->ps_threadcnt + pr->ps_exitcnt == 1)
				wakeup(&pr->ps_threads);
			mtx_leave(&pr->ps_mtx);
		}
		if (!exit2_uses_pr)
			t_done = 1;
		break;
	case 1:
		T->p_stat = SDEAD;
		TAILQ_INSERT_TAIL(&ps_cpu[1]->ci_schedstate.spc_deadproc, T,
		    p_runq);
		klock = A_NONE;
		break;
	case 2:
		drain(&ps_cpu[1]->ci_schedstate);
		t_done = 1;
		break;
	}
	tpc++;
	actor = save;
}

/*
 * Does exit2() count a thread out of ps_exitcnt, and does it use the
 * thread's process at all?  The spare thread is
 * thrP before init() sets it up as the parent's thread; it is taken
 * off deadproc again afterwards (exit2() put it there).
 */
static void
probe(void)
{
	thrP.p_p = &probe_pr;
	thrP.p_flag = P_THREAD;
	ps_thr[2] = &thrP;
	probe_pr.ps_exitcnt = 3;
	probing = 1;
	exit2(&thrP);
	probing = 0;
	uncount_in_exit1 = probe_pr.ps_exitcnt == 3;
	TAILQ_REMOVE(&deadproc, &thrP, p_runq);
}

static void
init(void)
{
	int c;

	for (c = 0; c < PS_NCPU; c++) {
		ps_cpu[c]->ci_self = ps_cpu[c];
		ps_cpu[c]->ci_cpuid = c;
		PSR_TAILQ_INIT(&ps_cpu[c]->ci_schedstate.spc_deadproc);
	}
	ps_thr[0] = M;
	ps_thr[1] = T;
	ps_thr[2] = &thrP;

	pr->ps_mainproc = M;
	pr->ps_pptr = &ps_parent;
	pr->ps_flags = PS_EXITING;
	pr->ps_threadcnt = 0;
	pr->ps_exitcnt = 2;
	PSR_TAILQ_INIT(&pr->ps_threads);
	ps_parent.ps_mainproc = &thrP;
	thrP.p_p = &ps_parent;
	thrP.p_stat = SSLEEP;

	M->p_p = pr;
	M->p_flag = P_WEXIT;
	M->p_stat = SONPROC;
	M->p_cpu = ps_cpu[0];
	T->p_p = pr;
	T->p_flag = P_WEXIT | P_THREAD;
	T->p_stat = SONPROC;
	T->p_cpu = ps_cpu[1];
}

int
main(void)
{
	probe();
	init();
	others();
	t_step();	/* T0 */
	others();
	t_step();	/* T1 */
	others();
	t_step();	/* T2; others() also before each pr->ps_mtx entry */
	others();
	if (stopped) {
		actor = A_R;
		reaper(NULL);		/* the path ends inside */
	}
	return 0;
}
