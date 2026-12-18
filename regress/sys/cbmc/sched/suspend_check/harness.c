/*
 * sched/suspend_check: proc_suspend_check() keeps the p_runq
 * invariant of common/procsched.h, and every p_runq list operation in
 * it is legal.
 *
 * curproc is ps_thr[0], a thread of ps_pr in class PSC_RUN on CPU 0;
 * the other two threads of the process and the parent's thread are in
 * any class.  proc_suspend_check(curproc, deep) for deep 0 and 1:
 * proc_stop_setup(), process_suspend_signal() and proc_stop_finish()
 * (mi_switch(), ending in the cpu_switchto model) when another thread
 * is the single thread or the process is stopping, and exit1() for
 * PS_SINGLEEXIT.  exit1() is replaced by a model that asserts the
 * entry state its SDEAD store relies on and ends the path.
 *
 * deep 1 is the call of sleep_signal_check(), from sleep_setup() and
 * sleep_finish(), where curproc is in the sleep window (P_INSCHED
 * and P_SINTR may be set, as the builder leaves them); it never stops
 * or exits.  deep 0 is not called from a sleep window: for it
 * P_INSCHED and P_SINTR are cleared (set only between sleep_setup()
 * and the end of sleep_finish(), kern_synch.c:310,386; sleep_setup()
 * panics on a stale P_SINTR, kern_synch.c:291).
 *
 * The caller holds no mutex.  Excluded: curproc with P_SUSPSIG or
 * P_SUSPSINGLE set.  With PS_STOPPING clear and ps_single NULL or
 * curproc they are not about proc_suspend_check() itself, which
 * returns 0; they only fail process_stop()'s KASSERT(ISSET(p->p_flag,
 * P_SUSPSIG | P_SUSPSINGLE) == 0) for curproc (kern_sig.c:1604),
 * which this target does not reach.
 *
 * Bounds: those of common/procsched.h, except two threads of the
 * process (curproc and one other, PS_NTHR 2) for time.
 */
#define PS_WITH_SIG
#define PS_NTHR 2
#include "procsched.h"

/*
 * exit1() is replaced: it is the end of the section.  What exit1()
 * does first matters here: it ends in sched_exit(), which stores
 * SDEAD in p_stat with no list change, which is legal only for a
 * thread that is on no p_runq list, has no wait channel and is
 * running (class PSC_EXITING of procsched.h is that state with
 * SDEAD already stored).  So the entry state is asserted, then the
 * path ends the way ps_cpu_switchto() ends it: what the exiting
 * thread's last mi_switch() does is the section of sched_exit and
 * not part of this target.
 */
void
ps_model_exit1(struct proc *p, int xexit, int xsig, int flags)
{
	int i = ps_idx(p);

	__CPROVER_assert(p == curproc, "exit1 entry: p is curproc");
	__CPROVER_assert(i >= 0 && ps_where[i] == NULL,
	    "exit1 entry: curproc is on no p_runq list");
	__CPROVER_assert(p->p_wchan == NULL,
	    "exit1 entry: curproc has no p_wchan");
	__CPROVER_assert(p->p_stat == SONPROC,
	    "exit1 entry: curproc is SONPROC");
	__CPROVER_assert((p->p_flag & P_INSCHED) == 0,
	    "exit1 entry: P_INSCHED is clear");
	ps_check();
	__CPROVER_assume(0);
}

int
main(void)
{
	int deep = nondet_int() & 1;

	ps_build(PSC_RUN);
	curproc->p_flag &= ~(P_SUSPSIG | P_SUSPSINGLE);
	if (!deep)
		curproc->p_flag &= ~(P_INSCHED | P_SINTR);
	ps_check();

	proc_suspend_check(curproc, deep);
	ps_check();
	return 0;
}
