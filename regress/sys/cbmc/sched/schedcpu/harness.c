/*
 * sched/schedcpu: schedcpu() (sched_bsd.c) keeps the p_runq invariant of
 * common/procsched.h.
 *
 * From any state of three threads of one process and one thread of its
 * parent on two CPUs that satisfies the invariant (checked first):
 * schedcpu(NULL), which walks allproc, recomputes each thread's
 * priority under SCHED_LOCK and, for a thread that is SRUN and whose
 * run queue (p_runpri / SCHED_PPQ) differs from the queue of the new
 * p_usrpri, does remrunqueue() + setrunqueue().  Then the invariant
 * must hold again.
 *
 * allproc (kern_proc.c, not included) is defined here and holds the
 * four modelled threads, linked through p_list in index order; idle
 * threads are not on it (they are skipped by schedcpu anyway).
 *
 * Inputs made nondeterministic, within the kernel's bounds:
 *  - p_estcpu of each thread in 0..ESTCPULIM(any) = NICE_WEIGHT *
 *    PRIO_MAX - SCHED_PPQ = 36 (schedclock(), sched.h);
 *  - ps_nice of each process in 0..2*NZERO-1 (setpriority(2) clamps
 *    to PRIO_MIN..PRIO_MAX, nice = NZERO + that);
 *  - the load average ldavg[0], below 2^21 (FSHIFT 11: a load average
 *    up to 1024, param.h);
 *  - p_slptime 0..3, p_cpticks, p_cpticks2, p_pctcpu: anything.
 * stathz is 100 (a constant: the branch on its value is not about
 * lists).
 * With them p_usrpri = min(PUSER + decayed p_estcpu + 2 * (nice -
 * NZERO), MAXPRI) is anything from 10 to 127 while every p_runpri is
 * PS_PRI = PUSER = 50, so the queue of an SRUN thread changes on some
 * paths (must_reach: the remrunqueue()/setrunqueue() pair).
 *
 * schedcpu() reads p_stat and p_slptime before it takes SCHED_LOCK
 * (sched_bsd.c, "Increment sleep time", "stop recalculating"): the
 * read only decides whether to bump p_slptime and whether to skip the
 * locked part.  The model has no concurrency, so what it checks of
 * that is: for any p_slptime (also > 1 for an SRUN thread, which
 * setrunnable() would have reset) the thread is either skipped or the
 * locked part runs on it, and that locked part, which re-reads p_stat
 * (SRUN) itself, starts from a state satisfying the invariant for
 * every thread.  It does not check a thread that changes state
 * between the unlocked read and SCHED_LOCK, nor that other threads
 * keep the invariant between two iterations: both rest on the other
 * sections of sched/ keeping it.  The unlocked p_slptime++ is not a
 * list operation.
 *
 * Bounds: those of common/procsched.h.
 */
#include "procsched.h"

struct proclist allproc;
int stathz = 100;

int
main(void)
{
	int i;

	ps_build(-1);
	LIST_INIT(&allproc);
	for (i = 0; i < PS_NALL; i++) {
		struct proc *p = ps_thr[i];

		LIST_INSERT_HEAD(&allproc, p, p_list);
		p->p_estcpu = (unsigned)nondet_int() % 37;
		p->p_slptime = nondet_int() & 3;
		p->p_cpticks = nondet_int();
		p->p_cpticks2 = nondet_int();
		p->p_pctcpu = nondet_int();
	}
	ps_pr.ps_nice = (unsigned)nondet_int() % (2 * NZERO);
	ps_parent.ps_nice = (unsigned)nondet_int() % (2 * NZERO);
	averunnable.ldavg[0] = nondet_int() & 0x1fffff;
	ps_check();

	schedcpu(NULL);
	ps_check();
	return 0;
}
