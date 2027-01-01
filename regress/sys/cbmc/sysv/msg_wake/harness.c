/*
 * sysv/msg_wake: the global message limit of SysV message queues.
 * A writer that sys_msgsnd() puts to sleep because num_msgs has
 * reached msginfo.msgtql is not left asleep after num_msgs has gone
 * below the limit, num_msgs never exceeds the limit, and num_msgs
 * counts the messages that exist.
 *
 * The syscalls run under the kernel lock (STD in syscalls.master), so
 * other threads run only where a thread sleeps.  The harness makes one
 * call, the main one, on one of two queues: sys_msgsnd() here,
 * sys_msgrcv() in sysv/msg_wake_rcv, sys_msgctl(IPC_RMID) in
 * sysv/msg_wake_rmid (MAIN_OP; those include this file).  At each of its sleeps
 * (tsleep_nsec, pool_get with PR_WAITOK, copyin, copyout) the
 * environment may take one step (env_step), at most ENV_MAX in all.
 * A step is one of the actions below, and before and after it W, a
 * writer of size 0 on either queue, may go to sleep on the global
 * limit: the loop body of sys_msgsnd() ("notify world that process
 * may wedge here" to the tsleep_nsec), copied, when num_msgs >=
 * msgtql.  The actions:
 *  - none;
 *  - W, once woken, leaves (as on a signal: QRELE);
 *  - another thread's whole sys_msgsnd() or sys_msgrcv() on either
 *    queue, the real functions; their own sleeps return EINTR and do
 *    not step the environment;
 *  - another thread's msgctl(IPC_RMID) on a queue: the lines of
 *    sys_msgctl() up to its tsleep_nsec on que_references, copied;
 *    que_free() (the real one) runs when the last reference goes
 *    (in the wakeup_one that QRELE does), or at once if there is none.
 *
 * Start state: two queues on msg_queues, each with 0 or 1 message of
 * 0..MAXSZ bytes, arbitrary msg_qbytes (as IPC_SET may lower it), and
 * flags; num_msgs is the number of those messages plus `base' messages
 * on queues the harness does not model, at most msgtql; maxmsgs
 * arbitrary.  The main sys_msgsnd() sends MAINSZ (1) bytes; pool_get
 * with PR_NOWAIT and m_get with M_DONTWAIT may fail.  W is absent or
 * asleep; asleep requires what the end-of-call invariant below says
 * (inductive start).
 *
 * Properties, checked when the main call has returned and the
 * environment has finished (W, if woken, leaves; a pending IPC_RMID
 * completes):
 *  1 "num_msgs counts live messages": num_msgs == base + messages
 *    allocated and not freed;
 *  2 "num_msgs within msgtql";
 *  3 "writer asleep on the global limit only while at the limit":
 *    W asleep => num_msgs >= msgtql;
 *  4 "sleeping writer can be woken": W asleep => maxmsgs, MSGQ_WRITERS
 *    on its queue, the queue on msg_queues and not dying (what the
 *    next decrement's que_wakewriters() needs; makes 3 inductive);
 *  5 "msgsnd: EIDRM if the queue was removed": sys_msgsnd() returning
 *    0 means no IPC_RMID of its queue happened during the call (all
 *    environment steps come before its MSGQ_DYING check);
 *  6 "msgctl RMID completes": a pending IPC_RMID has freed its queue;
 *  plus pointer, bounds and --memory-leak-check, and the kernel's
 *  "freeing message queue with active references" panic.
 *
 * Not covered:
 *  - msgtql = 2 (MSGTQL defined before the include; 40 by default),
 *    two queues, at most one message each at the start; messages
 *    already queued and those of other threads have 0 bytes (MAXSZ),
 *    the main msgsnd()'s has 1 (MAINSZ), so one mbuf and no cluster
 *    (message contents and sizes: sysv/msg_nowait, sysv/msg_copy);
 *  - the main thread's first PCATCH sleep may end in a wakeup, later
 *    ones are interrupted (EINTR); sys_msgrcv()'s "goto again" (another
 *    reader delivering) is not taken: environment calls complete
 *    before the main thread runs again, so MSGQ_RCVWAIT is clear
 *    whenever the main thread looks (the unwinding bound 1 on that
 *    loop asserts it);
 *  - at most ENV_MAX environment steps, one writer W; other threads'
 *    calls do not sleep (EINTR) and do not let the environment run;
 *  - W, once woken, only leaves: it does not retry (a retry that
 *    succeeds is an environment sys_msgsnd(); one that sleeps again
 *    is W going to sleep);
 *  - readers asleep in sys_msgrcv() are not modelled (MSGQ_READERS
 *    and MSGQ_RCVWAIT flags are arbitrary at the start only through
 *    MSGQ_READERS; RCVWAIT is clear);
 *  - m_get(M_WAIT) and the data's copyin in msg_copyin() do not step
 *    the environment: msg_copyin() touches no shared state between
 *    these and the copyin of the type, which does (so the other
 *    threads get one step during msg_copyin(), not several);
 *  - TAILQ links of removed elements are not invalidated (see the
 *    _Q_INVALIDATE comment below);
 *  - ipcperm() has no body (any result); sys_msgget, IPC_SET and
 *    IPC_STAT are not called.
 */
