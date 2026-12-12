/*
 * sched/sleep_finish: sleep_finish() (with sleep_signal_check(),
 * proc_suspend_check(), cursig(), process_stop() and unsleep() under
 * it) keeps the p_runq invariant of common/procsched.h, and every
 * p_runq list operation in it is legal.
 *
 * From any state of three threads of one process (and one thread of
 * its parent) on two CPUs that satisfies the invariant (checked first),
 * with curproc = ps_thr[0] on CPU 0 in any class a thread can be in
 * between sleep_setup() and sleep_finish()'s SCHED_LOCK, chosen
 * nondeterministically: PSC_INSLP (SSLEEP, P_INSCHED, on its sleep
 * queue), PSC_INSLP_WOKEN (the same, woken: no p_wchan, as after
 * wakeup_proc()), PSC_INSTOP_W and PSC_INSTOP (the same with SSTOP, as
 * after a stop request or a stop signal), no lock held:
 * sleep_finish(INFSLP, do_sleep) for do_sleep 0 or 1.  A path that
 * reaches mi_switch() ends in the model of cpu_switchto() after its
 * check of the invariant; the others return, and the invariant must
 * hold then with curproc SONPROC, on no list, without P_INSCHED.  A
 * thread that does not wait (do_sleep 0) is taken off its sleep queue
 * before it can switch or return: with a p_wchan set on entry that is
 * the unsleep() of kern_synch.c:359-360, and the invariant ("p_wchan set:
 * on its sleep queue", "SONPROC: no p_wchan") fails otherwise.
 *
 * sleep_signal_check() takes ps_mtx and SCHED_LOCK in separate
 * sections (kern_synch.c:453-494) that change p_stat, the flags and,
 * through process_stop(), other threads.  Each section leaves p_wchan
 * and the lists as they were or, in process_stop(), keeps the
 * invariant (proven by sched/ptsignal), and the class of curproc after
 * it is one of the four above, which the composition check at the end
 * covers; no check is made between sections.
 *
 * The timeout half is left out: nsecs is INFSLP, so timeout_add_nsec()
 * and the timeout_del() / P_TIMEOUTRAN wait (kern_synch.c:411-421) are
 * not run.  That is safe for p_runq: the only code that runs from the
 * timeout is endtsleep() (kern_synch.c:533), which wakeup_proc()s the
 * thread under SCHED_LOCK (sched/wakeup_n proves it for a thread in any
 * class); it can run at any point after timeout_add, which for this
 * harness's start states is a thread of class INSLP_WOKEN (unsleep and
 * no setrunnable() because of P_INSCHED, sched_bsd.c:488) or one of the
 * others, all built here.  The wait loop touches no list, only flags
 * that are not p_stat, p_wchan or P_INSCHED.
 *
 * One state is left out as sched/ptsignal does: curproc with P_SUSPSIG
 * or P_SUSPSINGLE set (a thread in a sleep cycle did not pass
 * process_stop() as the stopping thread, kern_sig.c:1604).
 *
 * Bounds: those of common/procsched.h.
 */
#define PS_WITH_SIG
#include "procsched.h"

int
main(void)
{
	static const int cls[] = { PSC_INSLP, PSC_INSLP_WOKEN, PSC_INSTOP_W,
	    PSC_INSTOP };

	ps_build(cls[(unsigned)nondet_int() % nitems(cls)]);
	curproc->p_flag &= ~(P_SUSPSIG | P_SUSPSINGLE);
	ps_check();

	sleep_finish(INFSLP, nondet_int() & 1);
	ps_check();
	return 0;
}
