/*
 * kern/reap_wait with exit1(), fork1() and ptrace_ctrl() (all real) as the
 * other threads.  pr is a process that exits; Q is its parent, or its
 * tracer if SCEN is TRACED, and then O is its original parent; sib is
 * another child of Q; U is an unrelated process, the parent of Q and O.
 *
 * Nothing here holds allproc_lock across these three, and their list work
 * is done under the kernel lock without a sleep.  So each runs as one step,
 * at one of the main thread's sleeps (ACTN, ACTLATE).
 *
 * MAIN	0 the reaper, 1 a thread of Q waits, 2 O waits, 3 pr's exit1,
 *	4 init waits (pr and sib are handed to it when Q exits)
 * -DNOWEXITED also checks waits without WEXITED, -DPROBE fails at the
 * points that a run has to reach.  The default settings show the KASSERT
 * of process_reparent() in FINDINGS.  run.sh has the rest.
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
#define MAIN		3
#endif
#define WAITCHECK	0
/*
 * The environment acts at the main thread's ACTN'th sleep, and if ACTLATE
 * after the reaper's run there.  WAITER: who else waits, 1 Q, 2 O, 3 init.
 */
#ifndef ACTN
#define ACTN		1
#endif
/* the main thread's sleep at which the reaper runs; 0: any or none */
#ifndef REAPN
#define REAPN		0
#endif
#ifndef ACTLATE
#define ACTLATE		0
#endif
#ifndef MAXVISIT
#define MAXVISIT	(MAIN == 0 ? 6 : MAIN != 1 || NOCLD ? 7 : 5)
#endif
#ifndef WAITER
#define WAITER		0
#endif
#define E_NONE		0
#define E_EXITQ		1	/* pr's parent (or tracer) exits */
#define E_EXITO		2	/* pr's original parent exits */
#define E_EXITSIB	3	/* another child of Q exits */
#define E_FORK		4	/* a thread of Q forks */
#define E_ATTACH	5	/* U attaches to sib */
#define E_ATTACHQ	6	/* Q attaches to its child sib */
#define E_DETACH	7	/* Q detaches from sib (original parent O) */
#define E_FORKT		8	/* as E_FORK, with Q traced by U */
#ifndef ENV
#define ENV		E_NONE
#endif
#ifndef NOCLD
#define NOCLD		1	/* processes that set SA_NOCLDWAIT: 1 Q, 2 O */
#endif
#define PLAIN		0
#define NOZOMBIE	1
#define TRACED		2	/* by Q, which is not its parent */
#define OWNTRACED	3	/* by its parent Q */
#ifndef SCEN
#define SCEN		TRACED
#endif
/* MAIN 3: Q exits after pr's exit1, before the reaper has run */
#ifndef LATEQ
#define LATEQ		0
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


/* an exiting thread goes to the reaper's queue and its run ends */
#define exit1(p, a, b, c)	real_exit1(p, a, b, c)
#define sched_exit(p)		do { exit_done(p); return; } while (0)
static void exit_done(struct proc *);
#undef SCHED_LOCK
#undef SCHED_UNLOCK
#define SCHED_LOCK()		do { } while (0)
#define SCHED_UNLOCK()		do { } while (0)
void real_exit1(struct proc *, int, int, int);
#include "kern_exit.c"
#undef exit1
#undef msleep_nsec
#include "kern_fork.c"
#define PTRACE
#include "sys_process.c"

enum { T_NONE, T_REAPER, T_WAIT, T_WAIT2, T_OPARENT, T_OTHER, T_DAEMON,
	T_INIT, T_ENV };
enum { S_KNOTE = 1, S_UID, S_VRELE, S_KLOCK, S_RW, S_EVENT, S_EXIT };

struct process *initprocess;
struct processlist zombprocess, allprocess;
struct proclist allproc;

struct pool process_pool, proc_pool, rusage_pool;
int nprocesses = 10, nthreads = 10;

static int cur;			/* the running thread */
static int kl;			/* owner of the kernel lock */
static int rwowner;		/* owner of allproc_lock */
static int mtxs;		/* mutexes held */
static int nested;		/* the running thread is not the main one */
static int mainsleep;		/* where the main thread sleeps */
static int reaped;		/* the reaper has run */
static int visit;		/* sleeps of the main thread so far */
static int woken;		/* wakeup(9) of the main thread's process */
static struct process *mainproc;
static int q_gone, o_gone, sib_gone, pr_gone;	/* exited: off the pid hash */

