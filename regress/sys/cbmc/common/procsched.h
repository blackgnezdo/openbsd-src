/*
 * procsched.h: the thread and scheduler state that the p_runq member of
 * struct proc is shared by, for invariant-preservation targets over
 * SCHED_LOCK critical sections (sched/).
 *
 * p_runq links a thread into one of: a sleep queue (slpque[]), a run
 * queue (spc_qs[]), wakeup_n()'s private wakeq, a CPU's spc_deadproc,
 * or deadproc.  A thread linked into a second list while still on the
 * first corrupts both, which is what syzbot 17bfef0da19f8114c44c (a
 * write into a freed proc from reaper()'s TAILQ_REMOVE on deadproc)
 * requires.  This file checks two things on real kernel code:
 *
 *  1. Every TAILQ operation on p_runq is legal: an insert finds the
 *     thread on no list, a remove finds it on that list, TAILQ_NEXT is
 *     taken of a linked thread, TAILQ_INIT finds the list empty.
 *     ("p_runq ..." assertions.)
 *  2. An invariant that says which list each thread is on, as a
 *     function of p_stat, p_wchan, P_INSCHED and whether the thread is
 *     some CPU's ci_curproc ("inv: ..." assertions; ps_check()).
 *     Every write of those fields happens under SCHED_LOCK, apart from
 *     a thread's own store of SDEAD in exit1(), so if every SCHED_LOCK
 *     critical section, started from any state that satisfies the
 *     invariant, ends in one that does, the invariant holds always
 *     (induction over sections).  Each sched/ target is a section or a
 *     few, started from ps_build()'s states.
 *
 * Lists of p_runq are abstract.  The TAILQ macros are redefined, before
 * the kernel files are included, so that for the p_runq field the list
 * a thread is on is a ghost (ps_where[], the address of the list head,
 * and ps_ord[], its insertion order); TAILQ_FIRST and TAILQ_NEXT
 * answer from the ghost, in insertion order, as a real TAILQ would.
 * Other TAILQs (ps_threads through p_thr_link) stay real.  With real
 * p_runq pointers one TAILQ_REMOVE cost 5.5 million SAT variables and
 * wakeup_n()'s list walk did not finish symbolic execution in 15
 * minutes; the ghost turns each list operation into a few
 * comparisons.  It also turns a list corruption into the assertion at
 * the first illegal operation instead of a later fault.
 *
 * Usage: #define the PS_* switches, then #include "procsched.h" first
 * in the harness, before any other header.  It includes the kernel
 * files (list them in "included"):
 *	kern/kern_synch.c kern/sched_bsd.c kern/kern_sched.c
 *	kern/kern_sig.c (PS_WITH_SIG)  kern/kern_exit.c (PS_WITH_EXIT)
 * and needs "dt.h NDT 0" in config and the models in "replace" (end
 * of this file).  Then ps_build(); ps_check(); run the section;
 * ps_check().
 *
 * The model:
 *  - PS_NCPU CPUs; curcpu() is ps_cpu[0], the CPU running the section.
 *  - PS_NTHR threads of one process ps_pr (ps_thr[0] is its main
 *    thread) and one thread of its parent ps_parent (ps_thr[PS_NTHR]),
 *    each in a state class chosen nondeterministically (enum
 *    ps_class), with flags, signals and wait channel chosen per class.
 *    A thread "on CPU" is that CPU's ci_curproc; a CPU without one runs
 *    its idle thread.
 *  - two wait channels, ps_chan[0] and [1], constant addresses in the
 *    same or in different slpque[] buckets.
 *  - every priority is PS_PRI at the start; sleep_setup() may change
 *    p_slppri, and a run queue is then another spc_qs[] entry.
 *  - mutexes record their owner (models of mtx_enter/mtx_leave), so
 *    MUTEX_ASSERT_LOCKED and SCHED_ASSERT_LOCKED are checked.
 *  - cpu_switchto() ends the section: the model makes the next thread
 *    ci_curproc and SONPROC (as locore does), checks the invariant and
 *    ends the path.  What the switched-out thread does when it runs
 *    again starts from a state of class PSC_RUN.
 *  - sched_choosecpu() returns any CPU; sched_steal_proc() steals
 *    nothing.
 *
 * Not modelled: plain loads and stores outside SCHED_LOCK by other
 * threads, more threads, priorities other than above.
 */

