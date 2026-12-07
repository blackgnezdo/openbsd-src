/*
 * sched/idle_drain: the dead-thread drain of the idle thread
 * (sched_idle(), kern_sched.c:185-188) and exit2() (kern_exit.c)
 * keep the p_runq invariant of common/procsched.h, and every list
 * operation on them is legal.
 *
 * sched_idle() is an endless loop that cannot be called as a whole.
 * The four lines that move threads from spc_deadproc to deadproc are
 * COPIED below, verbatim, into drain(); exit2() is the kernel's.
 * They run in the idle thread of CPU 0 when it has been switched back
 * in from mi_switch(), with SCHED_LOCK released (mi_switch() ends
 * with SCHED_UNLOCK()) and no mutex held.  The idle thread runs only
 * when its CPU has no other thread, so the states started from are
 * those of ps_build(-1) in which CPU 0's ci_curproc is its idle thread
 * (the harness does nothing in the others: CPU 0 then runs a thread
 * and the idle thread does not run).  In them CPU 0's spc_deadproc
 * holds any of the threads of class PSC_SPCDEAD whose p_cpu is CPU 0,
 * in insertion order, or none; the others are in any class on CPU 1
 * or off CPU (deadproc may hold threads already, the reaper is not
 * among the modelled threads).  exit2() takes the dead thread's
 * process's ps_mtx and deadproc_mutex (models of mtx_enter/mtx_leave
 * check owner and recursion) and calls wakeup(&deadproc), and for a
 * thread that is not the main thread, when it was the last one,
 * wakeup(&pr->ps_threads).  wakeup is a model here (replace file): it
 * asserts that the channel is one of those and that no modelled thread
 * sleeps on it (the modelled sleepers are on ps_chan[]; the reaper on
 * &deadproc and the main thread in "thrdeath" on &pr->ps_threads,
 * kern_exit.c:179, are not modelled threads) and wakes nobody.  The
 * real wakeup_n() four times in a row is too large for the solver;
 * sched/wakeup_n checks it.
 *
 * Every thread drained must end on deadproc, off every other list.
 *
 * Bounds: those of common/procsched.h.
 */
#define PS_WITH_EXIT
#include "procsched.h"

void
ps_wakeup_deadproc(const volatile void *chan)
{
	int i;

	__CPROVER_assert(chan == &deadproc || chan == &ps_pr.ps_threads ||
	    chan == &ps_parent.ps_threads,
	    "wakeup: &deadproc or a process's ps_threads");
	for (i = 0; i < PS_NALL; i++)
		__CPROVER_assert(ps_thr[i]->p_wchan != chan,
		    "wakeup: no modelled thread sleeps on the channel");
}

/* The copy of kern_sched.c:185-188 (spc = &ci->ci_schedstate, ci = CPU 0). */
static void
drain(struct schedstate_percpu *spc)
{
	struct proc *dead;

	while ((dead = TAILQ_FIRST(&spc->spc_deadproc))) {
		TAILQ_REMOVE(&spc->spc_deadproc, dead, p_runq);
		exit2(dead);
	}
}

int
main(void)
{
	ps_build(-1);
	ps_check();

	if (curcpu()->ci_curproc == curcpu()->ci_schedstate.spc_idleproc)
		drain(&curcpu()->ci_schedstate);
	ps_check();
	return 0;
}
