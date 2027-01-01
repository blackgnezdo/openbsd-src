/*
 * sysv/msg_nowait: one msgsnd(2), and what IPC_NOWAIT promises about
 * memory allocation.
 *
 * One call of sys_msgsnd() (kern/sysv_msg.c, included) with arbitrary
 * msgflg, msqid and message size 0..2*MCLBYTES+MLEN (none, one mbuf, up
 * to two clusters, a cluster followed by one or two mbufs), on one
 * queue with arbitrary msg_qbytes, msg_cbytes and flags and an
 * arbitrary num_msgs in 0..msgtql.  The kernel limits msg_qbytes to
 * MSGMNB (2048); the harness allows any value, so that the larger
 * sizes get past the check at the top of sys_msgsnd().  The harness
 * only uses the system call, so it builds with any signature of
 * msg_create() and msg_copyin().
 *
 * The call runs under the kernel lock, so other threads run only where
 * it sleeps.  Models:
 *  - pool_get: PR_WAITOK sleeps and succeeds; PR_NOWAIT does not sleep
 *    and returns NULL or an item;
 *  - m_get, m_clget: M_WAIT sleeps and succeeds; M_DONTWAIT does not
 *    sleep and returns NULL or an mbuf.  m_clget(NULL, ...) returns an
 *    M_PKTHDR mbuf with a cluster or NULL with nothing left allocated;
 *    m_clget(m, ...) attaches a cluster to m or returns NULL.  m_free
 *    frees the mbuf and its cluster, m_freem is common/stubs_mbuf.c;
 *  - copyin: sleeps (a page fault), then fails with EFAULT or succeeds;
 *    the message type is arbitrary, the data is not stored;
 *  - tsleep_nsec: sleeps and returns 0, EINTR or ERESTART, 0 at most
 *    twice (the unwinding bound of the loop in sys_msgsnd() checks
 *    this);
 *  - ipcperm: 0 or EACCES.
 * At every sleep another thread may change the number of messages of
 * other queues and this queue's msg_cbytes, and may remove the queue:
 * the statements of sys_msgctl(IPC_RMID) up to its sleep, copied; its
 * que_free() (the real one) runs when the last reference goes.
 *
 * Properties:
 *  1. with IPC_NOWAIT: no tsleep_nsec, no PR_WAITOK pool_get, no M_WAIT
 *     m_get or m_clget (copyin may still fault and sleep);
 *  2. without IPC_NOWAIT: every allocation may sleep, and the result is
 *     never EAGAIN;
 *  3. EAGAIN only with IPC_NOWAIT and only if there was no space or an
 *     allocation failed; after a failed allocation the result is not 0;
 *  4. msg_create() failing because the queue was removed gives EIDRM;
 *     EIDRM only if the queue was removed; result 0 only if it was not;
 *  5. on every error the queue, num_msgs and the numbers of messages,
 *     mbufs and clusters are as before the call;
 *  6. on success the queue holds the message, msg_len == msgsz, the
 *     mbuf lengths and the copyins into them sum to it, each m_len
 *     fits its storage, and every copyin destination is writable for
 *     its length;
 *  plus pointer and bounds checks, --memory-leak-check, the reference
 *  count back at zero and a pending IPC_RMID completed.
 *
 * Not covered:
 *  - messages above 2*MCLBYTES+MLEN bytes (the kernel allows MSGMAX for
 *    the check in sys_msgsnd(), but msg_qbytes stops at 2048);
 *  - more than two successful sleeps in the wait for space;
 *  - other queues: the wakeups of que_wakewriters() and lost wakeups
 *    are the subject of sysv/msg_wake;
 *  - a message already on the queue, msg_qnum other than 0;
 *  - the real allocators and their limits; TAILQ links of the removed
 *    queue are not invalidated.
 */
/* as in sysv/msg_wake: DIAGNOSTIC's link poisoning is very expensive */
#include <sys/queue.h>
#undef _Q_INVALIDATE
#define _Q_INVALIDATE(a)
#include "sysv_msg.c"
#include "cbmc_harness.h"