#ifndef PROCSCHED_H
#define PROCSCHED_H

#define MULTIPROCESSOR	1

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/sched.h>
#include <sys/signalvar.h>
#include <sys/mutex.h>
#include <sys/queue.h>

#include "cbmc_harness.h"

#ifndef PS_NCPU
#define PS_NCPU		2
#endif
#ifndef PS_NTHR
#define PS_NTHR		3
#endif
#define PS_NALL		(PS_NTHR + 1)		/* + the parent's thread */
#define PS_PRI		PUSER			/* every priority */

/*
 * Separate objects behind pointer arrays: a symbolic index into an
 * array of struct cpu_info (or struct proc) makes every store a store
 * of the whole array.
 */
struct cpu_info ps_cpu0, ps_cpu1;
struct cpu_info *ps_cpu[PS_NCPU] = { &ps_cpu0, &ps_cpu1 };
struct proc ps_idle0, ps_idle1;
struct proc *ps_idle[PS_NCPU] = { &ps_idle0, &ps_idle1 };

#undef curcpu
#define curcpu()	(&ps_cpu0)

struct proc *ps_thr[PS_NALL];
struct process ps_pr, ps_parent;

/* Ghost list membership of p_runq: head address, insertion order. */
const void *ps_where[PS_NALL];
int ps_ord[PS_NALL];
int ps_seq;

static int
ps_idx(const void *p)
{
	int i;

	for (i = 0; i < PS_NALL; i++)
		if (p == ps_thr[i])
			return i;
	return -1;
}

/* The only TAILQs of other fields reached here are ps_threads. */
static int
ps_tq_real(const void *head)
{
	return head == &ps_pr.ps_threads || head == &ps_parent.ps_threads;
}

static int
ps_tq_known(const void *p)
{
	int i = ps_idx(p);

	__CPROVER_assert(i >= 0, "p_runq: a modelled thread");
	return i;
}

void
ps_tq_insert(const void *head, const void *p)
{
	int i = ps_tq_known(p);

	if (i < 0)
		return;
	__CPROVER_assert(ps_where[i] == NULL,
	    "p_runq insert: thread is on no list");
	ps_where[i] = head;
	ps_ord[i] = ++ps_seq;
}

void
ps_tq_remove(const void *head, const void *p)
{
	int i = ps_tq_known(p);

	if (i < 0)
		return;
	__CPROVER_assert(ps_where[i] == head,
	    "p_runq remove: thread is on that list");
	ps_where[i] = NULL;
}

void *
ps_tq_first(const void *head)
{
	int i, best = -1;

	for (i = 0; i < PS_NALL; i++)
		if (ps_where[i] == head &&
		    (best < 0 || ps_ord[i] < ps_ord[best]))
			best = i;
	return best < 0 ? NULL : ps_thr[best];
}

void *
ps_tq_next(const void *p)
{
	int i, j = ps_tq_known(p), best = -1;

	if (j < 0)
		return NULL;
	__CPROVER_assert(ps_where[j] != NULL,
	    "p_runq next: thread is on a list");
	for (i = 0; i < PS_NALL; i++)
		if (ps_where[i] == ps_where[j] && ps_ord[i] > ps_ord[j] &&
		    (best < 0 || ps_ord[i] < ps_ord[best]))
			best = i;
	return best < 0 ? NULL : ps_thr[best];
}

void
ps_tq_init(const void *head)
{
	int i;

	for (i = 0; i < PS_NALL; i++)
		__CPROVER_assert(ps_where[i] != head,
		    "p_runq init: list is empty");
}