#define MSGTQL	2
/*
 * Under DIAGNOSTIC TAILQ_REMOVE sets the removed element's links to
 * (void *)-1.  CBMC's value sets then let every later list write go to
 * integer addresses: 15 million variables for one IPC_RMID.  The links
 * are left alone here; use of a freed element is still reported, use
 * of a removed one that is still allocated is not.
 */
#include <sys/queue.h>
#undef _Q_INVALIDATE
#define _Q_INVALIDATE(a)
#include "sysv_msg.c"
#include "cbmc_harness.h"

/* the main call: 0 sys_msgsnd (this target), 1 sys_msgrcv
   (sysv/msg_wake_rcv), 2 sys_msgctl(IPC_RMID) (sysv/msg_wake_rmid) */
#ifndef MAIN_OP
#define MAIN_OP	0
#endif
/* largest message already queued or of another thread's call */
#define MAXSZ	0
/* largest message of the main msgsnd(): 1, so that m_get() can fail */
#ifndef MAINSZ
#define MAINSZ	1
#endif
#define ENV_MAX	3

static struct que *Q[2];
static struct proc pmain, penv;
static struct process prmain, prenv;
static struct ucred cred;

static int base;		/* messages on queues not modelled */
static int live;		/* messages allocated, not freed */
static int depth;		/* in an environment step */
static int env_steps;
static int main_sleeps;

static int wq;			/* W's queue */
static int w_state;		/* 0 none, 1 asleep, 2 woken, holds ref */
static struct que *pending;	/* IPC_RMID waiting for references */
static int rmid_q[2];		/* IPC_RMID of Q[i] by the environment */

static void env_step(void);

void *
model_pool_get(struct pool *pp, int flags)
{
	__CPROVER_assert(pp == &sysvmsgpl, "pool_get: sysvmsgpl");
	if (flags & PR_WAITOK)
		env_step();
	else if (nondet_bool())
		return (NULL);
	live++;
	return (CBMC_NEW(struct msg));
}

/*
 * The mbuf of the main call's one byte of data, as a typed object.
 * M_DONTWAIT may fail.
 */
struct mbuf *
model_m_get(int how, int type)
{
	struct mbuf *m;

	if (how == M_DONTWAIT && nondet_bool())
		return (NULL);
	m = CBMC_NEW(struct mbuf);
	m->m_type = type;
	m->m_data = m->m_dat;
	return (m);
}

void
model_pool_put(struct pool *pp, void *v)
{
	__CPROVER_assert(pp == &sysvmsgpl, "pool_put: sysvmsgpl");
	live--;
	free(v, M_TEMP, sizeof(struct msg));
}

int
model_copyin(const void *uaddr, void *kaddr, size_t len)
{
	(void)uaddr;
	__CPROVER_assert(__CPROVER_w_ok(kaddr, len),
	    "copyin: kernel buffer writable for len");
	/*
	 * The type's copyin only: msg_copyin() touches no shared state
	 * between that and the data's, and a second step point there
	 * costs another copy of every environment call.
	 */
	_Static_assert(MAINSZ < sizeof(long), "data told by its length");
	if (len == sizeof(long))
		env_step();
	if (nondet_bool())
		return (EFAULT);
	if (len > 0)
		__CPROVER_havoc_slice(kaddr, len);
	return (0);
}

int
model_copyout(const void *kaddr, void *uaddr, size_t len)
{
	(void)uaddr;
	__CPROVER_assert(__CPROVER_r_ok(kaddr, len),
	    "copyout: kernel buffer readable for len");
	env_step();
	return (nondet_bool() ? EFAULT : 0);
}

/* W wakes when its queue is woken. */
void
model_wakeup(const volatile void *chan)
{
	if (w_state == 1 && chan == Q[wq])
		w_state = 2;
}

/*
 * wakeup_one(&que->que_references) from QRELE: the IPC_RMID waiting
 * there goes on with que_free().
 */
void
model_wakeup_n(const volatile void *chan, int n)
{
	struct que *q = pending;

	(void)n;
	/* also called for &que->que_flags: no reader sleeps there */
	if (q != NULL && chan == &q->que_references) {
		pending = NULL;
		que_free(q);
		gone(q);
	}
}

