/*
 * sched/reaper_step: one iteration of the real reaper() (kern_exit.c)
 * keeps the p_runq invariant of common/procsched.h, frees only a
 * thread that is on no p_runq list, and frees the main thread it
 * dequeued.
 *
 * reaper() itself is called, with reaper(NULL), from the state below.
 * It loops forever; the models of mtx_enter and msleep_nsec end the
 * path at the points where an iteration is over:
 *  - msleep_nsec(&deadproc, ...) (deadproc empty: the kernel sleeps
 *    until exit2() wakes it, then starts the iteration again);
 *  - the second mtx_enter(&deadproc_mutex) (the loop top again, with
 *    the invariant checked before the path ends).
 * Nothing of reaper() is copied.
 *
 * Calls and what stands for them:
 *  - uvm_uarea_free, uvm_exit, KERNEL_LOCK/UNLOCK, WITNESS_THREAD_EXIT,
 *    knote_processexit, prsignal: no body (nobody); none touches p_runq
 *    of a modelled thread, except prsignal() whose SIGCHLD to the
 *    parent is what sched/ptsignal checks (ptsignal_locked(SIGCHLD)).
 *  - wakeup(): the real wakeup_n() (sched/wakeup_n); no modelled
 *    thread sleeps on the parent process's address here.
 *  - proc_free() and process_zap(), the two places where a struct
 *    proc is freed, are models (replace file): they free nothing and
 *    assert
 *      "free: the thread is on no p_runq list"
 *      "zap: the freed main thread is the dequeued one"
 *    Whether another thread of the process may still use the struct
 *    process that process_zap() frees is not asserted here: ps_build()
 *    does not tie the exit-path classes to ps_exitcnt, which is what
 *    makes the main thread wait.  sched/exit_lifetime checks it.
 *  The PS_NOZOMBIE-clear branch frees nothing here: wait4() calls
 *  process_zap() later (not part of this iteration).
 *
 * The reaper is a kernel thread running on CPU 0: the states started
 * from are those of ps_build(-1) in which CPU 0 runs no modelled thread
 * (ci_curproc is its idle thread, which stands in for the reaper whose
 * p_runq is never used) and in which a CPU with a thread on its
 * spc_deadproc is not CPU 0 and runs its idle thread
 * (spcdead_only_idle() below; in other states the harness does
 * nothing).  deadproc may hold any threads, in insertion order; the
 * thread dequeued is the first.
 *
 * Bounds: those of common/procsched.h.
 */
#define PS_WITH_EXIT
#include "procsched.h"

/* The thread the iteration dequeued: the first of deadproc. */
static struct proc *dequeued;
static int ps_entries;

void
ps_reaper_mtx_enter(struct mutex *mtx)
{
	ps_mtx_enter(mtx);
	if (mtx == &deadproc_mutex && ++ps_entries == 2) {
		/*
		 * The dequeued thread is on no list now: freed, or the
		 * main thread of a zombie process that wait4() frees
		 * later.  ps_check() has no class for either ("SDEAD
		 * off CPU: on a dead list"), so it is shown as still on
		 * deadproc for this check; that it is on no p_runq list
		 * is asserted above, at its removal (list legality) and
		 * at its free (ps_proc_free).
		 */
		if (dequeued != NULL)
			ps_where[ps_idx(dequeued)] = &deadproc;
		ps_check();
		__CPROVER_assume(0);
	}
}

int
ps_reaper_msleep_nsec(const volatile void *ident, struct mutex *mtx,
    int priority, const char *wmesg, uint64_t nsecs)
{
	__CPROVER_assert(ident == &deadproc && mtx == &deadproc_mutex &&
	    TAILQ_FIRST(&deadproc) == NULL,
	    "reaper: sleeps only on an empty deadproc");
	mtx_leave(mtx);
	ps_check();
	__CPROVER_assume(0);
	return 0;
}

void
ps_proc_free(struct proc *p)
{
	int i = ps_idx(p);

	__CPROVER_assert(i >= 0 && ps_where[i] == NULL,
	    "free: the thread is on no p_runq list");
}

void
ps_process_zap(struct process *pr)
{
	struct proc *p = pr->ps_mainproc;

	__CPROVER_assert(p == dequeued,
	    "zap: the freed main thread is the dequeued one");
	ps_proc_free(p);	/* process_zap() ends with proc_free(p) */
}

/*
 * A thread is on a CPU's spc_deadproc only between sched_exit() and
 * the drain in sched_idle(): sched_toidle() switches to that CPU's idle
 * thread, which resumes in mi_switch() (kern_sched.c:183) and empties
 * the list at once (kern_sched.c:185), and no other thread runs on the
 * CPU before (kernel code is not preempted).  So a CPU with a thread on
 * its spc_deadproc has its idle thread as ci_curproc, never another
 * thread (ps_build() does not know).  The reaper runs on CPU 0
 * (curcpu()), so CPU 0's list is empty then: the idle thread that
 * ci_curproc names there stands in for the reaper.
 */
static int
spcdead_only_idle(void)
{
	int i, c;

	for (i = 0; i < PS_NALL; i++)
		for (c = 0; c < PS_NCPU; c++)
			if (ps_where[i] ==
			    &ps_cpu[c]->ci_schedstate.spc_deadproc &&
			    (c == 0 || ps_cpu[c]->ci_curproc != ps_idle[c]))
				return 0;
	return 1;
}

int
main(void)
{
	ps_build(-1);
	ps_check();

	if (curcpu()->ci_curproc == curcpu()->ci_schedstate.spc_idleproc &&
	    spcdead_only_idle()) {
		dequeued = TAILQ_FIRST(&deadproc);
		reaper(NULL);
	}
	ps_check();
	return 0;
}
