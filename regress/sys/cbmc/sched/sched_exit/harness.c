/*
 * sched/sched_exit: sched_exit() (kern_sched.c) keeps the p_runq
 * invariant of common/procsched.h, and its list operation is legal.
 *
 * The caller is the end of exit1(): curproc is a thread of class
 * PSC_EXITING (p_stat SDEAD, P_WEXIT, ci_curproc of CPU 0, on no
 * list, off ps_threads, counted in ps_exitcnt; the state exit1() leaves
 * from "p->p_stat = SDEAD" to "sched_exit(p)").  Two builds:
 *  - ps_thr[0] pinned to PSC_EXITING on CPU 0, all other threads in any
 *    class;
 *  - every thread in any class, ps_build(-1); then if the thread that
 *    is CPU 0's ci_curproc is of class PSC_EXITING it is the one, else
 *    the path does nothing (curproc is not a dying thread then, and
 *    sched_exit() is not called).
 * With the kernel lock held and SCHED_LOCK not held, as exit1() calls
 * it, sched_exit(curproc) is called: it inserts the thread on the
 * spc_deadproc of curcpu() and switches to the idle thread, which ends
 * the path (cpu_switchto model, after its own ps_check()).
 *
 * Bounds: those of common/procsched.h.
 */
#define PS_WITH_EXIT
#include "procsched.h"

/* exit1() runs sched_exit() with the kernel lock held (kern_exit.c:410). */
int
ps_kernel_lock_held(void)
{
	return 1;
}

int
main(void)
{
	struct proc *p;
	int i;

	if (nondet_int() & 1)
		ps_build(PSC_EXITING);
	else
		ps_build(-1);
	ps_check();

	p = curcpu()->ci_curproc;
	i = ps_idx(p);
	if (i >= 0 && ps_cls[i] == PSC_EXITING)
		sched_exit(p);
	ps_check();
	return 0;
}
