/*
 * kern/reap_wait: reaper(), dowait6(), proc_finish_wait(), process_zap()
 * and process_reparent() (kern/kern_exit.c, real) running against each
 * other, without and with a global rwlock (allproc_lock) around them.
 *
 * Two threads at a time: the main one runs from start to end, and at
 * every point where it gives up the kernel lock (a sleep, or the wait for
 * the kernel lock itself) up to two others run, one after the other and
 * each until it returns or sleeps for an event:
 *  MAIN 0: main is the reaper with pr to reap; the others are wait4(2)
 *          or waitid(2) calls of pr's parent, and of its original parent
 *          if pr is traced.
 *  MAIN 1: main is such a call of pr's parent; the others are the reaper
 *          with pr to reap (once) and a second thread of the parent.
 *  MAIN 2: as MAIN 1, but main is a call of O, pr's original parent, for
 *          a pr traced by Q (SCEN TRACED).
 * All threads but the reaper hold the kernel lock when they run.  A
 * thread of the second kind that meets a lock the main thread holds
 * cannot run there: that path ends (the path where it did not start is
 * explored too), after the checks on whom it waits for (WAITCHECK).
 *
 * Processes: pr (exiting; PS_NOZOMBIE and a child of init, or a child of
 * Q, perhaps traced by Q with O as its original parent), a living sibling
 * in any stop, trap or continue state (not if pr is traced), Q, O, init.
 *
 * Sleeps (from reading the functions, which are models here):
 *  - knote_processexit(pr): twice (kqueue_ps_list_lock, and
 *    knote_acquire in klist_invalidate), touching pr after each;
 *  - chgproccnt(): once (uidinfolk, malloc);
 *  - vrele(): when it drops the last reference (vn_lock, VOP_INACTIVE);
 *    fusefs_inactive sends FUSE_RELEASE and sleeps, without a timeout
 *    and not interruptibly, until the daemon has answered (fb_queue);
 *  - rw_enter_write(): perhaps (another thread had the lock);
 *  - sleep_finish().
 * prsignal, leavepgrp touch the process they get; neither sleeps.
 *
 * Properties:
 *  S1 no use of a freed process, proc or rusage, no double free (pointer
 *     checks), no failing KASSERT;
 *  S2 "sleeps with a zombie child to report": dowait6 does not go to
 *     sleep while a child it waits for is a zombie;
 *  D1 "allproc_lock entered by its owner" (rw_enter panics);
 *  D2 "no mutex held at a sleep";
 *  D3 "locks released": none held when dowait6 returns or sleeps for an
 *     event, or when the reaper is done;
 *  and with WAITCHECK 1, for an unrelated process's wait4(2) that starts
 *  while the main thread sleeps:
 *  C1 "wait4 blocked behind a sleeping vrele", and "... chgproccnt": it
 *     does not wait for a thread that sleeps in process_zap();
 *  with WAITCHECK 2, for a wait4(2) of the FUSE daemon that main's vrele
 *  waits for:
 *  D4 "deadlock: daemon waits for allproc_lock, its owner for daemon".
 *
 * Not covered: exit1, fork and ptrace (kernel lock, no sleep between
 * their list operations) as other threads; a third thread; the second
 * thread's own sleeps (MAIN swaps the roles); fairness; plain accesses
 * outside the kernel lock.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/mutex.h>
#include <sys/rwlock.h>
#include <sys/pool.h>
#include <sys/atomic.h>
#include <machine/cpu.h>
#include "cbmc_harness.h"

#ifndef MAIN
#define MAIN		0
#endif
#ifndef WAITCHECK
#define WAITCHECK	0
#endif
#define PLAIN		0
#define NOZOMBIE	1
#define TRACED		2
#ifndef SCEN
#define SCEN		PLAIN
#endif
#ifndef PRFIRST
#define PRFIRST		1
#endif

static struct cpu_info ci0;
#undef curcpu
#define curcpu()	(&ci0)

#undef atomic_setbits_int
#undef atomic_clearbits_int
#undef atomic_inc_int
#undef atomic_dec_int
#undef atomic_load_int
#define atomic_setbits_int(p, v)	((void)(*(p) |= (v)))
#define atomic_clearbits_int(p, v)	((void)(*(p) &= ~(v)))
#define atomic_inc_int(p)		((void)(++*(p)))
#define atomic_dec_int(p)		((void)(--*(p)))
#define atomic_load_int(p)		(*(p))

static void klock(void);
static void kunlock(void);
static void reaper_idle(void);
#undef KERNEL_LOCK
#undef KERNEL_UNLOCK
#undef SCHED_ASSERT_UNLOCKED
#define KERNEL_LOCK()		klock()
#define KERNEL_UNLOCK()		kunlock()
#define SCHED_ASSERT_UNLOCKED()	do { } while (0)
/* deadproc is empty: this reaper is done (its loop has no exit) */
#define msleep_nsec(a, b, c, d, e) do { reaper_idle(); return; } while (0)