#define MAXSZ	(2 * MCLBYTES + MLEN)
#define MAXTS	2

static struct que *Q;		/* NULL once freed */
static struct proc pm;
static struct process prm;
static struct ucred cred;
static struct msg *g_msg;	/* the message allocated by the call */

static int nowait;		/* IPC_NOWAIT given */
static int base;		/* messages of other queues */
static msglen_t cbytes;		/* bytes on the queue, not ours */
static int live_msg, live_mbuf, live_cl;
static int alloc_failed;
static int removed;		/* IPC_RMID during the call */
static int removed_in_pool;	/* ... while msgsnd slept in pool_get */
static int pending;		/* IPC_RMID waiting for references */
static int ncopyin, ntsleep;
static size_t copied;		/* data bytes copied in */

/* other threads run */
static void
env_sleep(void)
{
	int others;

	others = nondet_uint() % (msginfo.msgtql + 1);
	num_msgs = others + (num_msgs - base);
	base = others;

	if (removed)
		return;
	cbytes = nondet_ulong();
	Q->msqid_ds.msg_cbytes = cbytes;

	if (!nondet_bool())
		return;
	/* sys_msgctl(), case IPC_RMID, after ipcperm, copied */
	removed = 1;
	QREF(Q);
	TAILQ_REMOVE(&msg_queues, Q, que_next);
	Q->que_flags |= MSGQ_DYING;
	__CPROVER_assert(Q->que_references > 1,
	    "msgsnd holds a reference while it sleeps");
	if (--Q->que_references > 0) {
		wakeup(Q);
		pending = 1;
	}
}

void *
model_pool_get(struct pool *pp, int flags)
{
	int was = removed;

	__CPROVER_assert(pp == &sysvmsgpl, "pool_get: sysvmsgpl");
	__CPROVER_assert(!(flags & PR_WAITOK) != !(flags & PR_NOWAIT),
	    "pool_get: one of PR_WAITOK and PR_NOWAIT");
	__CPROVER_assert(flags & PR_ZERO, "pool_get: PR_ZERO");
	if (nowait)
		__CPROVER_assert(!(flags & PR_WAITOK),
		    "IPC_NOWAIT: pool_get does not sleep");
	else
		__CPROVER_assert(flags & PR_WAITOK,
		    "without IPC_NOWAIT: pool_get may sleep");
	if (flags & PR_WAITOK) {
		env_sleep();
		if (removed && !was)
			removed_in_pool = 1;
	} else if (nondet_bool()) {
		alloc_failed = 1;
		return (NULL);
	}
	live_msg++;
	g_msg = CBMC_NEW(struct msg);
	return (g_msg);
}

void
model_pool_put(struct pool *pp, void *v)
{
	__CPROVER_assert(pp == &sysvmsgpl, "pool_put: sysvmsgpl");
	live_msg--;
	free(v, M_TEMP, sizeof(struct msg));
}

static struct mbuf *
mbuf_new(int type)
{
	struct mbuf *m = CBMC_NEW(struct mbuf);

	m->m_type = type;
	m->m_data = m->m_dat;
	m->m_len = nondet_uint();	/* m_get() leaves it unset */
	live_mbuf++;
	return (m);
}

struct mbuf *
model_m_free(struct mbuf *m)
{
	struct mbuf *n;

	if (m == NULL)
		return (NULL);
	n = m->m_next;
	if (m->m_flags & M_EXT) {
		free(m->m_ext.ext_buf, M_TEMP, MCLBYTES);
		live_cl--;
	}
	free(m, M_TEMP, sizeof(*m));
	live_mbuf--;
	return (n);
}

struct mbuf *
model_m_get(int how, int type)
{
	__CPROVER_assert(how == M_WAIT || how == M_DONTWAIT, "m_get: how");
	if (nowait)
		__CPROVER_assert(how != M_WAIT,
		    "IPC_NOWAIT: m_get does not sleep");
	else
		__CPROVER_assert(how == M_WAIT,
		    "without IPC_NOWAIT: m_get may sleep");
	if (how == M_WAIT)
		env_sleep();
	else if (nondet_bool()) {
		alloc_failed = 1;
		return (NULL);
	}
	return (mbuf_new(type));
}