/* The real macros, for the fields that stay real. */
#define PSR_TAILQ_FIRST(head)		((head)->tqh_first)
#define PSR_TAILQ_NEXT(elm, field)	((elm)->field.tqe_next)
#define PSR_TAILQ_INIT(head) do {					\
	(head)->tqh_first = NULL;					\
	(head)->tqh_last = &(head)->tqh_first;				\
} while (0)
#define PSR_TAILQ_INSERT_TAIL(head, elm, field) do {			\
	(elm)->field.tqe_next = NULL;					\
	(elm)->field.tqe_prev = (head)->tqh_last;			\
	*(head)->tqh_last = (elm);					\
	(head)->tqh_last = &(elm)->field.tqe_next;			\
} while (0)
#define PSR_TAILQ_REMOVE(head, elm, field) do {				\
	if (((elm)->field.tqe_next) != NULL)				\
		(elm)->field.tqe_next->field.tqe_prev =			\
		    (elm)->field.tqe_prev;				\
	else								\
		(head)->tqh_last = (elm)->field.tqe_prev;		\
	*(elm)->field.tqe_prev = (elm)->field.tqe_next;			\
} while (0)

#undef TAILQ_FIRST
#undef TAILQ_NEXT
#undef TAILQ_INIT
#undef TAILQ_INSERT_TAIL
#undef TAILQ_REMOVE
#define TAILQ_FIRST(head)						\
	(ps_tq_real(head) ? PSR_TAILQ_FIRST(head) :			\
	    (__typeof__((head)->tqh_first))ps_tq_first(head))
#define TAILQ_NEXT(elm, field)		PS_TQ_NEXT_##field(elm)
#define TAILQ_INIT(head) do {						\
	if (ps_tq_real(head))						\
		PSR_TAILQ_INIT(head);					\
	else								\
		ps_tq_init(head);					\
} while (0)
#define TAILQ_INSERT_TAIL(head, elm, field)				\
	PS_TQ_INSERT_##field(head, elm)
#define TAILQ_REMOVE(head, elm, field)	PS_TQ_REMOVE_##field(head, elm)

#define PS_TQ_NEXT_p_runq(elm)		((struct proc *)ps_tq_next(elm))
#define PS_TQ_INSERT_p_runq(head, elm)	ps_tq_insert(head, elm)
#define PS_TQ_REMOVE_p_runq(head, elm)	ps_tq_remove(head, elm)
#define PS_TQ_NEXT_p_thr_link(elm)	PSR_TAILQ_NEXT(elm, p_thr_link)
#define PS_TQ_INSERT_p_thr_link(head, elm)				\
	PSR_TAILQ_INSERT_TAIL(head, elm, p_thr_link)
#define PS_TQ_REMOVE_p_thr_link(head, elm)				\
	PSR_TAILQ_REMOVE(head, elm, p_thr_link)
#define PS_TQ_NEXT_tslp_link(elm)	PSR_TAILQ_NEXT(elm, tslp_link)
#define PS_TQ_INSERT_tslp_link(head, elm)				\
	PSR_TAILQ_INSERT_TAIL(head, elm, tslp_link)
#define PS_TQ_REMOVE_tslp_link(head, elm)				\
	PSR_TAILQ_REMOVE(head, elm, tslp_link)

/*
 * amd64's atomic operations are inline asm, which CBMC ignores: the
 * memory is not changed and no warning is given (P_INSCHED was never
 * set, P_SUSPSIG never cleared).  Each section is atomic in this model,
 * so plain C does.
 */
#undef atomic_setbits_int
#undef atomic_clearbits_int
#undef atomic_cas_uint
#undef atomic_inc_int
#undef atomic_dec_int
#undef atomic_add_int
#undef atomic_sub_int
#undef atomic_inc_long
#undef atomic_dec_long
#define atomic_setbits_int(p, b)	((void)(*(p) |= (b)))
#define atomic_clearbits_int(p, b)	((void)(*(p) &= ~(b)))
#define atomic_cas_uint(p, e, n) ({					\
	unsigned int __o = *(p);					\
	if (__o == (e))							\
		*(p) = (n);						\
	__o;								\
})
#define atomic_inc_int(p)		((void)(++*(p)))
#define atomic_dec_int(p)		((void)(--*(p)))
#define atomic_add_int(p, v)		((void)(*(p) += (v)))
#define atomic_sub_int(p, v)		((void)(*(p) -= (v)))
#define atomic_inc_long(p)		((void)(++*(p)))
#define atomic_dec_long(p)		((void)(--*(p)))

/* Ghost: the thread whose section is being checked has switched away. */
int ps_switched;

