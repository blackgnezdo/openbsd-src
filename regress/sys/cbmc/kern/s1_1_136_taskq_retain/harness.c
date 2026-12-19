/*
 * kern/s1_1_136_taskq_retain: taskq_create_thread() and taskq_thread()
 * against taskq_destroy(), sys/kern/kern_task.c (patch 1.136).
 * kern_task.c is included (struct taskq is private to it).
 *
 * Property: no use after free of the taskq: the queue is not touched
 * (mutex, thread counts, flags) by the creating thread or by a worker
 * after taskq_destroy() can have freed it; the creator stops creating
 * workers once destruction began; and taskq_destroy, which sleeps until
 * tq_running is 0, is always woken (it would not otherwise return).
 *
 * Interleaving: the creator's kthread_create() sleep is the point where
 * the environment acts (arbitrary): a new worker is registered, then
 * taskq_destroy's first part runs (state RUNNING -> DESTROYED; if
 * tq_running > 0 the destroyer sleeps), and the pending workers run the
 * real taskq_thread to completion (they exit at once: with the state
 * DESTROYED taskq_next_work returns 0; a worker started earlier was
 * asleep in "bored" until the destroy woke it).  The destroyer's
 * remainder is quoted from taskq_destroy ("while (tq_running > 0)
 * msleep; mtx_leave; free"): it frees the queue as soon as it was woken
 * by wakeup_one(&tq_running), the mutex is free and tq_running is 0
 * (checked at each wakeup and mutex release), the worst case for the
 * code.  The mutexes are models that count ownership and assert that
 * the queue is not freed.  The creator is the real
 * taskq_create_thread, entered in state TQ_S_CREATED, nthreads 2.
 *
 * Not covered: taskq_destroy before the first taskq_create_thread (the
 * TQ_S_CREATED destroy, unchanged), work items, barriers, more than two
 * threads, WITNESS/KCOV, kthread_create sleeping at a second point.
 */
#include "cbmc_harness.h"
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>

static struct cpu_info g_ci;
static struct proc g_p0;
#undef curcpu
#define curcpu() (&g_ci)
#include "kern_task.c"

static struct taskq *g_tq;
static int g_held, g_freed, g_started, g_blocked, g_woken, g_pend;

static void
maybe_free(void)
{
	/* taskq_destroy resumes: msleep returned, tq_running re-tested */
	if (g_freed || !g_blocked || !g_woken || g_held > 0)
		return;
	g_woken = 0;
	if (g_tq->tq_running == 0) {
		g_blocked = 0;
		g_freed = 1;
		free(g_tq, M_DEVBUF, sizeof(*g_tq));
	}
}

void
model_mtx_enter(struct mutex *mtx)
{
	__CPROVER_assert(!g_freed, "taskq: mutex of a freed queue entered");
	g_held++;
}

void
model_mtx_leave(struct mutex *mtx)
{
	g_held--;
	maybe_free();
}

int
model_msleep(const volatile void *chan, struct mutex *mtx, int pri,
    const char *wmesg, uint64_t nsecs)
{
	/* only "bored" in a worker with the state RUNNING can get here:
	 * workers run only after the destroy began */
	__CPROVER_assert(0, "taskq: unexpected sleep");
	return (0);
}

void
model_wakeup(const volatile void *chan)
{
}

void
model_wakeup_n(const volatile void *chan, int n)
{
	if (!g_freed && chan == &g_tq->tq_running) {
		g_woken = 1;
		maybe_free();
	}
}

void
model_kthread_exit(int ecode)
{
}

static void
destroyer_start(void)
{
	/* taskq_destroy, state RUNNING case */
	g_started = 1;
	g_tq->tq_state = TQ_S_DESTROYED;
	if (g_tq->tq_running > 0)
		g_blocked = 1;
	else {
		g_freed = 1;
		free(g_tq, M_DEVBUF, sizeof(*g_tq));
	}
}

static void
run_workers(void)
{
	while (!g_freed && g_started && g_pend > 0) {
		g_pend--;
		taskq_thread(g_tq);
	}
}

int
model_kthread_create(void (*func)(void *), void *arg, struct proc **np,
    const char *name)
{
	int rv;

	__CPROVER_assert(!g_freed && g_tq->tq_state == TQ_S_RUNNING,
	    "taskq: worker created after destruction began");
	rv = nondet_int() ? ENOMEM : 0;
	if (rv == 0)
		g_pend++;
	if (nondet_int()) {
		if (!g_started)
			destroyer_start();
		run_workers();
	}
	return (rv);
}

int
main(void)
{
	struct taskq *tq = CBMC_NEW(struct taskq);

	g_ci.ci_curproc = &g_p0;
	g_tq = tq;
	tq->tq_state = TQ_S_CREATED;
	tq->tq_nthreads = 2;
	tq->tq_name = "tq";
	tq->tq_flags = nondet_int() ? TASKQ_MPSAFE : 0;
	SLIST_INIT(&tq->tq_threads);
	TAILQ_INIT(&tq->tq_worklist);

	taskq_create_thread(tq);

	if (!g_freed) {
		if (!g_started)
			destroyer_start();
		run_workers();
	}
	if (!g_freed)
		__CPROVER_assert(!g_blocked,
		    "taskq: taskq_destroy would sleep for ever");
	return (0);
}