/* see the pitfall about _Q_INVALIDATE under DIAGNOSTIC */
#undef _Q_INVALIDATE
#define _Q_INVALIDATE(a)

#include "kern_exit.c"

enum { T_NONE, T_REAPER, T_WAIT, T_WAIT2, T_OPARENT, T_OTHER, T_DAEMON };
enum { S_KNOTE = 1, S_UID, S_VRELE, S_KLOCK, S_RW, S_EVENT };

struct process *initprocess;
struct processlist zombprocess;
struct pool process_pool, proc_pool, rusage_pool;
int nprocesses = 10, nthreads = 10;

static int cur;			/* the running thread */
static int kl;			/* owner of the kernel lock */
static int rwowner;		/* owner of allproc_lock */
static int mtxs;		/* mutexes held */
static int nested;		/* the running thread is not the main one */
static int mainsleep;		/* where the main thread sleeps */
static int reaped;		/* the reaper has run */

static struct process *Q, *O, *U, *pr0, *sib;
static struct proc *pmain;
static struct proc tq, tq2, to, tu;

/* arguments of the dowait6 call that is running */
struct wargs {
	idtype_t	idtype;
	id_t		id;
	int		options;
};
static struct wargs wa;

static void run_wait(int, struct proc *);
static void run_reaper(void);

/* the thread gives up the kernel lock; others run */
static void
sleeppoint(int where)
{
	int saved = cur, held = kl == cur;

	__CPROVER_assert(mtxs == 0, "no mutex held at a sleep");
	if (nested)
		return;
	if (held)
		kl = T_NONE;
	mainsleep = where;
	nested = 1;
#if WAITCHECK == 1
	if (nondet_bool())
		run_wait(T_OTHER, &tu);
#elif WAITCHECK == 2
	if (where == S_VRELE && nondet_bool())
		run_wait(T_DAEMON, &tu);
#endif
#if MAIN == 0
	if (nondet_bool())
		run_wait(T_WAIT, &tq);
	if (SCEN == TRACED && nondet_bool())
		run_wait(T_OPARENT, &to);
#else
	if (where == S_UID || where == S_VRELE)
		/* main is in process_zap(pr); constant, so a cheap cut */
		__CPROVER_assert(reaped, "only a reaped process is zapped");
	else if (!reaped && nondet_bool())
		run_reaper();
	if (nondet_bool())
		run_wait(T_WAIT2, &tq2);	/* of Q, for MAIN 2 as well */
#endif
	nested = 0;
	mainsleep = 0;
	cur = saved;
	if (held) {
		__CPROVER_assert(kl == T_NONE, "kernel lock is free");
		kl = cur;
	}
}

static void
klock(void)
{
	__CPROVER_assert(kl != cur, "kernel lock not held twice here");
	sleeppoint(S_KLOCK);
	__CPROVER_assert(kl == T_NONE, "kernel lock is free");
	kl = cur;
}

static void
kunlock(void)
{
	__CPROVER_assert(kl == cur, "kernel lock released by its owner");
	kl = T_NONE;
}

void
model_mtx_enter(struct mutex *mtx)
{
	__CPROVER_assert(mtx->mtx_owner == NULL, "mtx_enter: not recursive");
	mtx->mtx_owner = curcpu();
	mtxs++;
}

void
model_mtx_leave(struct mutex *mtx)
{
	__CPROVER_assert(mtx->mtx_owner == curcpu(), "mtx_leave: held");
	mtx->mtx_owner = NULL;
	mtxs--;
}