static struct process *Q, *O, *U, *pr0, *sib;
static struct proc *pmain;
static struct proc tq, tq2, to, tu, ti;
static struct proc *tsib;

/* arguments of the dowait6 call that is running */
struct wargs {
	idtype_t	idtype;
	id_t		id;
	int		options;
};
static struct wargs wa;

static void run_wait(int, struct proc *);
static void run_reaper(void);
static void run_exit(struct proc *);
static void run_fork(void);
static void run_ptrace(void);

#ifdef PROBE
#define PROBED(m)	__CPROVER_assert(0, m)
#else
#define PROBED(m)	do { } while (0)
#endif

static void
act(void)
{
#if ENV == E_EXITQ
	run_exit(&tq);
#elif ENV == E_EXITO
	run_exit(&to);
#elif ENV == E_EXITSIB
	run_exit(tsib);
#elif ENV == E_FORK || ENV == E_FORKT
	run_fork();
#elif ENV >= E_ATTACH && ENV <= E_DETACH
	run_ptrace();
#endif
}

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
	visit++;
	if (visit == ACTN && !ACTLATE) {
		act();
		PROBED("probe: acted");
	}
#if MAIN == 1 || MAIN == 2 || MAIN == 4
	if (where != S_UID && where != S_VRELE && !reaped &&
	    (REAPN ? visit == REAPN : nondet_bool())) {
		run_reaper();
		__CPROVER_assert(visit <= (MAIN != 1 ? 6 : NOCLD ? 5 : 3),
		    "reaper positions tried");
		PROBED("probe: reaper ran");
		if (visit == ACTN && ACTLATE) {
			act();
			PROBED("probe: acted");
		}
	}
#endif
#if WAITER == 1
	if (!q_gone && nondet_bool())
		run_wait(T_WAIT2, &tq2);
#elif WAITER == 2
	if (!o_gone && nondet_bool())
		run_wait(T_OPARENT, &to);
#elif WAITER == 3
	if (nondet_bool())
		run_wait(T_INIT, &ti);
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
	sleeppoint(S_KNOTE);
	touch(pr);
	sleeppoint(S_KNOTE);
	touch(pr);
}

int
model_chgproccnt(uid_t uid, int diff)
{
	(void)uid;
	(void)diff;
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
	    cur == T_OPARENT ? O : cur == T_INIT ? initprocess : U;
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
	__CPROVER_assert(!LIST_EMPTY(&me->ps_children) ||
	    !LIST_EMPTY(&me->ps_orphans), "sleeps with nothing to wait for");
	if (nested)
		return (EINTR);		/* this thread's run ends */
	woken = 0;
	sleeppoint(S_EVENT);
	if (woken)
		return (0);
	/* nobody woke it: then nothing may have happened that it waits for */
	LIST_FOREACH(c, &me->ps_children, ps_sibling)
		__CPROVER_assert(!((c->ps_flags & PS_ZOMBIE) &&
		    (wa.options & WEXITED) && (wa.idtype == P_ALL ||
		    wa.id == c->ps_pid)),
		    "left asleep with a zombie child to report");
	/* PT_DETACH by another thread can take the last child silently */
	if (ENV != E_DETACH) {
		struct process *m = NULL;

		LIST_FOREACH(c, &me->ps_children, ps_sibling)
			if (!(c->ps_flags & PS_NOZOMBIE) &&
			    (wa.idtype == P_ALL || wa.id == c->ps_pid))
				m = c;
		LIST_FOREACH(c, &me->ps_orphans, ps_orphan)
			if (wa.idtype == P_ALL || wa.id == c->ps_pid)
				m = c;
		__CPROVER_assert(m != NULL || !(wa.options & WEXITED),
		    "left asleep with no child to wait for");
#ifdef NOWEXITED
		/* fails: nothing wakes it when another thread reaps */
		__CPROVER_assert(m != NULL || (wa.options & WEXITED),
		    "left asleep with no child, without WEXITED");
#endif
	}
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
	if (nested) {
		/* the other waiter only matters if it can take pr */
		wa.idtype = P_PID;
		wa.id = 100;
		wa.options = WEXITED;
	} else if (MAIN == 2 || MAIN == 4) {
		/* O and init: for any child's exit */
		wa.idtype = P_ALL;
		wa.id = 0;
		wa.options = WEXITED;
	} else {
		wa.idtype = nondet_bool() ? P_ALL : P_PID;
		wa.id = nondet_bool() ? 100 : 101;
		wa.options = nondet_int() & (WEXITED | WTRAPPED | WUNTRACED |
		    WCONTINUED | WNOHANG | WNOWAIT);
	}
	/* no NULL results: those calls access less */
	(void)dowait6(t, wa.idtype, wa.id, &status, wa.options, &ru, &si, rv);
	__CPROVER_assert(rwowner != who && mtxs == 0, "locks released");
	kunlock();
	wa = save;
}