int
model_tsleep(const volatile void *ident, int prio, const char *wmesg,
    uint64_t nsecs)
{
	struct que *q;

	(void)wmesg;
	(void)nsecs;
	if (depth)
		return (EINTR);		/* environment threads give up */

	/* the main thread's IPC_RMID waits for the other references */
	if (!(prio & PCATCH)) {
		if (Q[0] != NULL && ident == &Q[0]->que_references)
			q = Q[0];
		else
			q = Q[1];
		__CPROVER_assert(q != NULL && ident == &q->que_references,
		    "msgctl RMID sleeps on a queue's references");
		env_step();
		/* the only other holder is W; it was woken before the sleep */
		if (w_state == 2 && Q[wq] == q) {
			w_state = 0;
			q->que_references--;
		}
		__CPROVER_assert(q->que_references == 0,
		    "msgctl RMID: other references go away");
		return (0);
	}
	env_step();
	if (++main_sleeps > 1)
		return (EINTR);
	return (nondet_bool() ? 0 : EINTR);
}

/*
 * An identifier for Q[i]: valid, with a stale sequence number, or of
 * an index with no queue.
 */
static int
qid(int i)
{
	struct ipc_perm perm = Q[i]->msqid_ds.msg_perm;

	switch (nondet_uint() % 3) {
	case 0:
		return (IXSEQ_TO_IPCID(Q[i]->que_ix, perm));
	case 1:
		perm.seq = (perm.seq + 1) & 0x7fff;
		return (IXSEQ_TO_IPCID(Q[i]->que_ix, perm));
	default:
		return (IXSEQ_TO_IPCID(2, perm));
	}
}

/* que_free() has freed q (it is called from several places) */
static void
gone(struct que *q)
{
	if (Q[0] == q)
		Q[0] = NULL;
	if (Q[1] == q)
		Q[1] = NULL;
}

static void
env_rmid(int i)
{
	struct que *que = Q[i];

	if (que == NULL || (que->que_flags & MSGQ_DYING) || pending != NULL)
		return;
	rmid_q[i] = 1;
	/* sys_msgctl(), case IPC_RMID, after QREF and ipcperm, copied */
	QREF(que);
	TAILQ_REMOVE(&msg_queues, que, que_next);
	que->que_flags |= MSGQ_DYING;
	if (--que->que_references > 0) {
		wakeup(que);
		pending = que;
		return;
	}
	que_free(que);
	gone(que);
}

/*
 * W goes to sleep on the global limit, if it may: the loop body of
 * sys_msgsnd(), copied.  Cheap, so it may happen before and after the
 * other action of each environment step.
 */
static void
w_sleep(void)
{
	int i = nondet_bool();

	if (nondet_bool() && w_state == 0 && Q[i] != NULL &&
	    !(Q[i]->que_flags & MSGQ_DYING) &&
	    num_msgs >= msginfo.msgtql) {
		wq = i;
		QREF(Q[i]);
		maxmsgs = 1;
		Q[i]->que_flags |= MSGQ_WRITERS;
		w_state = 1;
	}
}

static void
env_step(void)
{
	struct sys_msgsnd_args sa;
	struct sys_msgrcv_args ra;
	register_t rv;
	int i = nondet_bool();

	if (depth || env_steps >= ENV_MAX)
		return;
	env_steps++;
	depth = 1;
	w_sleep();
	switch (nondet_uint() % 4) {
	case 0:
		break;
	case 1:
		/* W, woken, leaves */
		if (w_state == 2) {
			w_state = 0;
			QRELE(Q[wq]);
		}
		break;
	case 2:
		if (Q[i] == NULL)
			break;
		SCARG(&sa, msqid) = qid(i);
		SCARG(&sa, msgp) = (const void *)nondet_ulong();
		SCARG(&sa, msgsz) = nondet_uint() % (MAXSZ + 1);
		SCARG(&sa, msgflg) = nondet_int();
		(void)sys_msgsnd(&penv, &sa, &rv);
		break;
	case 3:
		if (nondet_bool()) {
			env_rmid(i);
			break;
		}
		if (Q[i] == NULL)
			break;
		SCARG(&ra, msqid) = qid(i);
		SCARG(&ra, msgp) = (void *)nondet_ulong();
		SCARG(&ra, msgsz) = nondet_uint() % (MAXSZ + 1);
		SCARG(&ra, msgtyp) = nondet_long();
		SCARG(&ra, msgflg) = nondet_int();
		(void)sys_msgrcv(&penv, &ra, &rv);
		break;
	}
	w_sleep();
	depth = 0;
}

