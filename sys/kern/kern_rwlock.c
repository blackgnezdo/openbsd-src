/*	$OpenBSD: kern_rwlock.c,v 1.58 2025/07/21 20:36:41 bluhm Exp $	*/

/*
 * Copyright (c) 2002, 2003 Artur Grabowski <art@openbsd.org>
 * Copyright (c) 2011 Thordur Bjornsson <thib@secnorth.net>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/pool.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <sys/mutex.h>
#include <sys/queue.h>
#include <sys/limits.h>
#include <sys/atomic.h>
#include <sys/tracepoint.h>
#include <sys/witness.h>

#ifdef RWDIAG
#define RW_SLEEP_TMO	10000000000ULL /* 10 seconds */
#else
#define RW_SLEEP_TMO	INFSLP
#endif

/*
 * Other OSes implement more sophisticated mechanism to determine how long the
 * process attempting to acquire the lock should be spinning. We start with
 * the most simple approach: we do RW_SPINS attempts at most before eventually
 * giving up and putting the process to sleep queue.
 */
#define RW_SPINS	1000

#ifdef MULTIPROCESSOR
#define rw_cas(p, e, n)	atomic_cas_ulong(p, e, n)
#define rw_inc(p)	atomic_inc_int(p)
#define rw_dec(p)	atomic_dec_int(p)
#else
static inline unsigned long
rw_cas(volatile unsigned long *p, unsigned long e, unsigned long n)
{
	unsigned long o = *p;

	if (o == e)
		*p = n;

	return (o);
}

static inline void
rw_inc(volatile unsigned int *p)
{
	++(*p);
}

static inline void
rw_dec(volatile unsigned int *p)
{
	(*p)--;
}
#endif

static int	rw_do_enter_read(struct rwlock *, int);
static void	rw_do_exit_read(struct rwlock *, unsigned long);
static int	rw_do_enter_write(struct rwlock *, int);
static int	rw_downgrade(struct rwlock *, int);
static int	rw_upgrade(struct rwlock *, int);

static void	rw_exited(struct rwlock *);

static unsigned long
rw_self(void)
{
	unsigned long self = (unsigned long)curproc;

	CLR(self, RWLOCK_MASK);
	SET(self, RWLOCK_WRLOCK);

	return (self);
}

void
rw_enter_read(struct rwlock *rwl)
{
	rw_do_enter_read(rwl, 0);
}

void
rw_enter_write(struct rwlock *rwl)
{
	rw_do_enter_write(rwl, 0);
}

void
rw_exit_read(struct rwlock *rwl)
{
	/* maybe we're the last one? */
	rw_do_exit_read(rwl, RWLOCK_READ_INCR);
}

static void
rw_do_exit_read(struct rwlock *rwl, unsigned long owner)
{
	unsigned long decr;
	unsigned long nowner;

	WITNESS_UNLOCK(&rwl->rwl_lock_obj, 0);

	for (;;) {
		decr = owner - RWLOCK_READ_INCR;
		nowner = rw_cas(&rwl->rwl_owner, owner, decr);
		if (owner == nowner)
			break;

		if (__predict_false(ISSET(nowner, RWLOCK_WRLOCK))) {
			panic("%s rwlock %p: exit read on write locked lock"
			    " (owner 0x%lx)", rwl->rwl_name, rwl, nowner);
		}
		if (__predict_false(nowner == 0)) {
			panic("%s rwlock %p: exit read on unlocked lock",
			    rwl->rwl_name, rwl);
		}

		owner = nowner;
	}

	/* read lock didn't change anything, so no barrier needed? */

	if (decr == 0) {
		/* last one out */
		rw_exited(rwl);
	}
}

void
rw_exit_write(struct rwlock *rwl)
{
	unsigned long self = rw_self();
	unsigned long owner;

	WITNESS_UNLOCK(&rwl->rwl_lock_obj, LOP_EXCLUSIVE);

	membar_exit_before_atomic();
	owner = rw_cas(&rwl->rwl_owner, self, 0);
	if (__predict_false(owner != self)) {
		panic("%s rwlock %p: exit write when lock not held "
		    "(owner 0x%lx, self 0x%lx)", rwl->rwl_name, rwl,
		    owner, self);
	}

	rw_exited(rwl);
}

static void
_rw_init_flags_witness(struct rwlock *rwl, const char *name, int lo_flags,
    const struct lock_type *type, int trace)
{
	rwl->rwl_owner = 0;
	rwl->rwl_waiters = 0;
	rwl->rwl_readers = 0;
	rwl->rwl_name = name;
	rwl->rwl_traceidx = trace;

#ifdef WITNESS
	rwl->rwl_lock_obj.lo_flags = lo_flags;
	rwl->rwl_lock_obj.lo_name = name;
	rwl->rwl_lock_obj.lo_type = type;
	WITNESS_INIT(&rwl->rwl_lock_obj, type);
#else
	(void)type;
	(void)lo_flags;
#endif
}

void
_rw_init_flags(struct rwlock *rwl, const char *name, int flags,
    const struct lock_type *type, int trace)
{
	_rw_init_flags_witness(rwl, name, RWLOCK_LO_FLAGS(flags), type, trace);
}

int
rw_enter(struct rwlock *rwl, int flags)
{
	int op = flags & RW_OPMASK;
	int error;

	switch (op) {
	case RW_WRITE:
		error = rw_do_enter_write(rwl, flags);
		break;
	case RW_READ:
		error = rw_do_enter_read(rwl, flags);
		break;
	case RW_DOWNGRADE:
		error = rw_downgrade(rwl, flags);
		break;
	case RW_UPGRADE:
		error = rw_upgrade(rwl, flags);
		break;
	default:
		panic("%s rwlock %p: %s unexpected op 0x%x",
		    rwl->rwl_name, rwl, __func__, op);
		/* NOTREACHED */
	}

	return (error);
}

