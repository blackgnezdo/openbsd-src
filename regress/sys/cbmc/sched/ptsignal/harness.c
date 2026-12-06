/*
 * sched/ptsignal: the SCHED_LOCK section of ptsignal_locked() keeps the
 * p_runq invariant of common/procsched.h, and every p_runq list
 * operation in it is legal.
 *
 * From any state of three threads of one process (and one thread of
 * its parent) on two CPUs that satisfies the invariant (checked
 * first), with the process's ps_mtx held as ptsignal() holds it:
 * ptsignal_locked(p, sig, type) for any thread p of the process, sig
 * one of SIGKILL, SIGSTOP, SIGTSTP, SIGCONT, SIGUSR1, SIGCHLD, and
 * type SPROCESS or STHREAD.  This covers every case of its p_stat
 * switch, process_stop(P_SUSPSIG, SINGLE_SUSPEND), process_continue()
 * and the wakeup of the parent.  Then the invariant must hold again.
 *
 * curproc is whatever runs on CPU 0, in any class: a thread of the
 * process, the parent's thread, or the idle thread (an interrupt, such
 * as a timeout that posts SIGALRM, can call ptsignal() anywhere).
 *
 * One state is left out: curproc a thread of the process with
 * P_SUSPSIG or P_SUSPSINGLE set.  From it, a SIGSTOP to a thread
 * between sleep_setup() and sleep_finish() reaches process_stop()'s
 * KASSERT(ISSET(p->p_flag, P_SUSPSIG | P_SUSPSINGLE) == 0) for
 * curproc (kern_sig.c:1604), which panics a DIAGNOSTIC kernel; with
 * it included, that KASSERT is the only failure (FINDINGS).
 *
 * Bounds: those of common/procsched.h.
 */
#define PS_WITH_SIG
#include "procsched.h"

int
main(void)
{
	static const int sigs[] = { SIGKILL, SIGSTOP, SIGTSTP, SIGCONT,
	    SIGUSR1, SIGCHLD };
	struct proc *p;
	int sig;

	ps_build(-1);
	if (curproc->p_p == &ps_pr)
		curproc->p_flag &= ~(P_SUSPSIG | P_SUSPSINGLE);
	ps_check();

	p = ps_thr[(unsigned)nondet_int() % PS_NTHR];
	sig = sigs[(unsigned)nondet_int() % nitems(sigs)];
	ps_hold(&ps_pr.ps_mtx);
	ptsignal_locked(p, sig, (nondet_int() & 1) ? SPROCESS : STHREAD);
	ps_check();
	return 0;
}