void
model_wakeup(const volatile void *chan)
{
	if (chan == mainproc)
		woken = 1;
}

/* exit1: the parts that sleep.  The kernel lock is theirs to release. */
void
model_fdfree(struct proc *p)
{
	(void)p;
	sleeppoint(S_EXIT);
}

void
model_uvm_purge(void)
{
	/* exit1 has released the kernel lock, if MULTIPROCESSOR */
	kl = T_NONE;
}

static void
exit_done(struct proc *p)
{
	if (p->p_p == Q)
		q_gone = 1;
	else if (p->p_p == O)
		o_gone = 1;
	else if (p->p_p == sib)
		sib_gone = 1;
	else
		pr_gone = 1;
	__CPROVER_assert(mtxs == 0 && rwowner != cur, "locks released");
	/* exit2; the one reaper gets to Q and O only after this run */
	if (ENV == E_EXITSIB)
		TAILQ_INSERT_TAIL(&deadproc, p, p_runq);
	kunlock();
}

static void
run_exit(struct proc *p)
{
	int saved = cur;

	/* threads of p's process in dowait6 would have to leave first */
	if (p->p_p == mainproc || (p->p_p->ps_flags & PS_EXITING) ||
	    p->p_p == initprocess)
		return;
	cur = p == pmain ? T_NONE + 100 : T_ENV;
	__CPROVER_assert(kl == T_NONE, "kernel lock is free");
	kl = cur;
	real_exit1(p, 0, 0, EXIT_NORMAL);
	cur = saved;
}

static struct process *newpr;
struct process *
model_process_new(struct proc *p, struct process *parent, int flags)
{
	(void)flags;
	newpr->ps_pptr = parent;
	newpr->ps_ppid = parent->ps_pid;
	newpr->ps_flags = PS_EMBRYO |
	    (flags & FORK_PTRACE ? parent->ps_flags & PS_TRACED : 0);
	newpr->ps_mainproc = p;
	p->p_p = newpr;
	return (newpr);
}

static struct proc newproc;
struct proc *
model_thread_new(struct proc *parent, vaddr_t uaddr)
{
	(void)parent;
	(void)uaddr;
	return (&newproc);
}

static void inv(struct process *);

static void
run_fork(void)
{
	register_t rv[2];
	int error;

	if (q_gone)
		return;
	cur = T_ENV;
	kl = cur;
	error = fork1(&tq, FORK_FORK |
	    ((Q->ps_flags & PS_TRACED) ? FORK_PTRACE : 0), child_return, NULL,
	    rv, NULL);
	if (error == 0) {
		PROBED("probe: forked");
		inv(newpr);
	}
	kunlock();
}

struct process *
model_prfind(pid_t pid)
{
	return (pid == 101 && !sib_gone ? sib : pid == 100 && !pr_gone ? pr0 :
	    pid == 2 && !q_gone ? Q : NULL);
}

static void
run_ptrace(void)
{
	struct proc *t = ENV == E_ATTACH ? &tu : &tq;

	if (t == &tq && q_gone)
		return;
	cur = T_ENV;
	kl = cur;
	if (ptrace_ctrl(t, ENV == E_DETACH ? PT_DETACH : PT_ATTACH, 101,
	    (caddr_t)1, 0) == 0)
		PROBED("probe: ptraced");
	kunlock();
}