static struct que *
mkque(int ix)
{
	struct que *que = CBMC_NEW(struct que);
	struct msg *msg;

	que->que_ix = ix;
	que->msqid_ds.msg_perm.seq = nondet_ushort() & 0x7fff;
	que->msqid_ds.msg_qbytes = nondet_uint() % (MAINSZ + 2);
	que->que_flags = nondet_bool() ? MSGQ_READERS : 0;
	if (nondet_bool())
		que->que_flags |= MSGQ_WRITERS;
	TAILQ_INIT(&que->que_msgs);
	if (nondet_bool()) {
		msg = CBMC_NEW(struct msg);
		live++;
		num_msgs++;
		msg->msg_type = 1 + (nondet_uint() % 2);
		msg->msg_len = nondet_uint() % (MAXSZ + 1);
		if (msg->msg_len > 0) {
			msg->msg_data = m_get(M_WAIT, MT_DATA);
			msg->msg_data->m_len = msg->msg_len;
		}
		que->msqid_ds.msg_cbytes = msg->msg_len;
		que->msqid_ds.msg_qnum = 1;
		TAILQ_INSERT_TAIL(&que->que_msgs, msg, msg_next);
	}
	TAILQ_INSERT_TAIL(&msg_queues, que, que_next);
	num_ques++;
	return (que);
}

int
main(void)
{
	struct sys_msgsnd_args sa;
	struct sys_msgrcv_args ra;
	struct sys_msgctl_args ca;
	register_t rv = 0;
	int op = MAIN_OP, i = nondet_bool(), error;
	int snd_q = -1;

	sysvmsgpl.pr_size = sizeof(struct msg);
	pmain.p_ucred = penv.p_ucred = &cred;
	pmain.p_p = &prmain;
	penv.p_p = &prenv;

	Q[0] = mkque(0);
	Q[1] = mkque(1);
	base = nondet_uint() % (msginfo.msgtql + 1);
	num_msgs += base;
	__CPROVER_assume(num_msgs <= msginfo.msgtql);
	maxmsgs = nondet_bool();
	if (nondet_bool()) {
		/* W asleep, in a state the invariant below allows */
		wq = nondet_bool();
		QREF(Q[wq]);
		w_state = 1;
		__CPROVER_assume(num_msgs >= msginfo.msgtql);
		maxmsgs = 1;
		Q[wq]->que_flags |= MSGQ_WRITERS;
	}

	switch (op) {
	case 0:
		SCARG(&sa, msqid) = qid(i);
		SCARG(&sa, msgp) = (const void *)nondet_ulong();
		SCARG(&sa, msgsz) = MAINSZ;
		SCARG(&sa, msgflg) = nondet_int();
		if (SCARG(&sa, msqid) == IXSEQ_TO_IPCID(Q[i]->que_ix,
		    Q[i]->msqid_ds.msg_perm))
			snd_q = i;
		error = sys_msgsnd(&pmain, &sa, &rv);
		if (snd_q >= 0 && error == 0)
			__CPROVER_assert(!rmid_q[snd_q],
			    "msgsnd: EIDRM if the queue was removed");
		break;
	case 1:
		SCARG(&ra, msqid) = qid(i);
		SCARG(&ra, msgp) = (void *)nondet_ulong();
		SCARG(&ra, msgsz) = nondet_uint() % (MAXSZ + 1);
		SCARG(&ra, msgtyp) = nondet_long();
		SCARG(&ra, msgflg) = nondet_int();
		error = sys_msgrcv(&pmain, &ra, &rv);
		break;
	default:
		SCARG(&ca, msqid) = qid(i);
		SCARG(&ca, cmd) = IPC_RMID;
		SCARG(&ca, buf) = NULL;
		error = sys_msgctl(&pmain, &ca, &rv);
		if (error == 0)
			gone(Q[i]);
		break;
	}
	(void)error;

	/* the environment finishes: W leaves if woken, RMID completes */
	if (w_state == 2) {
		w_state = 0;
		QRELE(Q[wq]);
	}
	__CPROVER_assert(pending == NULL, "msgctl RMID completes");

	__CPROVER_assert(num_msgs == base + live,
	    "num_msgs counts live messages");
	__CPROVER_assert(num_msgs <= msginfo.msgtql,
	    "num_msgs within msgtql");
	if (w_state == 1) {
		__CPROVER_assert(num_msgs >= msginfo.msgtql,
		    "writer asleep on the global limit only while at the limit");
		__CPROVER_assert(maxmsgs &&
		    (Q[wq]->que_flags & MSGQ_WRITERS) &&
		    !(Q[wq]->que_flags & MSGQ_DYING),
		    "sleeping writer can be woken");
	}

	/* tear down what is left: queues still listed, with references */
	if (w_state == 1)
		Q[wq]->que_references--;
	while (!TAILQ_EMPTY(&msg_queues)) {
		struct que *q = TAILQ_FIRST(&msg_queues);

		TAILQ_REMOVE(&msg_queues, q, que_next);
		que_free(q);
	}
	return (0);
}