static int
rw_do_enter_write(struct rwlock *rwl, int flags)
{
	unsigned long self = rw_self();
	unsigned long owner;
	int prio;
	int error;

#ifdef WITNESS
	int lop_flags = LOP_NEWORDER | LOP_EXCLUSIVE;
	if (ISSET(flags, RW_DUPOK))
		lop_flags |= LOP_DUPOK;

	if (!ISSET(flags, RW_NOSLEEP))
		WITNESS_CHECKORDER(&rwl->rwl_lock_obj, lop_flags, NULL);
#endif

	owner = rw_cas(&rwl->rwl_owner, 0, self);
	if (owner == 0) {
		/* wow, we won. so easy */
		TRACEINDEX(rwlock, rwl->rwl_traceidx, rwl, 2, 1);
		goto locked;
	}
	if (__predict_false(owner == self)) {
		panic("%s rwlock %p: enter write deadlock",
		    rwl->rwl_name, rwl);
	}

#ifdef MULTIPROCESSOR
	/*
	 * A caller requesting RW_NOSPIN can hold a mutex needed to release
	 * this rwlock. Holding the kernel lock also rules out spinning, so
	 * another thread can acquire it and run.
	 */
	if (!_kernel_lock_held() && !ISSET(flags, RW_NOSPIN)) {
		struct schedstate_percpu *spc = &curcpu()->ci_schedstate;
		int spins;

		/*
		 * It makes sense to try to spin just in case the lock
		 * is acquired by writer.
		 */

		spc->spc_spinning++;
		for (spins = 0; spins < RW_SPINS; spins++) {
			CPU_BUSY_CYCLE();
			owner = atomic_load_long(&rwl->rwl_owner);
			if (owner != 0)
				continue;

			owner = rw_cas(&rwl->rwl_owner, 0, self);
			if (owner == 0) {
				spc->spc_spinning--;
				/* ok, we won now. */
				TRACEINDEX(rwlock, rwl->rwl_traceidx, rwl, 2,
				    2);
				goto locked;
			}
		}
		spc->spc_spinning--;
	}
#endif

	if (ISSET(flags, RW_NOSLEEP)) {
		TRACEINDEX(rwlock, rwl->rwl_traceidx, rwl, 2, 4);
		return (EBUSY);
	}

	prio = PLOCK - 4;
	if (ISSET(flags, RW_INTR))
		prio |= PCATCH;

	rw_inc(&rwl->rwl_waiters);
	membar_producer();
	do {
		sleep_setup(&rwl->rwl_waiters, prio, rwl->rwl_name);
		membar_consumer();
		owner = atomic_load_long(&rwl->rwl_owner);
		error = sleep_finish(RW_SLEEP_TMO, owner != 0);
#ifdef RWDIAG
		if (error == EWOULDBLOCK) {
			printf("%s rwlock %p: %s timeout owner 0x%lx "
			    "(self 0x%lx)", rwl->rwl_name, rwl, __func__,
			    owner, self);
			db_enter();
		}
#endif
		if (ISSET(flags, RW_INTR) && (error != 0)) {
			rw_dec(&rwl->rwl_waiters);
			TRACEINDEX(rwlock, rwl->rwl_traceidx, rwl, 2, 4);
			return (error);
		}

		owner = rw_cas(&rwl->rwl_owner, 0, self);
	} while (owner != 0);
	rw_dec(&rwl->rwl_waiters);
	TRACEINDEX(rwlock, rwl->rwl_traceidx, rwl, 2, 3);

locked:
	membar_enter_after_atomic();
	WITNESS_LOCK(&rwl->rwl_lock_obj, lop_flags);

	return (0);
}

static int
rw_read_incr(struct rwlock *rwl, unsigned long owner)
{
	unsigned long incr;
	unsigned long nowner;

	do {
		incr = owner + RWLOCK_READ_INCR;
		nowner = rw_cas(&rwl->rwl_owner, owner, incr);
		if (nowner == owner)
			return (1);

		owner = nowner;
	} while (!ISSET(owner, RWLOCK_WRLOCK));

	return (0);
}