/* the only rwlock kern_exit.c takes is the patch's */
void
model_rw_enter_write(struct rwlock *rwl)
{
	(void)rwl;
	__CPROVER_assert(mtxs == 0, "no mutex held at a sleep");
	__CPROVER_assert(rwowner != cur, "allproc_lock entered by its owner");
	if (rwowner != T_NONE) {
		/* nested: the main thread has it and sleeps in mainsleep */
		if (cur == T_OTHER) {
			__CPROVER_assert(mainsleep != S_VRELE,
			    "wait4 blocked behind a sleeping vrele");
			__CPROVER_assert(mainsleep != S_UID,
			    "wait4 blocked behind a sleeping chgproccnt");
			__CPROVER_assert(mainsleep == S_VRELE ||
			    mainsleep == S_UID || mainsleep == S_KNOTE ||
			    mainsleep == S_KLOCK,
			    "allproc_lock's owner sleeps only in known places");
		}
		if (cur == T_DAEMON)
			__CPROVER_assert(0, "deadlock: daemon waits for "
			    "allproc_lock, its owner for daemon");
		__CPROVER_assume(0);
	}
	if (nondet_bool())
		sleeppoint(S_RW);
	__CPROVER_assert(rwowner == T_NONE, "allproc_lock is free");
	rwowner = cur;
}

void
model_rw_exit_write(struct rwlock *rwl)
{
	(void)rwl;
	__CPROVER_assert(rwowner == cur, "allproc_lock released by its owner");
	rwowner = T_NONE;
}

static void
touch(struct process *pr)
{
	model_mtx_enter(&pr->ps_mtx);
	pr->ps_siglist |= 0;
	model_mtx_leave(&pr->ps_mtx);
}

void
model_knote_processexit(struct process *pr)
{
	__CPROVER_assert(kl == cur, "knote_processexit: kernel lock");
	if (nondet_bool())
		sleeppoint(S_KNOTE);
	touch(pr);
	if (nondet_bool())
		sleeppoint(S_KNOTE);
	touch(pr);
}

int
model_chgproccnt(uid_t uid, int diff)
{
	(void)uid;
	(void)diff;
	if (nondet_bool())
		sleeppoint(S_UID);
	return (1);
}

int
model_vrele(struct vnode *vp)
{
	__CPROVER_assert(vp->v_usecount > 0, "vrele: ref cnt");
	if (--vp->v_usecount == 0)
		sleeppoint(S_VRELE);
	return (0);
}

void
model_prsignal(struct process *pr, int sig)
{
	(void)sig;
	touch(pr);
}

void
model_leavepgrp(struct process *pr)
{
	touch(pr);
}

int
model_sleep_finish(uint64_t ns, int do_sleep)
{
	struct process *me = cur == T_WAIT ? Q : cur == T_WAIT2 ? Q :
	    cur == T_OPARENT ? O : U;
	struct process *c;

	(void)ns;
	__CPROVER_assert(rwowner != cur, "locks released");
	if (nested)
		__CPROVER_assert(do_sleep, "no event while none else ran");
	else if (!do_sleep)
		return (0);
	LIST_FOREACH(c, &me->ps_children, ps_sibling)
		__CPROVER_assert(!((c->ps_flags & PS_ZOMBIE) &&
		    (wa.options & WEXITED) && (wa.idtype == P_ALL ||
		    wa.id == c->ps_pid)),
		    "sleeps with a zombie child to report");
	if (nested)
		return (EINTR);		/* this thread's run ends */
	sleeppoint(S_EVENT);
	if (!(me->ps_flags & PS_WAITEVENT))
		return (EINTR);		/* only a signal wakes it */
	return (0);
}

