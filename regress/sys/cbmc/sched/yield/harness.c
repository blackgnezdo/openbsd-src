/*
 * sched/yield: yield(), preempt() and sched_peg_curproc() keep the p_runq
 * invariant of common/procsched.h.
 *
 * curproc (CPU 0's ci_curproc) is ps_thr[0] in class PSC_RUN (SONPROC,
 * possibly with P_SINTR left from a sleep), on any state of the other
 * three threads and two CPUs that satisfies the invariant (checked
 * first).  Nondeterministically one of
 *  - yield() (sched_bsd.c);
 *  - preempt() (sched_bsd.c);
 *  - sched_peg_curproc(ci) for ci either CPU (kern_sched.c).
 * Each takes SCHED_LOCK, does setrunqueue() on curproc and calls
 * mi_switch(), whose sched_chooseproc() takes the first thread of the
 * lowest non-empty run queue of CPU 0 (which may be curproc itself), or
 * CPU 0's idle thread.  If it is another thread, cpu_switchto() (a model
 * in common/procsched.h) checks the invariant and ends the path.  If it
 * is curproc, mi_switch() sets SONPROC without a switch, releases
 * SCHED_LOCK and returns: the invariant is checked here.
 *
 * Not excluded: any state of the other threads.  sched_choosecpu() (used
 * by setrunqueue(NULL,...) only, not on these paths) and
 * sched_steal_proc() are the models of procsched.h; the latter steals
 * nothing, so an empty CPU 0 switches to its idle thread.
 *
 * One state is left out: curproc with P_INSCHED set (procsched.h builds
 * PSC_RUN so for a thread that setrunnable() made SONPROC between
 * sleep_setup() and sleep_finish()).  yield(), preempt() and
 * sched_peg_curproc() are called from userret()/ast and similar places,
 * never between sleep_setup() and sleep_finish(), and setrunqueue()'s
 * KASSERT(!ISSET(p->p_flag, P_INSCHED)) (kern_sched.c) states that.
 *
 * Bounds: those of common/procsched.h (3+1 threads, 2 CPUs, one
 * priority).
 */
#include "procsched.h"

int
main(void)
{
	int op = (unsigned)nondet_int() % 3;

	ps_build(PSC_RUN);
	curproc->p_flag &= ~P_INSCHED;
	ps_check();

	switch (op) {
	case 0:
		yield();
		break;
	case 1:
		preempt();
		break;
	default:
		sched_peg_curproc(ps_cpu[nondet_int() & 1]);
		break;
	}
	/* curproc was chosen again and mi_switch() returned. */
	ps_check();
	return 0;
}