static int
rw_do_enter_read(struct rwlock *rwl, int flags)
{
	unsigned long owner;
	int error;
	int prio;

#ifdef WITNESS
	int lop_flags = LOP_NEWORDER;
	if (ISSET(flags, RW_DUPOK))
		lop_flags |= LOP_DUPOK;
	if (!ISSET(flags, RW_NOSLEEP))
		WITNESS_CHECKORDER(&rwl->rwl_lock_obj, lop_flags, NULL);
#endif

	owner = rw_cas(&rwl->rwl_owner, 0, RWLOCK_READ_INCR);
	if (owner == 0) {
		/* ermagerd, we won! */
		TRACEINDEX(rwlock, rwl->rwl_traceidx, rwl, 1, 1);
		goto locked;
	}

	if (ISSET(owner, RWLOCK_WRLOCK)) {
		if (__predict_false(owner == rw_self())) {
			panic("%s rwlock %p: enter read deadlock",
			    rwl->rwl_name, rwl);
		}
	} else if (atomic_load_int(&rwl->rwl_waiters) == 0) {
		if (rw_read_incr(rwl, owner)) {
			/* nailed it */
			TRACEINDEX(rwlock, rwl->rwl_traceidx, rwl, 1, 2);
			goto locked;
		}
	}

	if (ISSET(flags, RW_NOSLEEP)) {
		TRACEINDEX(rwlock, rwl->rwl_traceidx, rwl, 1, 4);
		return (EBUSY);
	}

	prio = PLOCK;
	if (ISSET(flags, RW_INTR))
		prio |= PCATCH;

	rw_inc(&rwl->rwl_readers);
	membar_producer();
	do {
		sleep_setup(&rwl->rwl_readers, prio, rwl->rwl_name);
		membar_consumer();
		error = sleep_finish(RW_SLEEP_TMO,
		    atomic_load_int(&rwl->rwl_waiters) > 0 ||
		    ISSET(atomic_load_long(&rwl->rwl_owner), RWLOCK_WRLOCK));
#ifdef RWDIAG
		if (error == EWOULDBLOCK) {
			printf("%s rwlock %p: %s timeout owner 0x%lx\n",
			    rwl->rwl_name, rwl, __func__, owner);
			db_enter();
		}
#endif
		if (ISSET(flags, RW_INTR) && (error != 0)) {
			rw_dec(&rwl->rwl_readers);
			TRACEINDEX(rwlock, rwl->rwl_traceidx, rwl, 1, 4);
			return (error);
		}
	} while (!rw_read_incr(rwl, 0));
	rw_dec(&rwl->rwl_readers);
	TRACEINDEX(rwlock, rwl->rwl_traceidx, rwl, 1, 3);

locked:
	membar_enter_after_atomic();
	WITNESS_LOCK(&rwl->rwl_lock_obj, lop_flags);

	return (0);
}

static int
rw_downgrade(struct rwlock *rwl, int flags)
{
	unsigned long self = rw_self();
	unsigned long owner;

	membar_exit_before_atomic();
	owner = atomic_cas_ulong(&rwl->rwl_owner, self, RWLOCK_READ_INCR);
	if (__predict_false(owner != self)) {
		panic("%s rwlock %p: downgrade when lock not held "
		    "(owner 0x%lx, self 0x%lx)", rwl->rwl_name, rwl,
		    owner, self);
	}

#ifdef WITNESS
	{
		int lop_flags = LOP_NEWORDER;
		if (ISSET(flags, RW_DUPOK))
			lop_flags |= LOP_DUPOK;
		WITNESS_DOWNGRADE(&rwl->rwl_lock_obj, lop_flags);
	}
#endif

	membar_consumer();
	if (atomic_load_int(&rwl->rwl_waiters) == 0 &&
	    atomic_load_int(&rwl->rwl_readers) > 0)
		wakeup(&rwl->rwl_readers);

	return (0);
}

static int
rw_upgrade(struct rwlock *rwl, int flags)
{
	unsigned long self = rw_self();
	unsigned long owner;

	KASSERTMSG(ISSET(flags, RW_NOSLEEP), "RW_UPGRADE without RW_NOSLEEP");

	owner = atomic_cas_ulong(&rwl->rwl_owner, RWLOCK_READ_INCR, self);
	if (owner != RWLOCK_READ_INCR) {
		if (__predict_false(owner == 0)) {
			panic("%s rwlock %p: upgrade on unowned lock",
			    rwl->rwl_name, rwl);
		}
		if (__predict_false(ISSET(owner, RWLOCK_WRLOCK))) {
			panic("%s rwlock %p: upgrade on write locked lock"
			    "(owner 0x%lx, self 0x%lx)", rwl->rwl_name, rwl,
			    owner, self);
		}
		TRACEINDEX(rwlock, rwl->rwl_traceidx, rwl, 3, 4);
		return (EBUSY);
	}
	TRACEINDEX(rwlock, rwl->rwl_traceidx, rwl, 3, 1);

#ifdef WITNESS
	{
		int lop_flags = LOP_NEWORDER;
		if (ISSET(flags, RW_DUPOK))
			lop_flags |= LOP_DUPOK;
		WITNESS_UPGRADE(&rwl->rwl_lock_obj, lop_flags);
	}
#endif

	return (0);
}

void
rw_exit(struct rwlock *rwl)
{
	unsigned long owner;

	owner = atomic_load_long(&rwl->rwl_owner);
	if (__predict_false(owner == 0)) {
		panic("%s rwlock %p: exit on unlocked lock",
		    rwl->rwl_name, rwl);
	}

	if (ISSET(owner, RWLOCK_WRLOCK))
		rw_exit_write(rwl);
	else
		rw_do_exit_read(rwl, owner);
}

static void
rw_exited(struct rwlock *rwl)
{
	membar_consumer();
	if (atomic_load_int(&rwl->rwl_waiters) > 0)
		wakeup_one(&rwl->rwl_waiters);
	else if (atomic_load_int(&rwl->rwl_readers) > 0)
		wakeup(&rwl->rwl_readers);
}

struct rwlock_waiter;
TAILQ_HEAD(rwlock_waitq, rwlock_waiter);

/* The bucket mutex protects each queue and its waiting stack entries. */
struct rwlock_queue {
	LIST_ENTRY(rwlock_queue) rwq_link;
	struct rwlock	*rwq_lock;
	struct rwlock_waitq rwq_readers;
	struct rwlock_waitq rwq_writers;
	int		 rwq_readturn;
};

struct rwlock_waiter {
	TAILQ_ENTRY(rwlock_waiter) rw_link;
	struct proc	*rw_proc;
	u_int		 rw_granted;
	int		 rw_sleeping;
	struct rwlock_queue rw_queue;
};

struct rwlock_bucket {
	struct mutex	rwb_mtx;
	LIST_HEAD(, rwlock_queue) rwb_queues;
};

