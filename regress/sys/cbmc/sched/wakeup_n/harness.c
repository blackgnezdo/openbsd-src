/*
 * sched/wakeup_n: wakeup_n() and endtsleep() keep the p_runq invariant
 * of common/procsched.h.
 *
 * From any state of three threads of one process on two CPUs that
 * satisfies the invariant (checked first), one of:
 *  - wakeup_n(chan, n) for either wait channel and n of -1, 1 or 2;
 *  - endtsleep(p) for any thread that is not dead (its p_sleep_to may
 *    be armed in any state from sleep_finish() until timeout_del()).
 * Then the invariant must hold again: each thread on the list its
 * p_stat, p_wchan, P_INSCHED and on-CPU state say, and on no other.
 *
 * Bounds: 3 threads, 2 CPUs, 2 wait channels, one priority (see
 * common/procsched.h for what that leaves out).
 */
#include "procsched.h"

int
main(void)
{
	int op = nondet_int() & 1, k;
	struct proc *p;

	ps_build(-1);
	ps_check();

	if (op == 0) {
		k = nondet_int() & 3;
		wakeup_n(ps_chan[nondet_int() & 1], k == 0 ? -1 : k);
	} else {
		p = ps_thr[(unsigned)nondet_int() % PS_NALL];
		if (p->p_stat != SDEAD)
			endtsleep(p);
	}
	ps_check();
	return 0;
}