#include "kern_synch.c"
#include "sched_bsd.c"
#include "kern_sched.c"
#ifdef PS_WITH_SIG
#include "kern_sig.c"
#endif
#ifdef PS_WITH_EXIT
#include "kern_exit.c"
#else
struct prochead deadproc = TAILQ_HEAD_INITIALIZER(deadproc);
#endif

/* kern_synch.c's LOOKUP(); sys/namei.h reuses the name. */
#define PS_LOOKUP(x)	(((long)(x) >> 8) & (TABLESIZE - 1))
CTASSERT(TABLESIZE == 128);

struct sigacts ps_sigacts, ps_psigacts;
struct pgrp ps_pgrp, ps_ppgrp;

/*
 * Wait channels.  The kernel only compares and hashes p_wchan, so
 * constant addresses do, and LOOKUP() is then a constant.  ps_chan[1]
 * shares ps_chan[0]'s bucket or not, nondeterministically.
 */
const volatile void *ps_chan[2];

/*
 * State classes.  "on CPU" means ci_curproc of some CPU.
 */
enum ps_class {
	PSC_RUN,	/* on CPU, SONPROC, maybe P_INSCHED */
	PSC_INSLP,	/* on CPU, SSLEEP, P_INSCHED, on slpque (sleep_setup
			   done, sleep_finish's SCHED_LOCK not yet taken) */
	PSC_INSLP_WOKEN,/* on CPU, SSLEEP, P_INSCHED, woken: no wchan */
	PSC_INSTOP_W,	/* on CPU, SSTOP, P_INSCHED, on slpque */
	PSC_INSTOP,	/* on CPU, SSTOP, P_INSCHED, no wchan */
	PSC_ASLEEP,	/* off CPU, SSLEEP, on slpque */
	PSC_STOPPED_W,	/* off CPU, SSTOP, on slpque */
	PSC_STOPPED,	/* off CPU, SSTOP, no wchan */
	PSC_RUNNABLE,	/* off CPU, SRUN, on its CPU's run queue */
	PSC_EXITING,	/* on CPU, SDEAD, on no list (exit1 to sched_exit) */
	PSC_SPCDEAD,	/* off CPU, SDEAD, on some CPU's spc_deadproc */
	PSC_DEAD,	/* off CPU, SDEAD, on deadproc */
	PSC_NCLASS
};

int ps_cls[PS_NALL];		/* class each thread was built in */

static int
ps_oncpu_class(int c)
{
	return c == PSC_RUN || c == PSC_INSLP || c == PSC_INSLP_WOKEN ||
	    c == PSC_INSTOP_W || c == PSC_INSTOP || c == PSC_EXITING;
}

/* CPU index p is ci_curproc of, or -1. */
static int
ps_oncpu(const struct proc *p)
{
	int c;

	for (c = 0; c < PS_NCPU; c++)
		if (ps_cpu[c]->ci_curproc == p)
			return c;
	return -1;
}

/* Signals the state may carry. */
static int
ps_nondet_sigset(void)
{
	int s = 0;

	if (nondet_int() & 1) s |= sigmask(SIGKILL);
	if (nondet_int() & 1) s |= sigmask(SIGSTOP);
	if (nondet_int() & 1) s |= sigmask(SIGCONT);
	if (nondet_int() & 1) s |= sigmask(SIGUSR1);
	if (nondet_int() & 1) s |= sigmask(SIGTSTP);
	if (nondet_int() & 1) s |= sigmask(SIGCHLD);
	return s;
}

static void
ps_build_process(struct process *pr, struct sigacts *sa, struct pgrp *pg)
{
	sa->ps_sigignore = nondet_int() & ~(sigmask(SIGKILL) |
	    sigmask(SIGSTOP) | sigmask(SIGCONT));
	sa->ps_sigcatch = nondet_int() & ~(sigmask(SIGKILL) |
	    sigmask(SIGSTOP)) & ~sa->ps_sigignore;
	sa->ps_sigflags = nondet_int();
	pg->pg_jobc = nondet_int() & 1;
	pr->ps_sigacts = sa;
	pr->ps_pgrp = pg;
	pr->ps_flags = nondet_int() & (PS_TRACED | PS_PPWAIT |
	    PS_STOPPING | PS_STOPPED | PS_SINGLEEXIT | PS_SINGLEUNWIND |
	    PS_EXITING | PS_COREDUMP | PS_CONTINUED | PS_WAITED |
	    PS_TRAPPED | PS_NOZOMBIE);
	pr->ps_siglist = ps_nondet_sigset();
	pr->ps_suspendcnt = nondet_int() & 3;
	pr->ps_nice = NZERO;
	pr->ps_threadcnt = 0;
	pr->ps_exitcnt = 0;
	pr->ps_single = NULL;
	PSR_TAILQ_INIT(&pr->ps_threads);
}