#define RWQ_NBUCKETS	64
static struct rwlock_bucket rwq_buckets[RWQ_NBUCKETS] = {
	[0 ... RWQ_NBUCKETS - 1] = {
		.rwb_mtx = MUTEX_INITIALIZER(IPL_NONE)
	}
};

/* Limit writer bypasses before the next queued turn. */
#define RWQ_BYPASS_MAX	8

static int	rwq_next(struct rwlock *, struct rwlock_queue *, u_long);

static struct rwlock_bucket *
rwq_bucket(struct rwlock *rwl)
{
	u_long key = (u_long)rwl >> 3;

	return &rwq_buckets[(key ^ (key >> 8)) & (RWQ_NBUCKETS - 1)];
}

static struct rwlock_queue *
rwq_find(struct rwlock_bucket *bucket, struct rwlock *rwl)
{
	struct rwlock_queue *rwq;

	MUTEX_ASSERT_LOCKED(&bucket->rwb_mtx);
	LIST_FOREACH(rwq, &bucket->rwb_queues, rwq_link) {
		if (rwq->rwq_lock == rwl)
			return rwq;
	}
	return NULL;
}

/* A returning waiter must first move any queue still using its stack. */
static void
rwq_rehome(struct rwlock_bucket *bucket, struct rwlock *rwl,
    struct rwlock_waiter *waiter)
{
	struct rwlock_queue *rwq, *next;
	struct rwlock_waiter *first;

	rwq = rwq_find(bucket, rwl);
	if (rwq != &waiter->rw_queue)
		return;
	first = TAILQ_FIRST(&rwq->rwq_readers);
	if (first == NULL)
		first = TAILQ_FIRST(&rwq->rwq_writers);
	KASSERT(first != NULL && first != waiter);
	next = &first->rw_queue;
	next->rwq_lock = rwl;
	next->rwq_readturn = rwq->rwq_readturn;
	TAILQ_INIT(&next->rwq_readers);
	TAILQ_INIT(&next->rwq_writers);
	TAILQ_CONCAT(&next->rwq_readers, &rwq->rwq_readers, rw_link);
	TAILQ_CONCAT(&next->rwq_writers, &rwq->rwq_writers, rw_link);
	LIST_INSERT_AFTER(rwq, next, rwq_link);
	LIST_REMOVE(rwq, rwq_link);
}

static int
rwq_try(struct rwlock *rwl, int op)
{
	struct rwlock_bucket *bucket;
	struct rwlock_queue *rwq;
	u_long self = rw_self();
	u_long state, actual;

	state = rw_cas(&rwl->rwl_owner, 0,
	    op == RW_READ ? RWLOCK_READ_INCR : self);
	if (state == 0)
		return 0;
	if (__predict_false((state & ~RWLOCK_QUEUED) == self))
		panic("%s rwlock %p: recursive entry", rwl->rwl_name, rwl);

	if (op == RW_WRITE) {
		if (state != RWLOCK_QUEUED)
			return EBUSY;
		bucket = rwq_bucket(rwl);
		mtx_enter(&bucket->rwb_mtx);
		if (READ_ONCE(rwl->rwl_owner) == RWLOCK_QUEUED) {
			rwq = rwq_find(bucket, rwl);
			KASSERT(rwq != NULL);
			/* The last reader may not have chosen a waiter yet. */
			(void)rwq_next(rwl, rwq, 0);
			if (READ_ONCE(rwl->rwl_owner) ==
			    RWLOCK_QUEUED &&
			    rwl->rwl_bypasses < RWQ_BYPASS_MAX) {
				rwl->rwl_bypasses++;
				WRITE_ONCE(rwl->rwl_owner,
				    self | RWLOCK_QUEUED);
				mtx_leave(&bucket->rwb_mtx);
				return 0;
			}
		}
		mtx_leave(&bucket->rwb_mtx);
		return EBUSY;
	}

	for (;;) {
		if (state & (RWLOCK_WRLOCK | RWLOCK_QUEUED))
			return EBUSY;
		actual = rw_cas(&rwl->rwl_owner, state,
		    state + RWLOCK_READ_INCR);
		if (actual == state)
			return 0;
		state = actual;
	}
}

/*
 * An interruptible sleep can stop before clearing P_INSCHED, even after
 * a wakeup. Unsleep such a thread without assigning the lock. It retries
 * after sleep_finish() returns. The bucket mutex keeps its stack entry alive.
 */
static int
rwq_runnable(struct rwlock_waiter *waiter)
{
	struct proc *p = waiter->rw_proc;

	SCHED_ASSERT_LOCKED();

	if (waiter->rw_sleeping &&
	    (p->p_stat == SSTOP || (p->p_flag & P_INSCHED))) {
		(void)wakeup_proc(p);
		return 0;
	}
	return 1;
}

static void
rwq_ready(struct rwlock_waiter *waiter)
{
	SCHED_ASSERT_LOCKED();

	WRITE_ONCE(waiter->rw_granted, 1);
	if (waiter->rw_sleeping)
		(void)wakeup_proc(waiter->rw_proc);
}

static u_long
rwq_select_readers(struct rwlock_queue *rwq, struct rwlock_waitq *selected,
    struct rwlock_waiter **blocked)
{
	struct rwlock_waiter *waiter, *next;
	u_long count = 0;

	TAILQ_FOREACH_SAFE(waiter, &rwq->rwq_readers, rw_link, next) {
		if (!rwq_runnable(waiter)) {
			if (waiter->rw_proc->p_stat != SSTOP) {
				*blocked = waiter;
				break;
			}
			continue;
		}
		KASSERT(count <= ULONG_MAX - RWLOCK_READ_INCR);
		count += RWLOCK_READ_INCR;
		TAILQ_REMOVE(&rwq->rwq_readers, waiter, rw_link);
		TAILQ_INSERT_TAIL(selected, waiter, rw_link);
	}
	return count;
}