static void
run_wait(int who, struct proc *t)
{
	struct rusage ru;
	siginfo_t si;
	register_t rv[2];
	struct wargs save = wa;
	int status;

	cur = who;
	__CPROVER_assert(kl == T_NONE, "kernel lock is free");
	kl = cur;
	wa.idtype = nondet_bool() ? P_ALL : P_PID;
	wa.id = nondet_bool() ? 100 : 101;
	wa.options = nondet_int() & (WEXITED | WTRAPPED | WUNTRACED |
	    WCONTINUED | WNOHANG | WNOWAIT);
	/* no NULL results: those calls access less */
	(void)dowait6(t, wa.idtype, wa.id, &status, wa.options, &ru, &si, rv);
	__CPROVER_assert(rwowner != who && mtxs == 0, "locks released");
	kunlock();
	wa = save;
}

static void
reaper_idle(void)
{
	model_mtx_leave(&deadproc_mutex);
	__CPROVER_assert(rwowner != T_REAPER && kl != T_REAPER && mtxs == 0,
	    "locks released");
}

static void
run_reaper(void)
{
	cur = T_REAPER;
	reaped = 1;
	kl = cur;
	TAILQ_INSERT_TAIL(&deadproc, pmain, p_runq);
	reaper(NULL);
}

static struct process *
mkproc(pid_t pid)
{
	struct process *p = CBMC_NEW(struct process);

	p->ps_pid = pid;
	p->ps_flags = 0;
	p->ps_mtx.mtx_owner = NULL;
	p->ps_opptr = NULL;
	p->ps_textvp = NULL;
	p->ps_ucred = CBMC_NEW(struct ucred);
	p->ps_ru = CBMC_NEW(struct rusage);
	LIST_INIT(&p->ps_children);
	LIST_INIT(&p->ps_orphans);
	TAILQ_INIT(&p->ps_threads);
	p->ps_threadcnt = 0;
	p->ps_exitcnt = 1;
	return (p);
}

int
main(void)
{
	const int nozombie = SCEN == NOZOMBIE, traced = SCEN == TRACED;

	process_pool.pr_size = sizeof(struct process);
	proc_pool.pr_size = sizeof(struct proc);
	rusage_pool.pr_size = sizeof(struct rusage);
	LIST_INIT(&zombprocess);
	TAILQ_INIT(&deadproc);
	deadproc_mutex.mtx_owner = NULL;

	initprocess = mkproc(1);
	O = mkproc(3);
	U = mkproc(4);
	pr0 = mkproc(100);
	sib = mkproc(101);
	/* exit1 gives a PS_NOZOMBIE process to init */
	Q = nozombie ? initprocess : mkproc(2);
	tq.p_p = Q;
	tq2.p_p = Q;
	to.p_p = O;
	tu.p_p = U;

	/* pr as exit1 leaves it */
	pmain = CBMC_NEW(struct proc);
	pmain->p_p = pr0;
	pmain->p_flag = 0;
	pr0->ps_mainproc = pmain;
	pr0->ps_flags = PS_EXITING;
	pr0->ps_pptr = Q;
	if (nondet_bool()) {
		pr0->ps_textvp = CBMC_NEW(struct vnode);
		pr0->ps_textvp->v_usecount = nondet_bool() ? 1 : 2;
	}
	if (nozombie)
		pr0->ps_flags |= PS_NOZOMBIE;
	else
		LIST_INSERT_HEAD(&zombprocess, pr0, ps_list);
	if (traced) {
		pr0->ps_flags |= PS_TRACED | PS_ORPHAN;
		pr0->ps_opptr = O;
		LIST_INSERT_HEAD(&O->ps_orphans, pr0, ps_orphan);
	}
	sib->ps_pptr = Q;
	sib->ps_flags = nondet_int() & (PS_STOPPED | PS_TRAPPED | PS_TRACED |
	    PS_WAITED | PS_CONTINUED);
	if (!PRFIRST)
		LIST_INSERT_HEAD(&Q->ps_children, pr0, ps_sibling);
	if (SCEN != TRACED)
		LIST_INSERT_HEAD(&Q->ps_children, sib, ps_sibling);
	if (PRFIRST)
		LIST_INSERT_HEAD(&Q->ps_children, pr0, ps_sibling);

#if MAIN == 0
	run_reaper();
#elif MAIN == 1
	run_wait(T_WAIT, &tq);
#else
	run_wait(T_OPARENT, &to);
#endif
	__CPROVER_assert(rwowner == T_NONE && kl == T_NONE && mtxs == 0,
	    "locks released");
	return (0);
}