struct mbuf *
model_m_clget(struct mbuf *m, int how, u_int pktlen)
{
	struct mbuf *m0 = NULL;
	char *buf;

	__CPROVER_assert(how == M_WAIT || how == M_DONTWAIT, "m_clget: how");
	__CPROVER_assert(pktlen == MCLBYTES, "m_clget: MCLBYTES");
	if (nowait)
		__CPROVER_assert(how != M_WAIT,
		    "IPC_NOWAIT: m_clget does not sleep");
	else
		__CPROVER_assert(how == M_WAIT,
		    "without IPC_NOWAIT: m_clget may sleep");
	if (how == M_WAIT)
		env_sleep();
	else if (nondet_bool()) {
		/* no mbuf, or no cluster and the new mbuf freed again */
		alloc_failed = 1;
		return (NULL);
	}
	if (m == NULL) {
		m0 = mbuf_new(MT_DATA);
		m0->m_flags |= M_PKTHDR;
		m = m0;
	}
	buf = CBMC_NEW_ARRAY(char, MCLBYTES);
	live_cl++;
	m->m_data = buf;
	m->m_ext.ext_buf = buf;
	m->m_ext.ext_size = MCLBYTES;
	m->m_flags |= M_EXT;
	return (m);
}

int
model_copyin(const void *uaddr, void *kaddr, size_t len)
{
	(void)uaddr;
	__CPROVER_assert(__CPROVER_w_ok(kaddr, len),
	    "copyin: kernel buffer writable for len");
	env_sleep();
	if (nondet_bool())
		return (EFAULT);
	if (ncopyin++ == 0) {
		__CPROVER_assert(len == sizeof(long),
		    "copyin: the type comes first");
		*(long *)kaddr = nondet_long();
	} else
		copied += len;
	return (0);
}

int
model_tsleep(const volatile void *ident, int prio, const char *wmesg,
    uint64_t nsecs)
{
	(void)prio;
	(void)wmesg;
	(void)nsecs;
	__CPROVER_assert(!nowait, "IPC_NOWAIT: no tsleep_nsec");
	__CPROVER_assert(ident == Q, "msgsnd sleeps on the queue");
	env_sleep();
	if (ntsleep < MAXTS && nondet_bool()) {
		ntsleep++;
		return (0);
	}
	return (nondet_bool() ? EINTR : ERESTART);
}

void
model_wakeup(const volatile void *chan)
{
	(void)chan;
}

/* wakeup_one(&que->que_references) from QRELE: IPC_RMID goes on */
void
model_wakeup_n(const volatile void *chan, int n)
{
	(void)n;
	if (pending && chan == &Q->que_references) {
		pending = 0;
		que_free(Q);
		Q = NULL;
	}
}

int
model_ipcperm(struct ucred *c, struct ipc_perm *perm, int mode)
{
	(void)c;
	(void)perm;
	(void)mode;
	return (nondet_bool() ? EACCES : 0);
}