static void
rwq_restore_readers(struct rwlock_queue *rwq, struct rwlock_waitq *selected)
{
	TAILQ_CONCAT(selected, &rwq->rwq_readers, rw_link);
	TAILQ_CONCAT(&rwq->rwq_readers, selected, rw_link);
}

static struct rwlock_waiter *
rwq_select_writer(struct rwlock_queue *rwq, int awake)
{
	struct rwlock_waiter *waiter;

	TAILQ_FOREACH(waiter, &rwq->rwq_writers, rw_link) {
		if (awake && waiter->rw_sleeping)
			continue;
		if (rwq_runnable(waiter))
			return waiter;
		if (waiter->rw_proc->p_stat != SSTOP)
			return waiter;
	}
	return NULL;
}

static int
rwq_sleepers(struct rwlock_waitq *selected, struct rwlock_waiter *writer)
{
	struct rwlock_waiter *waiter;

	if (writer != NULL)
		return writer->rw_sleeping;
	if (TAILQ_EMPTY(selected))
		return 0;
	TAILQ_FOREACH(waiter, selected, rw_link) {
		if (!waiter->rw_sleeping)
			return 0;
	}
	return 1;
}

/*
 * Writers and reader batches take turns. Do not skip a waiter entering
 * sleep, since repeated wakeups could otherwise keep it from the lock.
 * Keep the same turn while writers pass sleeping waiters. Once the limit
 * is reached, assign the lock before waking them, unless P_INSCHED is set.
 * A nonzero return asks an entrant to retry until that transition ends.
 */
static int
rwq_next(struct rwlock *rwl, struct rwlock_queue *rwq, u_long retained)
{
	struct rwlock_waitq selected;
	struct rwlock_waiter *waiter, *writer = NULL, *blocked = NULL, *end;
	u_long state = retained;
	int bypass = 0, pending;

	MUTEX_ASSERT_LOCKED(&rwq_bucket(rwl)->rwb_mtx);

	if (TAILQ_EMPTY(&rwq->rwq_readers) &&
	    TAILQ_EMPTY(&rwq->rwq_writers)) {
		rwl->rwl_bypasses = 0;
		LIST_REMOVE(rwq, rwq_link);
		WRITE_ONCE(rwl->rwl_owner, retained);
		return 0;
	}

	TAILQ_INIT(&selected);
	SCHED_LOCK();
	if (retained != 0 || rwq->rwq_readturn) {
		state += rwq_select_readers(rwq, &selected, &blocked);
		if (state == 0 && blocked == NULL)
			writer = rwq_select_writer(rwq, 0);
	} else {
		writer = rwq_select_writer(rwq, 0);
		if (writer == NULL)
			state += rwq_select_readers(rwq, &selected, &blocked);
	}

	pending = writer != NULL ? !rwq_runnable(writer) :
	    state == 0 && blocked != NULL;
	if (retained == 0 && (pending ||
	    (rwl->rwl_bypasses < RWQ_BYPASS_MAX &&
	    rwq_sleepers(&selected, writer)))) {
		waiter = rwl->rwl_bypasses < RWQ_BYPASS_MAX ?
		    rwq_select_writer(rwq, 1) : NULL;
		if (waiter == NULL) {
			waiter = TAILQ_FIRST(&selected);
			end = TAILQ_FIRST(&rwq->rwq_readers);
			rwq_restore_readers(rwq, &selected);
			WRITE_ONCE(rwl->rwl_owner, RWLOCK_QUEUED);
			membar_producer();
			if (pending) {
				/* A pending thread can stop. */
				TAILQ_FOREACH(waiter, &rwq->rwq_readers,
				    rw_link)
					(void)wakeup_proc(waiter->rw_proc);
				TAILQ_FOREACH(waiter, &rwq->rwq_writers,
				    rw_link)
					(void)wakeup_proc(waiter->rw_proc);
			} else if (writer != NULL)
				(void)wakeup_proc(writer->rw_proc);
			else if (waiter != NULL) {
				for (; waiter != end;
				    waiter = TAILQ_NEXT(waiter, rw_link))
					(void)wakeup_proc(waiter->rw_proc);
			}
			SCHED_UNLOCK();
			return pending;
		}

		rwq_restore_readers(rwq, &selected);
		writer = waiter;
		rwl->rwl_bypasses++;
		bypass = 1;
	}

	if (writer != NULL) {
		TAILQ_REMOVE(&rwq->rwq_writers, writer, rw_link);
		state = ((u_long)writer->rw_proc & ~RWLOCK_MASK) |
		    RWLOCK_WRLOCK;
		if (!bypass) {
			rwq->rwq_readturn = 1;
			rwl->rwl_bypasses = 0;
		}
	} else if (!TAILQ_EMPTY(&selected)) {
		rwq->rwq_readturn = 0;
		/* A bypass followed by downgrade must not restart the limit. */
		if (retained == 0)
			rwl->rwl_bypasses = 0;
	}

	if (!TAILQ_EMPTY(&rwq->rwq_readers) ||
	    !TAILQ_EMPTY(&rwq->rwq_writers))
		state |= RWLOCK_QUEUED;
	else
		LIST_REMOVE(rwq, rwq_link);
	WRITE_ONCE(rwl->rwl_owner, state);
	membar_producer();

	if (writer != NULL)
		rwq_ready(writer);
	while ((waiter = TAILQ_FIRST(&selected)) != NULL) {
		TAILQ_REMOVE(&selected, waiter, rw_link);
		rwq_ready(waiter);
	}
	SCHED_UNLOCK();
	return 0;
}