/*
 * Build a state that satisfies the invariant.  first: the class of
 * ps_thr[0] if >= 0 (the section's own thread, then on CPU 0), else
 * nondet.
 */
void
ps_build(int first)
{
	int i, c, cpu, cls, k;
	unsigned int f;

	for (c = 0; c < PS_NCPU; c++) {
		struct schedstate_percpu *spc = &ps_cpu[c]->ci_schedstate;

		ps_cpu[c]->ci_self = ps_cpu[c];
		ps_cpu[c]->ci_cpuid = c;
		spc->spc_idleproc = ps_idle[c];
		spc->spc_whichqs = 0;
		spc->spc_nrun = 0;
		spc->spc_schedflags = 0;
		ps_idle[c]->p_cpu = ps_cpu[c];
		ps_idle[c]->p_stat = SONPROC;
		ps_idle[c]->p_p = &ps_parent;
		ps_cpu[c]->ci_curproc = ps_idle[c];
	}
	ps_chan[0] = (const volatile void *)0x10000;		/* bucket 0 */
	ps_chan[1] = (const volatile void *)((nondet_int() & 1) ?
	    0x10010 : 0x10100);				/* bucket 0 or 1 */
	ps_seq = 0;

	ps_build_process(&ps_pr, &ps_sigacts, &ps_pgrp);
	ps_build_process(&ps_parent, &ps_psigacts, &ps_ppgrp);
	ps_pr.ps_pptr = &ps_parent;
	ps_pr.ps_pid = 2 + (nondet_int() & 1);	/* 2 or 3, never init */
	ps_parent.ps_pptr = &ps_parent;
	ps_parent.ps_pid = 1;
	ps_parent.ps_flags &= ~(PS_TRACED | PS_PPWAIT);

	for (i = 0; i < PS_NALL; i++) {
		struct proc *p = CBMC_NEW(struct proc);
		struct process *pr = i < PS_NTHR ? &ps_pr : &ps_parent;

		ps_thr[i] = p;
		ps_where[i] = NULL;
		ps_ord[i] = 0;
		p->p_p = pr;
		p->p_tid = 100 + i;
		cls = (i == 0 && first >= 0) ? first :
		    (int)((unsigned)nondet_int() % PSC_NCLASS);

		/* An on-CPU class needs a free CPU, else it is runnable. */
		cpu = (int)((unsigned)nondet_int() % PS_NCPU);
		if (i == 0 && first >= 0)
			cpu = 0;
		if (ps_oncpu_class(cls) &&
		    ps_cpu[cpu]->ci_curproc != ps_idle[cpu])
			cls = PSC_RUNNABLE;
		ps_cls[i] = cls;

		p->p_cpu = ps_cpu[cpu];
		p->p_runpri = p->p_usrpri = p->p_slppri = PS_PRI;
		p->p_siglist = ps_nondet_sigset();
		p->p_sigmask = ps_nondet_sigset() & ~sigcantmask;
		f = nondet_int() & (P_SUSPSIG | P_SUSPSINGLE | P_WEXIT |
		    P_SIGSUSPEND | P_TRACESINGLE);
		if (i != 0 && i != PS_NTHR)
			f |= P_THREAD;

		switch (cls) {
		case PSC_RUN:
			p->p_stat = SONPROC;
			/*
			 * P_SINTR: woken, not yet cleared by sleep_finish.
			 * P_INSCHED: setrunnable() of a thread inside
			 * proc_stop_setup()..proc_stop_finish() or
			 * sleep_setup()..sleep_finish() made it SONPROC;
			 * the finish clears P_INSCHED.
			 */
			f |= nondet_int() & (P_SINTR | P_INSCHED);
			break;
		case PSC_INSLP:
		case PSC_INSTOP_W:
		case PSC_ASLEEP:
		case PSC_STOPPED_W:
			p->p_stat = (cls == PSC_INSLP || cls == PSC_ASLEEP) ?
			    SSLEEP : SSTOP;
			p->p_wchan = ps_chan[nondet_int() & 1];
			p->p_wmesg = "ps";
			ps_tq_insert(&slpque[PS_LOOKUP(p->p_wchan)], p);
			f |= nondet_int() & P_SINTR;
			if (cls == PSC_INSLP || cls == PSC_INSTOP_W)
				f |= P_INSCHED;
			break;
		case PSC_INSLP_WOKEN:
		case PSC_INSTOP:
			p->p_stat = cls == PSC_INSLP_WOKEN ? SSLEEP : SSTOP;
			f |= P_INSCHED | (nondet_int() & P_SINTR);
			break;
		case PSC_STOPPED:
			p->p_stat = SSTOP;
			f |= nondet_int() & P_SINTR;
			break;
		case PSC_RUNNABLE:
			p->p_stat = SRUN;
			f |= nondet_int() & P_SINTR;	/* woken sleeper */
			ps_tq_insert(&p->p_cpu->ci_schedstate.spc_qs[PS_PRI >> 2],
			    p);
			p->p_cpu->ci_schedstate.spc_whichqs |= 1U << (PS_PRI >> 2);
			p->p_cpu->ci_schedstate.spc_nrun++;
			break;
		case PSC_EXITING:
			p->p_stat = SDEAD;
			f |= P_WEXIT;
			break;
		case PSC_SPCDEAD:
			p->p_stat = SDEAD;
			f |= P_WEXIT;
			ps_tq_insert(&p->p_cpu->ci_schedstate.spc_deadproc, p);
			break;
		default:
			p->p_stat = SDEAD;
			f |= P_WEXIT;
			ps_tq_insert(&deadproc, p);
			break;
		}
		p->p_flag = f;
		if (ps_oncpu_class(cls))
			ps_cpu[cpu]->ci_curproc = p;

		/* Threads past exit1's unlink are off ps_threads. */
		if (p->p_stat != SDEAD) {
			PSR_TAILQ_INSERT_TAIL(&pr->ps_threads, p, p_thr_link);
			pr->ps_threadcnt++;
		} else
			pr->ps_exitcnt++;
	}
	/*
	 * A process whose last thread has left ps_threads is exiting:
	 * that thread ran exit1() with EXIT_NORMAL (P_HASSIBLING was
	 * false), which sets PS_EXITING first.  prsignal() relies on it.
	 */
	if (ps_pr.ps_threadcnt == 0)
		ps_pr.ps_flags |= PS_EXITING;
	if (ps_parent.ps_threadcnt == 0)
		ps_parent.ps_flags |= PS_EXITING;
	ps_pr.ps_mainproc = ps_thr[0];
	ps_parent.ps_mainproc = ps_thr[PS_NTHR];
	k = nondet_int() & 3;
	if (k < PS_NTHR && ps_thr[k]->p_stat != SDEAD)
		ps_pr.ps_single = ps_thr[k];
	ps_switched = 0;
}