/* the lists and links of a process that is still there agree */
static void
inv(struct process *p)
{
	struct process *c;
	int n = 0;

	LIST_FOREACH(c, &p->ps_pptr->ps_children, ps_sibling)
		if (c == p)
			n++;
	__CPROVER_assert(n == 1, "on its parent's ps_children");
	__CPROVER_assert(!(q_gone && Q != initprocess && p->ps_pptr == Q) &&
	    !(o_gone && p->ps_pptr == O), "its parent has not exited");
	__CPROVER_assert(!(q_gone && Q != initprocess && p->ps_opptr == Q) &&
	    !(o_gone && p->ps_opptr == O),
	    "its original parent has not exited");
	__CPROVER_assert(!(p->ps_flags & PS_ORPHAN) ||
	    ((p->ps_flags & PS_TRACED) && p->ps_opptr != NULL &&
	    p->ps_opptr != p->ps_pptr), "an orphan is traced by another");
	__CPROVER_assert((p->ps_flags & PS_TRACED) || p->ps_opptr == NULL,
	    "ps_opptr only while traced");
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
#if MAIN != 3
	TAILQ_INSERT_HEAD(&deadproc, pmain, p_runq);
#endif
	reaper(NULL);
}

static struct pidhashhead ahash;
static struct tidhashhead thash;
static struct pgrp pgrp0;
struct tidhashhead *tidhashtbl;
struct pidhashhead *pidhashtbl;
u_long tidhash, pidhash;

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
	p->ps_single = NULL;
	p->ps_trapped = NULL;
	p->ps_pgrp = NULL;
	p->ps_tracevp = NULL;
	p->ps_sigacts = CBMC_NEW(struct sigacts);
	p->ps_sigacts->ps_sigflags = 0;
	p->ps_refcnt.r_refs = 1;
	return (p);
}