static int
rwq_downgrade(struct rwlock *rwl, int flags)
{
	struct rwlock_bucket *bucket;
	struct rwlock_queue *rwq;
	u_long self = rw_self();
	u_long state;

	membar_exit_before_atomic();
	state = rw_cas(&rwl->rwl_owner, self, RWLOCK_READ_INCR);
	if (state != self) {
		KASSERT((state & ~RWLOCK_QUEUED) == self);
		bucket = rwq_bucket(rwl);
		mtx_enter(&bucket->rwb_mtx);
		rwq = rwq_find(bucket, rwl);
		if (rwq == NULL)
			WRITE_ONCE(rwl->rwl_owner, RWLOCK_READ_INCR);
		else
			(void)rwq_next(rwl, rwq, RWLOCK_READ_INCR);
		mtx_leave(&bucket->rwb_mtx);
	}
#ifdef WITNESS
	{
		int lop_flags = LOP_NEWORDER;
		if (ISSET(flags, RW_DUPOK))
			lop_flags |= LOP_DUPOK;
		WITNESS_DOWNGRADE(&rwl->rwl_lock_obj, lop_flags);
	}
#endif
	return 0;
}

/* Queue pointers are looked up again after every sleep or mutex release. */
static int
rwq_wait(struct rwlock *rwl, int flags)
{
	struct rwlock_bucket *bucket = rwq_bucket(rwl);
	struct rwlock_queue *rwq;
	struct rwlock_waiter waiter;
	struct rwlock_waitq *waitq;
	u_long state, actual;
	int op = flags & RW_OPMASK;
	int error, prio, retry;

	memset(&waiter, 0, sizeof(waiter));
	waiter.rw_proc = curproc;
	mtx_enter(&bucket->rwb_mtx);
	rwq = rwq_find(bucket, rwl);
	if (rwq == NULL) {
		rwq = &waiter.rw_queue;
		rwq->rwq_lock = rwl;
		TAILQ_INIT(&rwq->rwq_readers);
		TAILQ_INIT(&rwq->rwq_writers);
		LIST_INSERT_HEAD(&bucket->rwb_queues, rwq, rwq_link);
	}
	waitq = op == RW_READ ? &rwq->rwq_readers : &rwq->rwq_writers;
	TAILQ_INSERT_TAIL(waitq, &waiter, rw_link);
	state = READ_ONCE(rwl->rwl_owner);
	while (!(state & RWLOCK_QUEUED)) {
		actual = rw_cas(&rwl->rwl_owner, state,
		    state | RWLOCK_QUEUED);
		if (actual == state) {
			rwq->rwq_readturn = (state & RWLOCK_WRLOCK) != 0;
			break;
		}
		state = actual;
	}
	if ((state & ~RWLOCK_QUEUED) == 0)
		(void)rwq_next(rwl, rwq, 0);
	mtx_leave(&bucket->rwb_mtx);

#ifdef MULTIPROCESSOR
	/* Never delay a thread that needs the kernel lock to release this lock. */
	if (!_kernel_lock_held() && !ISSET(flags, RW_NOSPIN)) {
		struct schedstate_percpu *spc = &curcpu()->ci_schedstate;
		int spins;

		spc->spc_spinning++;
		for (spins = 0; spins < RW_SPINS; spins++) {
			if (READ_ONCE(waiter.rw_granted))
				break;
			CPU_BUSY_CYCLE();
		}
		spc->spc_spinning--;
	}
#endif

	prio = PLOCK;
	if (ISSET(flags, RW_INTR))
		prio |= PCATCH;
	mtx_enter(&bucket->rwb_mtx);
	while (!waiter.rw_granted) {
		rwq = rwq_find(bucket, rwl);
		KASSERT(rwq != NULL);
		retry = 0;
		if (READ_ONCE(rwl->rwl_owner) == RWLOCK_QUEUED)
			retry = rwq_next(rwl, rwq, 0);
		if (waiter.rw_granted)
			break;
		waiter.rw_sleeping = 1;
		if (retry && !cold && panicstr == NULL) {
			/* Keep a retrying thread if the pending one stops. */
			sleep_setup(&waiter, prio, rwl->rwl_name);
			mtx_leave(&bucket->rwb_mtx);
			error = sleep_finish(INFSLP, 0);
			if (error == 0 && !READ_ONCE(waiter.rw_granted))
				yield();
			mtx_enter(&bucket->rwb_mtx);
		} else
			error = msleep_nsec(&waiter, &bucket->rwb_mtx, prio,
			    rwl->rwl_name, RW_SLEEP_TMO);
		waiter.rw_sleeping = 0;
#ifdef RWDIAG
		if (error == EWOULDBLOCK) {
			printf("%s rwlock %p: queued entry timeout\n",
			    rwl->rwl_name, rwl);
			db_enter();
		}
#endif
		if (ISSET(flags, RW_INTR) && error != 0 &&
		    !waiter.rw_granted) {
			rwq = rwq_find(bucket, rwl);
			KASSERT(rwq != NULL);
			waitq = op == RW_READ ? &rwq->rwq_readers :
			    &rwq->rwq_writers;
			TAILQ_REMOVE(waitq, &waiter, rw_link);
			if (TAILQ_EMPTY(&rwq->rwq_readers) &&
			    TAILQ_EMPTY(&rwq->rwq_writers)) {
				rwl->rwl_bypasses = 0;
				LIST_REMOVE(rwq, rwq_link);
				state = READ_ONCE(rwl->rwl_owner);
				for (;;) {
					actual = rw_cas(&rwl->rwl_owner, state,
					    state & ~RWLOCK_QUEUED);
					if (actual == state)
						break;
					state = actual;
				}
			} else if (READ_ONCE(rwl->rwl_owner) == RWLOCK_QUEUED)
				(void)rwq_next(rwl, rwq, 0);
			rwq_rehome(bucket, rwl, &waiter);
			mtx_leave(&bucket->rwb_mtx);
			return error;
		}
	}
	rwq_rehome(bucket, rwl, &waiter);
	mtx_leave(&bucket->rwb_mtx);
	return 0;
}