/*
 * The invariant, checked on every thread.  Each conjunct has its own
 * text, so a failure names the rule.
 */
void
ps_check(void)
{
	int i, c;

	for (c = 0; c < PS_NCPU; c++) {
		struct schedstate_percpu *spc = &ps_cpu[c]->ci_schedstate;
		uint32_t m = 0;
		u_int n = 0;

		for (i = 0; i < PS_NALL; i++) {
			struct proc *p = ps_thr[i];

			if (p->p_cpu == ps_cpu[c] && ps_where[i] ==
			    &spc->spc_qs[p->p_runpri >> 2]) {
				m |= 1U << (p->p_runpri >> 2);
				n++;
			}
		}
		__CPROVER_assert(spc->spc_whichqs == m,
		    "inv: spc_whichqs matches the run queues");
		__CPROVER_assert(spc->spc_nrun == n,
		    "inv: spc_nrun counts the run queues");
	}

	for (i = 0; i < PS_NALL; i++) {
		struct proc *p = ps_thr[i];
		const void *w = ps_where[i];
		int on = ps_oncpu(p) >= 0;
		int ins = (p->p_flag & P_INSCHED) != 0;
		int deadlist = 0;

		for (c = 0; c < PS_NCPU; c++)
			if (w == &ps_cpu[c]->ci_schedstate.spc_deadproc)
				deadlist = 1;
		if (w == &deadproc)
			deadlist = 1;

		if (p->p_wchan != NULL)
			__CPROVER_assert(w == &slpque[PS_LOOKUP(p->p_wchan)],
			    "inv: p_wchan set: on its sleep queue");
		else if (p->p_stat == SRUN && !on)
			__CPROVER_assert(w ==
			    &p->p_cpu->ci_schedstate.spc_qs[p->p_runpri >> 2],
			    "inv: SRUN off CPU: on its run queue");
		else if (p->p_stat == SDEAD && !on)
			__CPROVER_assert(deadlist,
			    "inv: SDEAD off CPU: on a dead list");
		else
			__CPROVER_assert(w == NULL,
			    "inv: otherwise on no list");
		__CPROVER_assert(p->p_wchan == NULL ||
		    p->p_stat == SSLEEP || p->p_stat == SSTOP,
		    "inv: p_wchan set only in SSLEEP or SSTOP");
		if (on) {
			__CPROVER_assert(p->p_stat == SONPROC ||
			    p->p_stat == SDEAD ||
			    ((p->p_stat == SSLEEP || p->p_stat == SSTOP) &&
			    ins),
			    "inv: on CPU: SONPROC, SDEAD or P_INSCHED");
			__CPROVER_assert((p->p_stat != SONPROC &&
			    p->p_stat != SDEAD) || p->p_wchan == NULL,
			    "inv: SONPROC or SDEAD: no p_wchan");
		} else {
			__CPROVER_assert(p->p_stat != SONPROC,
			    "inv: off CPU is not SONPROC");
			__CPROVER_assert(!ins,
			    "inv: off CPU has no P_INSCHED");
			__CPROVER_assert(p->p_stat != SSLEEP ||
			    p->p_wchan != NULL,
			    "inv: off CPU SSLEEP has p_wchan");
		}
	}
}

