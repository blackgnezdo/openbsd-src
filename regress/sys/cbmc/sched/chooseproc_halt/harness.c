/*
 * sched/chooseproc_halt: mi_switch() of a thread that goes to sleep or
 * stop keeps the p_runq invariant of common/procsched.h, with and
 * without SPCF_SHOULDHALT on CPU 0 (sched_chooseproc(),
 * kern_sched.c).
 *
 * curproc (CPU 0's ci_curproc) is ps_thr[0] in class PSC_INSLP,
 * PSC_INSLP_WOKEN, PSC_INSTOP_W or PSC_INSTOP, on any state of the
 * other threads and CPUs that satisfies the invariant (checked first);
 * any thread other than curproc may have P_CPUPEG; CPU 0 has
 * SPCF_SHOULDHALT or not.  The harness then runs what sleep_finish()
 * runs from SCHED_LOCK on (kern_synch.c:346-373, minus the signal and
 * timeout parts before it and the code after it): SCHED_LOCK,
 * unsleep() if the sleep is called off or p_wchan is NULL, clearing
 * P_INSCHED, then mi_switch() if the thread still sleeps or is
 * stopped (do_sleep nondeterministic), else SONPROC and SCHED_UNLOCK.
 * mi_switch() calls sched_chooseproc(): with SHOULDHALT every thread
 * on CPU 0's run queues is moved by remrunqueue() + setrunqueue(NULL,
 * ...) to the CPU sched_choosecpu() returns, a thread with P_CPUPEG
 * pinned to CPU 0 comes back to CPU 0's queue and leads to "goto
 * again" and the plain dequeue (kern_sched.c, first thread of the
 * lowest queue); without SHOULDHALT only the plain dequeue runs.
 * cpu_switchto() (a model) checks the invariant and ends the path.
 *
 * Model of sched_choosecpu() (halt_choosecpu below, "replace"): the
 * real one returns p->p_cpu for a thread with P_CPUPEG
 * (kern_sched.c, "If pegged to a cpu, don't allow it to move"), and
 * otherwise a CPU in sched_all_cpus, from which
 * sched_stop_secondary_cpus() has removed the CPU it sets SHOULDHALT
 * on (cpuset_del before atomic_setbits_int, kern_sched.c:699-701)
 * and whose own-CPU shortcut tests SPCF_SHOULDHALT.  The model
 * returns p->p_cpu for a pegged thread, CPU 1 for any other when CPU
 * 0 has SHOULDHALT, and any CPU otherwise.  (Without it a thread
 * without P_CPUPEG would come back to CPU 0, which the KASSERT in
 * sched_chooseproc() rejects: a model artifact.)  The cost function,
 * idle and queued cpu sets are not modelled.
 *
 * INSLP_WOKEN (SSLEEP without p_wchan) never reaches mi_switch():
 * sleep_finish() sets do_sleep = 0 for it (kern_synch.c:357); the
 * harness copies that, so for it the path ends with the second
 * ps_check().
 *
 * Bounds: those of common/procsched.h.
 */
#include "procsched.h"

struct cpu_info *
halt_choosecpu(struct proc *p)
{
	if (p->p_flag & P_CPUPEG)
		return p->p_cpu;
	if (ps_cpu[0]->ci_schedstate.spc_schedflags & SPCF_SHOULDHALT)
		return ps_cpu[1];
	return ps_cpu[(unsigned)nondet_int() % PS_NCPU];
}

int
main(void)
{
	static const int cls[] = { PSC_INSLP, PSC_INSLP_WOKEN, PSC_INSTOP_W,
	    PSC_INSTOP };
	struct proc *p;
	int i, do_sleep = nondet_int() & 1;

	ps_build(cls[(unsigned)nondet_int() % nitems(cls)]);
	for (i = 1; i < PS_NALL; i++)
		if (nondet_int() & 1)
			ps_thr[i]->p_flag |= P_CPUPEG;
	if (nondet_int() & 1)
		ps_cpu[0]->ci_schedstate.spc_schedflags |= SPCF_SHOULDHALT;
	ps_check();

	p = curproc;
	/* sleep_finish(), kern_synch.c:346-373 */
	SCHED_LOCK();
	if (p->p_wchan == NULL)
		do_sleep = 0;
	if (do_sleep == 0)
		unsleep(p);
	if (p->p_stat == SSTOP)
		do_sleep = 1;
	atomic_clearbits_int(&p->p_flag, P_INSCHED);
	if (do_sleep) {
		KASSERT(p->p_stat == SSLEEP || p->p_stat == SSTOP);
		p->p_ru.ru_nvcsw++;
		mi_switch();
	} else {
		KASSERT(p->p_stat == SONPROC || p->p_stat == SSLEEP);
		p->p_stat = SONPROC;
		SCHED_UNLOCK();
	}
	ps_check();
	return 0;
}