int
rwq_enter(struct rwlock *rwl, int flags)
{
	int op = flags & RW_OPMASK;
	int error;
#ifdef WITNESS
	int lop_flags = LOP_NEWORDER;
#endif

	if (op == RW_DOWNGRADE)
		return rwq_downgrade(rwl, flags);
	KASSERT(op == RW_READ || op == RW_WRITE);
#ifdef WITNESS
	if (op == RW_WRITE)
		lop_flags |= LOP_EXCLUSIVE;
	if (ISSET(flags, RW_DUPOK))
		lop_flags |= LOP_DUPOK;
	if (!ISSET(flags, RW_NOSLEEP))
		WITNESS_CHECKORDER(&rwl->rwl_lock_obj, lop_flags, NULL);
#endif
	if (rwq_try(rwl, op) == 0)
		goto locked;
	if (ISSET(flags, RW_NOSLEEP))
		return EBUSY;
	error = rwq_wait(rwl, flags);
	if (error != 0)
		return error;

locked:
	membar_enter_after_atomic();
	WITNESS_LOCK(&rwl->rwl_lock_obj, lop_flags);
	return 0;
}

void
rwq_exit(struct rwlock *rwl)
{
	struct rwlock_bucket *bucket;
	struct rwlock_queue *rwq;
	u_long self = rw_self();
	u_long state, actual, next;

	state = READ_ONCE(rwl->rwl_owner);
	if (state & RWLOCK_WRLOCK) {
		KASSERT((state & ~RWLOCK_QUEUED) == self);
		WITNESS_UNLOCK(&rwl->rwl_lock_obj, LOP_EXCLUSIVE);
		membar_exit_before_atomic();
		if (rw_cas(&rwl->rwl_owner, self, 0) == self)
			return;
		bucket = rwq_bucket(rwl);
		mtx_enter(&bucket->rwb_mtx);
		rwq = rwq_find(bucket, rwl);
		if (rwq == NULL)
			WRITE_ONCE(rwl->rwl_owner, 0);
		else
			(void)rwq_next(rwl, rwq, 0);
		mtx_leave(&bucket->rwb_mtx);
		return;
	}

	WITNESS_UNLOCK(&rwl->rwl_lock_obj, 0);
	membar_exit_before_atomic();
	for (;;) {
		KASSERT(!(state & RWLOCK_WRLOCK) &&
		    (state & ~RWLOCK_QUEUED) >= RWLOCK_READ_INCR);
		next = state - RWLOCK_READ_INCR;
		actual = rw_cas(&rwl->rwl_owner, state, next);
		if (actual == state)
			break;
		state = actual;
	}
	if (next != RWLOCK_QUEUED)
		return;
	bucket = rwq_bucket(rwl);
	mtx_enter(&bucket->rwb_mtx);
	if (READ_ONCE(rwl->rwl_owner) == RWLOCK_QUEUED) {
		rwq = rwq_find(bucket, rwl);
		KASSERT(rwq != NULL);
		(void)rwq_next(rwl, rwq, 0);
	}
	mtx_leave(&bucket->rwb_mtx);
}

int
rw_status(struct rwlock *rwl)
{
	unsigned long owner;

	owner = atomic_load_long(&rwl->rwl_owner) & ~RWLOCK_QUEUED;
	if (ISSET(owner, RWLOCK_WRLOCK)) {
		if (rw_self() == owner)
			return RW_WRITE;
		else
			return RW_WRITE_OTHER;
	}
	if (owner)
		return RW_READ;
	return (0);
}

#ifdef DIAGNOSTIC
void
rw_assert_wrlock(struct rwlock *rwl)
{
	if (panicstr || db_active)
		return;

#ifdef WITNESS
	witness_assert(&rwl->rwl_lock_obj, LA_XLOCKED);
#else
	if ((atomic_load_long(&rwl->rwl_owner) & ~RWLOCK_QUEUED) !=
	    rw_self()) {
		panic("%s rwlock %p: lock not held by this process",
		    rwl->rwl_name, rwl);
	}
#endif
}

void
rw_assert_rdlock(struct rwlock *rwl)
{
	if (panicstr || db_active)
		return;

#ifdef WITNESS
	witness_assert(&rwl->rwl_lock_obj, LA_SLOCKED);
#else
	if (rw_status(rwl) != RW_READ)
		panic("%s rwlock %p: lock not shared", rwl->rwl_name, rwl);
#endif
}

void
rw_assert_anylock(struct rwlock *rwl)
{
	if (panicstr || db_active)
		return;

#ifdef WITNESS
	witness_assert(&rwl->rwl_lock_obj, LA_LOCKED);
#else
	switch (rw_status(rwl)) {
	case RW_WRITE_OTHER:
		panic("%s rwlock %p: lock held by different process "
		    "(self %lx, owner %lx)", rwl->rwl_name, rwl,
		    rw_self(), rwl->rwl_owner);
	case 0:
		panic("%s rwlock %p: lock not held", rwl->rwl_name, rwl);
	}
#endif
}

