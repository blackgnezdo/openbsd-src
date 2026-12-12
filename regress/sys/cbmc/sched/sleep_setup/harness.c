/*
 * sched/sleep_setup: sleep_setup() keeps the p_runq invariant of
 * common/procsched.h and its one list operation (TAILQ_INSERT_TAIL on
 * slpque[]) is legal.
 *
 * From any state of three threads of one process (and one thread of its
 * parent) on two CPUs that satisfies the invariant (checked first), with
 * curproc = ps_thr[0], built in class PSC_RUN (on CPU 0, SONPROC, on no
 * list), and no lock held: sleep_setup(ident, prio, "ps") with ident
 * either wait channel and prio one of PWAIT, PWAIT|PCATCH,
 * PSOCK|PCATCH (all fit PRIMASK; PCATCH is 0x100).  Then the invariant
 * must hold again (curproc SSLEEP, P_INSCHED, on slpque[LOOKUP(ident)]).
 * The other threads are in any class, so a thread that is already on
 * the sleep queue ident hashes to is part of the state.
 *
 * One state is left out: curproc with P_SINTR set.  The builder may
 * leave P_SINTR in a PSC_RUN thread because it is cleared only after
 * the switch in sleep_finish(); but sleep_finish() clears it
 * unconditionally on every path (kern_synch.c:386, after the
 * mi_switch()/SONPROC join at kern_synch.c:376-380) and only
 * sleep_setup() sets it (kern_synch.c:313; drm_linux.c:130 only
 * clears), so a thread that calls sleep_setup() has it clear.  With it
 * set, sleep_setup()'s "stale P_SINTR" panic is reached
 * (kern_synch.c:291).  P_CANTSLEEP is never in the builder's flags.
 *
 * Bounds: those of common/procsched.h.
 */
#include "procsched.h"

int
main(void)
{
	static const int prios[] = { PWAIT, PWAIT | PCATCH, PSOCK | PCATCH };

	ps_build(PSC_RUN);
	/* No stale P_SINTR here: see above. */
	atomic_clearbits_int(&ps_thr[0]->p_flag, P_SINTR);
	ps_check();

	sleep_setup(ps_chan[nondet_int() & 1],
	    prios[(unsigned)nondet_int() % nitems(prios)], "ps");
	ps_check();
	return 0;
}