/*
 * Models.  List them in "replace":
 *	mtx_enter:ps_mtx_enter
 *	mtx_leave:ps_mtx_leave
 *	cpu_switchto:ps_cpu_switchto
 *	sched_choosecpu:ps_sched_choosecpu
 *	sched_steal_proc:ps_sched_steal_proc
 */
void
ps_mtx_enter(struct mutex *mtx)
{
	__CPROVER_assert(mtx_owner(mtx) != mtx_curcpu(),
	    "mtx_enter: not recursive");
	mtx->mtx_owner = mtx_curcpu();
}

void
ps_mtx_leave(struct mutex *mtx)
{
	__CPROVER_assert(mtx_owner(mtx) == mtx_curcpu(),
	    "mtx_leave: held by this CPU");
	mtx->mtx_owner = 0;
}

void
ps_cpu_switchto(struct proc *old, struct proc *new)
{
	__CPROVER_assert(old == NULL || old == curcpu()->ci_curproc,
	    "cpu_switchto: old is curproc");
	__CPROVER_assert(new->p_cpu == curcpu() ||
	    new == curcpu()->ci_schedstate.spc_idleproc,
	    "cpu_switchto: new is on this CPU");
	__CPROVER_assert(new == curcpu()->ci_schedstate.spc_idleproc ||
	    ps_oncpu(new) < 0, "cpu_switchto: new is not on a CPU");
	curcpu()->ci_curproc = new;
	new->p_stat = SONPROC;			/* locore does this */
	ps_switched = 1;
	ps_check();
	/*
	 * The section ends here: the rest of mi_switch() runs when the
	 * old thread is switched back in, from a PSC_RUN state.
	 */
	__CPROVER_assume(0);
}

struct cpu_info *
ps_sched_choosecpu(struct proc *p)
{
	return ps_cpu[(unsigned)nondet_int() % PS_NCPU];
}

struct proc *
ps_sched_steal_proc(struct cpu_info *self)
{
	return NULL;
}

/* Lock state a section starts with. */
static void
ps_hold(struct mutex *mtx)
{
	mtx->mtx_owner = mtx_curcpu();
}

#endif /* PROCSCHED_H */