/* p is alive with the one thread t, on the system's lists */
static void
alive(struct process *p, struct proc *t)
{
	p->ps_mainproc = t;
	p->ps_threadcnt = 1;
	p->ps_exitcnt = 0;
	TAILQ_INSERT_TAIL(&p->ps_threads, t, p_thr_link);
	t->p_p = p;
	t->p_flag = 0;
	t->p_limit = NULL;
	t->p_ucred = p->ps_ucred;
	LIST_INSERT_HEAD(&allprocess, p, ps_list);
	LIST_INSERT_HEAD(&pgrp0.pg_members, p, ps_pglist);
	LIST_INSERT_HEAD(&ahash, p, ps_hash);
	LIST_INSERT_HEAD(&allproc, t, p_list);
	LIST_INSERT_HEAD(&thash, t, p_hash);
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
	ti.p_p = initprocess;
	LIST_INIT(&allprocess);
	LIST_INIT(&allproc);
	LIST_INIT(&ahash);
	LIST_INIT(&thash);
	tidhashtbl = &thash;
	pidhashtbl = &ahash;
	tidhash = pidhash = 0;
	if (Q != initprocess)
		alive(Q, &tq);
	alive(O, &to);
	alive(U, &tu);
	tsib = CBMC_NEW(struct proc);
	alive(sib, tsib);
	/* U is the parent of Q and O, and never exits */
	U->ps_pptr = initprocess;
	O->ps_pptr = U;
	LIST_INSERT_HEAD(&U->ps_children, O, ps_sibling);
	if (Q != initprocess) {
		Q->ps_pptr = U;
		LIST_INSERT_HEAD(&U->ps_children, Q, ps_sibling);
	}
	tq.p_ucred = Q->ps_ucred;
	tq.p_limit = CBMC_NEW(struct plimit);
	newpr = mkproc(102);
	newpr->ps_refcnt.r_refs = 1;
	newpr->ps_vmspace = CBMC_NEW(struct vmspace);
#if MAIN == 4
	LIST_INSERT_HEAD(&initprocess->ps_children, U, ps_sibling);
#endif
	if (ENV == E_FORKT) {
		Q->ps_flags |= PS_TRACED;
		Q->ps_opptr = U;
	}
	if (NOCLD & 1)
		Q->ps_sigacts->ps_sigflags = SAS_NOCLDWAIT;
	if (NOCLD & 2)
		O->ps_sigacts->ps_sigflags = SAS_NOCLDWAIT;

	/* pr as exit1 leaves it */
	pmain = CBMC_NEW(struct proc);
	pmain->p_p = pr0;
	pmain->p_flag = 0;
	pr0->ps_mainproc = pmain;
	pr0->ps_flags = PS_EXITING;
#if MAIN == 3
	alive(pr0, pmain);
	pr0->ps_flags = 0;
#else
	pr_gone = 1;
#endif
	pr0->ps_pptr = Q;
	/* the last reference: vrele sleeps */
	pr0->ps_textvp = CBMC_NEW(struct vnode);
	pr0->ps_textvp->v_usecount = 1;
	if (nozombie)
		pr0->ps_flags |= PS_NOZOMBIE;
#if MAIN != 3
	else
		LIST_INSERT_HEAD(&zombprocess, pr0, ps_list);
#endif
	if (traced) {
		pr0->ps_flags |= PS_TRACED | PS_ORPHAN;
		pr0->ps_opptr = O;
		LIST_INSERT_HEAD(&O->ps_orphans, pr0, ps_orphan);
	}
	if (SCEN == OWNTRACED) {
		pr0->ps_flags |= PS_TRACED;
		pr0->ps_opptr = Q;
	}
	sib->ps_pptr = Q;
	sib->ps_flags = nondet_int() & (PS_STOPPED | PS_TRAPPED | PS_TRACED |
	    PS_WAITED | PS_CONTINUED);
	if (ENV == E_ATTACH || ENV == E_ATTACHQ)
		sib->ps_flags = 0;
	if (ENV == E_DETACH) {
		sib->ps_flags = PS_TRACED | PS_ORPHAN | PS_STOPPED | PS_WAITED;
		tsib->p_stat = SSTOP;
		sib->ps_opptr = O;
		LIST_INSERT_HEAD(&O->ps_orphans, sib, ps_orphan);
	} else
		sib->ps_opptr = (sib->ps_flags & PS_TRACED) ? Q : NULL;
	if (!PRFIRST)
		LIST_INSERT_HEAD(&Q->ps_children, pr0, ps_sibling);
	if (SCEN != TRACED || (ENV >= E_ATTACH && ENV <= E_DETACH))
		LIST_INSERT_HEAD(&Q->ps_children, sib, ps_sibling);
	if (PRFIRST)
		LIST_INSERT_HEAD(&Q->ps_children, pr0, ps_sibling);

#if MAIN == 0
	run_reaper();
#elif MAIN == 1
	mainproc = Q;
	run_wait(T_WAIT, &tq);
#elif MAIN == 2
	mainproc = O;
	run_wait(T_OPARENT, &to);
#elif MAIN == 3
	run_exit(pmain);
	inv(pr0);
	if (LATEQ) {
		run_exit(&tq);
		inv(pr0);
	}
	/* the exit status is for O, unless O itself has SA_NOCLDWAIT */
	__CPROVER_assert(SCEN != TRACED || o_gone || (NOCLD & 2) ||
	    !(pr0->ps_flags & PS_NOZOMBIE),
	    "the original parent's child becomes a zombie");
	__CPROVER_assert(SCEN == TRACED || NOCLD & 1 ||
	    !(pr0->ps_flags & PS_NOZOMBIE), "the parent's child is a zombie");
	/* Q may have exited before exit1 looked: then init is the parent */
	__CPROVER_assert(SCEN == TRACED || !(NOCLD & 1) || ENV == E_EXITQ ||
	    (pr0->ps_flags & PS_NOZOMBIE), "SA_NOCLDWAIT is obeyed");
#elif MAIN == 4
	mainproc = initprocess;
	run_wait(T_INIT, &ti);
#endif
	__CPROVER_assert(rwowner == T_NONE && kl == T_NONE && mtxs == 0,
	    "locks released");
	PROBED("probe: end");
	__CPROVER_assert(visit <= MAXVISIT,
	    "no more sleeps than positions tried");
	if ((SCEN != TRACED || (ENV >= E_ATTACH && ENV <= E_DETACH)) && !sib_gone)
		inv(sib);
	return (0);
}