void
rw_assert_unlocked(struct rwlock *rwl)
{
	if (panicstr || db_active)
		return;

#ifdef WITNESS
	witness_assert(&rwl->rwl_lock_obj, LA_UNLOCKED);
#else
	if ((atomic_load_long(&rwl->rwl_owner) & ~RWLOCK_QUEUED) ==
	    rw_self())
		panic("%s rwlock %p: lock held", rwl->rwl_name, rwl);
#endif
}
#endif

/* recursive rwlocks; */
void
_rrw_init_flags(struct rrwlock *rrwl, const char *name, int flags,
    const struct lock_type *type)
{
	memset(rrwl, 0, sizeof(struct rrwlock));
	_rw_init_flags_witness(&rrwl->rrwl_lock, name, RRWLOCK_LO_FLAGS(flags),
	    type, 0);
}

int
rrw_enter(struct rrwlock *rrwl, int flags)
{
	int	rv;

	if (atomic_load_long(&rrwl->rrwl_lock.rwl_owner) == rw_self()) {
		if (flags & RW_RECURSEFAIL)
			return (EDEADLK);
		else {
			rrwl->rrwl_wcnt++;
			WITNESS_LOCK(&rrwl->rrwl_lock.rwl_lock_obj,
			    LOP_EXCLUSIVE);
			return (0);
		}
	}

	rv = rw_enter(&rrwl->rrwl_lock, flags);
	if (rv == 0)
		rrwl->rrwl_wcnt = 1;

	return (rv);
}

void
rrw_exit(struct rrwlock *rrwl)
{

	if (atomic_load_long(&rrwl->rrwl_lock.rwl_owner) == rw_self()) {
		KASSERT(rrwl->rrwl_wcnt > 0);
		rrwl->rrwl_wcnt--;
		if (rrwl->rrwl_wcnt != 0) {
			WITNESS_UNLOCK(&rrwl->rrwl_lock.rwl_lock_obj,
			    LOP_EXCLUSIVE);
			return;
		}
	}

	rw_exit(&rrwl->rrwl_lock);
}

int
rrw_status(struct rrwlock *rrwl)
{
	return (rw_status(&rrwl->rrwl_lock));
}

/*-
 * Copyright (c) 2008 The NetBSD Foundation, Inc.
 * All rights reserved.
 *
 * This code is derived from software contributed to The NetBSD Foundation
 * by Andrew Doran.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE NETBSD FOUNDATION, INC. AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 * TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE FOUNDATION OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#define	RWLOCK_OBJ_MAGIC	0x5aa3c85d
struct rwlock_obj {
	struct rwlock	ro_lock;
	u_int		ro_magic;
	u_int		ro_refcnt;
};


struct pool rwlock_obj_pool;

/*
 * rw_obj_init:
 *
 *	Initialize the mutex object store.
 */
void
rw_obj_init(void)
{
	pool_init(&rwlock_obj_pool, sizeof(struct rwlock_obj), 0, IPL_MPFLOOR,
	    PR_WAITOK, "rwobjpl", NULL);
}

/*
 * rw_obj_alloc:
 *
 *	Allocate a single lock object.
 */
void
_rw_obj_alloc_flags(struct rwlock **lock, const char *name, int flags,
    struct lock_type *type)
{
	struct rwlock_obj *mo;

	mo = pool_get(&rwlock_obj_pool, PR_WAITOK);
	mo->ro_magic = RWLOCK_OBJ_MAGIC;
	_rw_init_flags(&mo->ro_lock, name, flags, type, 0);
	mo->ro_refcnt = 1;

	*lock = &mo->ro_lock;
}

/*
 * rw_obj_hold:
 *
 *	Add a single reference to a lock object.  A reference to the object
 *	must already be held, and must be held across this call.
 */

void
rw_obj_hold(struct rwlock *lock)
{
	struct rwlock_obj *mo = (struct rwlock_obj *)lock;

	KASSERTMSG(mo->ro_magic == RWLOCK_OBJ_MAGIC,
	    "%s: lock %p: mo->ro_magic (%#x) != RWLOCK_OBJ_MAGIC (%#x)",
	     __func__, mo, mo->ro_magic, RWLOCK_OBJ_MAGIC);
	KASSERTMSG(mo->ro_refcnt > 0,
	    "%s: lock %p: mo->ro_refcnt (%#x) == 0",
	     __func__, mo, mo->ro_refcnt);

	atomic_inc_int(&mo->ro_refcnt);
}

/*
 * rw_obj_free:
 *
 *	Drop a reference from a lock object.  If the last reference is being
 *	dropped, free the object and return true.  Otherwise, return false.
 */
int
rw_obj_free(struct rwlock *lock)
{
	struct rwlock_obj *mo = (struct rwlock_obj *)lock;

	KASSERTMSG(mo->ro_magic == RWLOCK_OBJ_MAGIC,
	    "%s: lock %p: mo->ro_magic (%#x) != RWLOCK_OBJ_MAGIC (%#x)",
	     __func__, mo, mo->ro_magic, RWLOCK_OBJ_MAGIC);
	KASSERTMSG(mo->ro_refcnt > 0,
	    "%s: lock %p: mo->ro_refcnt (%#x) == 0",
	     __func__, mo, mo->ro_refcnt);

	if (atomic_dec_int_nv(&mo->ro_refcnt) > 0) {
		return false;
	}
#if notyet
	WITNESS_DESTROY(&mo->ro_lock);
#endif
	pool_put(&rwlock_obj_pool, mo);
	return true;
}
