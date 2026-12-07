/*
 * sched/single_thread: single_thread_set() and single_thread_clear()
 * keep the p_runq invariant of common/procsched.h, and every p_runq
 * list operation in them is legal.
 *
 * curproc is ps_thr[0], a thread of ps_pr in class PSC_RUN on CPU 0;
 * the other two threads of the process and the parent's thread are in
 * any class, with any flags, signals and wait channel.  One of:
 *  - single_thread_set(curproc, flags) for flags SINGLE_SUSPEND,
 *    SINGLE_UNWIND, SINGLE_EXIT, each with and without SINGLE_DEEP.
 *    It calls proc_suspend_check_locked() (which may stop curproc, or
 *    call exit1(), see below), process_stop() on every other thread
 *    of the process in any class, and sleeps in msleep_nsec("suspend")
 *    until the other threads have stopped (sleep_setup(),
 *    sleep_finish(), mi_switch(), ending in the cpu_switchto model);
 *  - single_thread_clear(curproc) with ps_pr.ps_single == curproc
 *    (the state single_thread_set() leaves), which calls
 *    process_continue() on every other thread.
 *
 * exit1() (proc_suspend_check_locked() calls it for PS_SINGLEEXIT) is
 * replaced by a model that asserts the entry state its SDEAD store
 * relies on and ends the path.
 *
 * The callers (execve, pledge, unveil, exit1) hold no mutex.  Excluded:
 * curproc with P_INSCHED, P_SINTR, P_SUSPSIG or P_SUSPSINGLE set.
 * P_INSCHED and P_SINTR are set only between sleep_setup() and the
 * end of sleep_finish() (kern_synch.c:310,386; sleep_setup() panics
 * on a stale P_SINTR, kern_synch.c:291), and a thread in a system
 * call is not in that window; the builder admits both for PSC_RUN.
 * P_SUSPSIG|P_SUSPSINGLE on curproc, with PS_STOPPING clear, fails
 * process_stop()'s KASSERT(ISSET(p->p_flag, P_SUSPSIG |
 * P_SUSPSINGLE) == 0) for curproc (kern_sig.c:1604) in
 * single_thread_set(); that KASSERT is not about p_runq.
 *
 * Bounds: those of common/procsched.h, except two threads of the
 * process (curproc and one other, PS_NTHR 2) for time.
 */
#define PS_WITH_SIG
#define PS_NTHR 2
#include "procsched.h"

/*
 * msleep_nsec() returns at once if cold or panicstr is set
 * (kern_synch.c:191), and an undefined extern is any value for CBMC.
 * The system is up: neither is set.
 */
int cold = 0;
const char *panicstr = NULL;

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
	int flags;

	ps_build(PSC_RUN);
	curproc->p_flag &= ~(P_INSCHED | P_SINTR | P_SUSPSIG | P_SUSPSINGLE);

	if (nondet_int() & 1) {
		switch (nondet_int() & 3) {
		case 0:
			flags = SINGLE_SUSPEND;
			break;
		case 1:
			flags = SINGLE_UNWIND;
			break;
		default:
			flags = SINGLE_EXIT;
			break;
		}
		if (nondet_int() & 1)
			flags |= SINGLE_DEEP;
		ps_check();
		single_thread_set(curproc, flags);
	} else {
		ps_pr.ps_single = curproc;
		ps_check();
		single_thread_clear(curproc);
	}
	ps_check();
	return 0;
}
