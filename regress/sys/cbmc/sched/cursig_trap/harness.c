/*
 * sched/cursig_trap: cursig() called by the running thread, traced,
 * with a signal pending, keeps the p_runq invariant of
 * common/procsched.h, and every p_runq list operation in it is legal.
 *
 * curproc is ps_thr[0], a thread of ps_pr in class PSC_RUN on CPU 0;
 * the other two threads of the process and the parent's thread are in
 * any class.  The process is traced and its parent is not waiting for it
 * (PS_TRACED set, PS_PPWAIT cleared after the build), so every
 * signal but SIGKILL goes to proc_trap() (kern_sig.c:1397): the
 * untraced case, the default-action stop branch, is sched/cursig_stop.  Any two signals of SIGKILL SIGSTOP SIGCONT
 * SIGUSR1 SIGTSTP SIGCHLD are deliverable, each with the action
 * SIG_DFL, SIG_IGN or a handler; the signal mask and the other process
 * flags (PS_PPWAIT, PS_STOPPING, PS_SINGLE* ...) are any.
 * cursig(curproc, &ctx, 0) is the call of userret() and
 * sys___thrsigdivert() (deep 0).  It reaches proc_trap():
 * proc_suspend_check_locked(), process_stop(P_SUSPSIG,
 * SINGLE_SUSPEND), proc_stop_setup(), process_suspend_signal(),
 * proc_stop_finish() and mi_switch() (the cpu_switchto model ends the
 * path).
 *
 * exit1() (proc_suspend_check_locked() calls it for PS_SINGLEEXIT) is
 * replaced by a model that asserts the entry state its SDEAD store
 * relies on and ends the path.
 *
 * The caller holds no mutex (userret).   Excluded: curproc with P_INSCHED, P_SINTR, P_SUSPSIG or
 * P_SUSPSINGLE set.
 * P_SUSPSIG|P_SUSPSINGLE on curproc, with PS_STOPPING clear and
 * ps_single NULL or curproc (what proc_suspend_check_locked() lets
 * through), fails process_stop()'s KASSERT(ISSET(p->p_flag,
 * P_SUSPSIG | P_SUSPSINGLE) == 0) for curproc (kern_sig.c:1604) in
 * the stop branch and in proc_trap(); that KASSERT is the only
 * failure with the state included and is not about p_runq.
 *
 * Bounds: those of common/procsched.h, except two threads of the
 * process (curproc and one other, PS_NTHR 2) for time; at most two deliverable
 * signals, so cursig()'s loop runs at most three times.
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

/*
 * Leave at most two signals deliverable (pending and not masked), of
 * the six the builder chooses among, any two: cursig()'s loop takes
 * one signal per iteration, so this bounds its iterations (a longer
 * run is the same body again, from a state with fewer signals
 * pending: the build with those signals alone).  Signals that are
 * masked stay as they are.
 */
static void
limit_pending(struct proc *p)
{
	static const int sigs[] = { SIGKILL, SIGSTOP, SIGCONT, SIGUSR1,
	    SIGTSTP, SIGCHLD };
	int a = (unsigned)nondet_int() % nitems(sigs);
	int b = (unsigned)nondet_int() % nitems(sigs);
	int keep = sigmask(sigs[a]) | sigmask(sigs[b]) | p->p_sigmask;

	p->p_siglist &= keep;
	p->p_p->ps_siglist &= keep;
}

/*
 * Action of each signal: SIG_DFL, SIG_IGN or a handler.  SIGKILL and
 * SIGSTOP cannot be caught or ignored (sys_sigaction()).
 */
static void
set_actions(void)
{
	static const int sigs[] = { SIGUSR1, SIGTSTP, SIGCONT, SIGCHLD };
	unsigned int i;

	for (i = 0; i < nitems(sigs); i++) {
		switch ((unsigned)nondet_int() % 3) {
		case 0: break;				/* SIG_DFL */
		case 1: ps_sigacts.ps_sigact[sigs[i]] = SIG_IGN; break;
		default: ps_sigacts.ps_sigact[sigs[i]] = (sig_t)0x1000; break;
		}
	}
}

int
main(void)
{
	struct sigctx ctx;

	ps_build(PSC_RUN);
	set_actions();
	ps_pr.ps_flags = (ps_pr.ps_flags | PS_TRACED) & ~PS_PPWAIT;
	limit_pending(curproc);
	/*
	 * curproc is in userret() or a system call, outside the windows
	 * sleep_setup()..sleep_finish() and proc_stop_setup()..
	 * proc_stop_finish() that set P_INSCHED (kern_synch.c:310,363,
	 * kern_sig.c:1667), so P_INSCHED is clear: exit1() relies on it.
	 * The builder admits it for PSC_RUN (setrunnable() of a thread
	 * inside such a window), not for a thread that is not in one.
	 * P_SINTR is clear for the same reason (cleared by
	 * sleep_finish(), kern_synch.c:386; sleep_setup() panics on a
	 * stale one, kern_synch.c:291).  P_SUSPSIG and P_SUSPSINGLE of
	 * curproc are cleared: see above.
	 */
	curproc->p_flag &= ~(P_INSCHED | P_SINTR | P_SUSPSIG | P_SUSPSINGLE);
	ps_check();

	cursig(curproc, &ctx, 0);
	ps_check();
	return 0;
}