int
main(void)
{
	struct sys_msgsnd_args sa;
	struct msg *msg;
	struct mbuf *m;
	register_t rv = 0;
	size_t msgsz, sum;
	int error, nospace, msgflg;

	sysvmsgpl.pr_size = sizeof(struct msg);
	pm.p_ucred = &cred;
	pm.p_p = &prm;

	Q = CBMC_NEW(struct que);
	Q->que_ix = 0;
	Q->msqid_ds.msg_perm.seq = nondet_ushort() & 0x7fff;
	Q->msqid_ds.msg_qbytes = nondet_ulong();
	cbytes = nondet_ulong();
	Q->msqid_ds.msg_cbytes = cbytes;
	Q->que_flags = (nondet_bool() ? MSGQ_READERS : 0) |
	    (nondet_bool() ? MSGQ_WRITERS : 0);
	TAILQ_INIT(&Q->que_msgs);
	TAILQ_INSERT_TAIL(&msg_queues, Q, que_next);
	num_ques = 1;
	base = nondet_uint() % (msginfo.msgtql + 1);
	num_msgs = base;
	maxmsgs = nondet_bool();

	msgsz = nondet_size_t();
	if (msgsz > MAXSZ)
		msgsz = MAXSZ;
	msgflg = nondet_int();
	nowait = (msgflg & IPC_NOWAIT) != 0;
	nospace = (Q->msqid_ds.msg_qbytes > cbytes ?
	    Q->msqid_ds.msg_qbytes - cbytes : 0) < msgsz ||
	    num_msgs >= msginfo.msgtql;

	SCARG(&sa, msqid) = nondet_int();
	SCARG(&sa, msgp) = (const void *)nondet_ulong();
	SCARG(&sa, msgsz) = msgsz;
	SCARG(&sa, msgflg) = msgflg;
	error = sys_msgsnd(&pm, &sa, &rv);

#ifdef PROBE
	/* not properties: each failure shows that the case can happen */
	__CPROVER_assert(!(error == EAGAIN && removed),
	    "probe: EAGAIN for a removed queue");
	__CPROVER_assert(!(error == EFAULT && removed),
	    "probe: EFAULT for a removed queue");
#endif

	__CPROVER_assert(pending == 0, "msgctl RMID completes");
	__CPROVER_assert(Q == NULL || Q->que_references == 0,
	    "msgsnd drops its reference");
	if (!nowait)
		__CPROVER_assert(error != EAGAIN,
		    "without IPC_NOWAIT: never EAGAIN");
	if (error == EAGAIN)
		__CPROVER_assert(nowait && (nospace || alloc_failed),
		    "EAGAIN only for no space or a failed allocation");
	if (alloc_failed)
		__CPROVER_assert(error != 0,
		    "a failed allocation is an error");
	if (removed_in_pool)
		__CPROVER_assert(error == EIDRM,
		    "queue removed in msg_create: EIDRM");
	if (error == EIDRM)
		__CPROVER_assert(removed, "EIDRM only for a removed queue");

	if (error != 0) {
		__CPROVER_assert(num_msgs == base,
		    "error: num_msgs as before");
		__CPROVER_assert(live_msg == 0, "error: no message left");
		__CPROVER_assert(live_mbuf == 0 && live_cl == 0,
		    "error: no mbuf left");
		if (!removed)
			__CPROVER_assert(Q->msqid_ds.msg_qnum == 0 &&
			    Q->msqid_ds.msg_cbytes == cbytes &&
			    TAILQ_EMPTY(&Q->que_msgs),
			    "error: queue as before");
	} else {
		__CPROVER_assert(!removed,
		    "result 0: the queue was not removed");
		msg = TAILQ_FIRST(&Q->que_msgs);
		__CPROVER_assert(msg != NULL && msg == g_msg &&
		    TAILQ_NEXT(msg, msg_next) == NULL &&
		    Q->msqid_ds.msg_qnum == 1 &&
		    Q->msqid_ds.msg_cbytes == cbytes + msgsz &&
		    num_msgs == base + 1 && live_msg == 1,
		    "success: the queue holds the message");
		__CPROVER_assert(msg->msg_len == msgsz,
		    "success: msg_len == msgsz");
		sum = 0;
		for (m = msg->msg_data; m != NULL; m = m->m_next) {
			__CPROVER_assert(m->m_len <= ((m->m_flags & M_EXT) ?
			    m->m_ext.ext_size :
			    (m->m_flags & M_PKTHDR) ? MHLEN : MLEN),
			    "success: m_len fits the storage");
			sum += m->m_len;
		}
		__CPROVER_assert(sum == msgsz && copied == msgsz,
		    "success: mbuf lengths and copyins sum to msgsz");
	}

	/*
	 * A queued message is released by que_free() (IPC_RMID) or by
	 * msgrcv.
	 */
	if (Q != NULL) {
		TAILQ_REMOVE(&msg_queues, Q, que_next);
		que_free(Q);
	}
	return (0);
}
