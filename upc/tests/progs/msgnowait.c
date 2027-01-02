/*
 * msgsnd(2) with IPC_NOWAIT: must not sleep for memory.
 *
 * usage: msgnowait basic | starve | race <seconds>
 *
 * basic   send and receive every size around the mbuf and cluster limits,
 *         with and without IPC_NOWAIT, and compare the data; a full queue
 *         and a full system give EAGAIN with IPC_NOWAIT.
 * starve  (root) lowers kern.maxclusters to 1 and has children fill sockets
 *         until no mbuf is left.  Then, for each size, IPC_NOWAIT sends must
 *         reach EAGAIN and none may sleep; a send without IPC_NOWAIT must
 *         sleep and succeed when kern.maxclusters is back.
 * race    senders with and without IPC_NOWAIT, receivers and IPC_RMID on
 *         four queues; the data is compared, no send may sleep for 10 s
 *         while the receivers run, and all calls end when the queues go.
 *
 * starve and race also count how many empty messages the system takes before
 * and after: fewer after means that the kernel's message count leaked.
 *
 * exit: 0 good, 1 kernel bug, 2 the test could not be done
 */
#include <sys/types.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/msg.h>
#include <sys/socket.h>
#include <sys/wait.h>
#ifdef __OpenBSD__
#include <sys/sysctl.h>
#endif

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAXMSG	2048
#define NQ	4
#define NSEND	8
#define NRECV	4
#define NDRAIN	8
#define NCNT	60

struct m {
	long	type;
	unsigned char d[MAXMSG];
};

struct shared {
	volatile int	stop;
	volatile int	bug;
	volatile int	qid[NQ];
	volatile time_t	since[NSEND];	/* start of the msgsnd in progress */
	volatile int	sflags[NSEND];
	volatile long	sent, got, again, gone, removed;
	volatile long	beat[NDRAIN];
	volatile int	res;		/* starve: errno, 0 sent, -1 running */
	volatile int	n;		/* starve: sends that succeeded */
} *sh;

static time_t
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (ts.tv_sec);
}

static void
bug(const char *what, long a, long b)
{
	printf("INFO BUG %s (%ld, %ld)\n", what, a, b);
	fflush(stdout);
	sh->bug = 1;
}

/* the contents follow from the length and the type */
static void
fill(struct m *m, size_t len, long type)
{
	size_t i;

	m->type = type;
	for (i = 0; i < len; i++)
		m->d[i] = (unsigned char)(i * 7 + i / 251 + type + len);
}

static int
same(const struct m *m, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		if (m->d[i] != (unsigned char)(i * 7 + i / 251 + m->type + len))
			return (0);
	return (1);
}

static int
newq(void)
{
	return (msgget(IPC_PRIVATE, IPC_CREAT | 0600));
}

/* how many empty messages fit in the system (at most NCNT * NQ) */
static int
capacity(void)
{
	int q[NQ], i, n = 0, tries = 0;
	long t = 1;

	for (i = 0; i < NQ; i++)
		if ((q[i] = newq()) == -1)
			err(2, "msgget");
	while (n < NCNT * NQ) {
		if (msgsnd(q[n % NQ], &t, 0, IPC_NOWAIT) == -1) {
			if (errno != EAGAIN)
				err(2, "capacity: msgsnd");
			/* the fault injection kernel refuses some sends */
			if (++tries == 200)
				break;
			continue;
		}
		tries = 0;
		n++;
	}
	for (i = 0; i < NQ; i++)
		msgctl(q[i], IPC_RMID, NULL);
	return (n);
}

static int
basic(void)
{
	static struct m a, b;
	size_t len;
	ssize_t n;
	int q, fl, i, tries;

	if ((q = newq()) == -1)
		err(2, "msgget");
	for (len = 0; len <= MAXMSG; len++) {
		for (fl = 0; fl <= IPC_NOWAIT; fl += IPC_NOWAIT) {
			fill(&a, len, 1 + len % 5);
			for (tries = 0; msgsnd(q, &a, len, fl) == -1; tries++) {
				if (fl && errno == EAGAIN && tries < 1000)
					continue;	/* fault injection */
				bug("basic: msgsnd", len, errno);
				break;
			}
			if (tries == 1000)
				continue;
			memset(&b, 0, sizeof(b));
			n = msgrcv(q, &b, sizeof(b.d), 0, IPC_NOWAIT);
			if (n != (ssize_t)len || b.type != a.type ||
			    !same(&b, len))
				bug("basic: wrong data", len, n);
		}
	}
	/* bad type and bad address: an error, and nothing left behind */
	a.type = 0;
	if (msgsnd(q, &a, 10, IPC_NOWAIT) != -1 ||
	    (errno != EINVAL && errno != EAGAIN))
		bug("basic: type 0", errno, 0);
	if (msgsnd(q, (void *)8, 10, IPC_NOWAIT) != -1 ||
	    (errno != EFAULT && errno != EAGAIN))
		bug("basic: bad address", errno, 0);
	/* a full queue */
	fill(&a, 1000, 1);
	for (i = 0; i < 1000; i++)
		if (msgsnd(q, &a, 1000, IPC_NOWAIT) == -1)
			break;
	if (i == 1000 || errno != EAGAIN)
		bug("basic: full queue", i, errno);
	msgctl(q, IPC_RMID, NULL);
	if (msgsnd(q, &a, 10, IPC_NOWAIT) != -1 || errno != EINVAL)
		bug("basic: removed queue", errno, 0);
	return (sh->bug);
}

static long
maxclusters(int new)
{
#ifdef __OpenBSD__
	int mib[2] = { CTL_KERN, KERN_MAXCLUSTERS }, old;
	size_t l = sizeof(old);

	if (sysctl(mib, 2, &old, &l, new > 0 ? &new : NULL,
	    new > 0 ? sizeof(new) : 0) == -1)
		err(2, "sysctl kern.maxclusters");
	return (old);
#else
	errx(2, "starve needs OpenBSD");
#endif
}

/* fill sockets, with large writes and then small ones, until asleep */
static void
drain(int id)
{
	static char buf[2048];
	int s[2], n;

	for (;;) {
		sh->beat[id]++;
		if (sh->stop || socketpair(AF_UNIX, SOCK_STREAM, 0, s) == -1)
			break;
		fcntl(s[0], F_SETFL, O_NONBLOCK);
		fcntl(s[1], F_SETFL, O_NONBLOCK);
		for (n = id % 2 ? 2048 : 100; n > 0; n = n > 100 ? 100 : 0) {
			while (write(s[0], buf, n) > 0)
				sh->beat[id]++;
			while (write(s[1], buf, n) > 0)
				sh->beat[id]++;
		}
	}
	/* out of descriptors: keep what there is */
	while (!sh->stop)
		usleep(100000);
	_exit(0);
}

static long
beats(void)
{
	long t = 0;
	int i;

	for (i = 0; i < NDRAIN; i++)
		t += sh->beat[i];
	return (t);
}

/* send up to max messages, until one fails; the result goes to sh */
static pid_t
sender(const int *q, size_t len, int fl, int max)
{
	static struct m a;
	pid_t pid;
	int i;

	sh->res = -1;
	sh->n = 0;
	fill(&a, len, 1);
	if ((pid = fork()) == -1)
		err(2, "fork");
	if (pid)
		return (pid);
	for (i = 0; i < max; i++) {
		if (msgsnd(q[i % NQ], &a, len, fl) == -1) {
			sh->res = errno;
			_exit(0);
		}
		sh->n = i + 1;
	}
	sh->res = 0;
	_exit(0);
}

static int
waitres(int secs)
{
	int i;

	for (i = 0; i < secs * 10 && sh->res == -1; i++)
		usleep(100000);
	return (sh->res != -1);
}

static int
starve(void)
{
	/* one mbuf, two mbufs, a cluster */
	static const size_t sizes[] = { 20, 300, 2000 };
	pid_t d[NDRAIN], p;
	int q[3][NQ], i, k, quiet, before, after, old, starved = 0;
	int room, held = 0;
	long b;

	before = capacity();
	for (k = 0; k < 3; k++)
		for (i = 0; i < NQ; i++)
			if ((q[k][i] = newq()) == -1)
				err(2, "msgget");
	old = maxclusters(0);
	printf("INFO starve: kern.maxclusters %d, system takes %d messages\n",
	    old, before);
	fflush(stdout);
	maxclusters(1);
	for (i = 0; i < NDRAIN; i++) {
		if ((d[i] = fork()) == -1) {
			maxclusters(old);
			err(2, "fork");
		}
		if (d[i] == 0)
			drain(i);
	}
	for (i = quiet = 0, b = -1; i < 120 && quiet < 3; i++) {
		quiet = b == beats() ? quiet + 1 : 0;
		b = beats();
		sleep(1);
	}
	printf("INFO starve: sockets took %ld writes, %s\n", b,
	    quiet == 3 ? "then stopped" : "still going");
	fflush(stdout);

	for (k = 0; k < 3; k++) {
		/* what fits without hitting the queues' or the system limit */
		room = NQ * (2048 / sizes[k]);
		if (room > before - 1 - held)
			room = before - 1 - held;
		p = sender(q[k], sizes[k], IPC_NOWAIT, room);
		if (!waitres(15)) {
			starved++;
			bug("starve: msgsnd with IPC_NOWAIT sleeps, size, sent",
			    sizes[k], sh->n);
			maxclusters(old);	/* wakes it */
			if (!waitres(30))
				bug("starve: still asleep with memory back",
				    sizes[k], 0);
			waitpid(p, NULL, 0);
			break;			/* the memory is back */
		}
		waitpid(p, NULL, 0);
		printf("INFO starve: size %zu: %d sent, then %s\n", sizes[k],
		    sh->n, sh->res ? strerror(sh->res) : "all");
		if (sh->res == EAGAIN)
			starved++;
		else if (sh->res != 0)
			bug("starve: errno", sh->res, sizes[k]);
		if (sh->res == 0) {
			for (i = 0; i < NQ; i++)
				msgctl(q[k][i], IPC_RMID, NULL);
		} else
			held += sh->n;	/* these hold the last mbufs */
		fflush(stdout);
	}
	if (starved && !sh->bug) {
		/* without IPC_NOWAIT: sleeps, and succeeds later */
		int nq[NQ];

		for (i = 0; i < NQ; i++)
			nq[i] = newq();
		p = sender(nq, 20, 0, 1);
		if (waitres(5)) {
			if (sh->res != 0)
				bug("starve: blocking msgsnd failed",
				    sh->res, 0);
			else
				printf("INFO starve: blocking msgsnd found "
				    "an mbuf\n");
		} else
			printf("INFO starve: blocking msgsnd sleeps\n");
		maxclusters(old);
		if (!waitres(30))
			bug("starve: blocking msgsnd not woken", 0, 0);
		else if (sh->res != 0)
			bug("starve: blocking msgsnd", sh->res, 0);
		waitpid(p, NULL, 0);
		for (i = 0; i < NQ; i++)
			msgctl(nq[i], IPC_RMID, NULL);
	}
	maxclusters(old);
	sh->stop = 1;
	for (i = 0; i < NDRAIN; i++) {
		kill(d[i], SIGKILL);
		waitpid(d[i], NULL, 0);
	}
	for (i = 0; i < NQ; i++)
		for (k = 0; k < 3; k++)
			msgctl(q[k][i], IPC_RMID, NULL);
	after = capacity();
	if (after < before)
		bug("starve: message count leaked, before, after", before,
		    after);
	if (sh->bug)
		return (1);
	if (starved < 3) {
		printf("INFO starve: ran out of mbufs for %d of 3 sizes\n",
		    starved);
		return (starved ? 0 : 2);
	}
	return (0);
}

static void
race_send(int id)
{
	static struct m a;
	static const size_t sizes[] = { 0, 1, 200, 230, 300, 360, 400, 1000,
	    2048 };
	int q, fl, r;

	srandom(getpid());
	while (!sh->stop) {
		q = random() % NQ;
		fl = random() % 2 ? IPC_NOWAIT : 0;
		r = sizes[random() % 9];
		fill(&a, r, 1 + random() % 3);
		sh->sflags[id] = fl;
		sh->since[id] = now();
		if (msgsnd(sh->qid[q], &a, r, fl) == 0) {
			__sync_fetch_and_add(&sh->sent, 1);
		} else if (errno == EAGAIN) {
			__sync_fetch_and_add(&sh->again, 1);
			if (!fl)
				bug("race: EAGAIN without IPC_NOWAIT", r, 0);
		} else if (errno == EIDRM || errno == EINVAL)
			__sync_fetch_and_add(&sh->gone, 1);
		else
			bug("race: msgsnd", r, errno);
		sh->since[id] = 0;
	}
	_exit(0);
}

static void
race_recv(int id)
{
	static struct m b;
	ssize_t n;
	int i, idle;

	(void)id;
	while (!sh->stop) {
		for (i = 0, idle = 1; i < NQ; i++) {
			n = msgrcv(sh->qid[i], &b, sizeof(b.d), 0, IPC_NOWAIT);
			if (n == -1)
				continue;
			idle = 0;
			__sync_fetch_and_add(&sh->got, 1);
			if (!same(&b, n))
				bug("race: wrong data", n, b.type);
		}
		if (idle)
			usleep(100);
	}
	_exit(0);
}

static int
race(int secs)
{
	pid_t p[NSEND + NRECV];
	int i, n, q, before, after, left, slow;
	time_t end, t;

	before = capacity();
	for (i = 0; i < NQ; i++)
		if ((sh->qid[i] = newq()) == -1)
			err(2, "msgget");
	fflush(stdout);
	for (i = 0; i < NSEND + NRECV; i++) {
		if ((p[i] = fork()) == -1)
			err(2, "fork");
		if (p[i] == 0) {
			if (i < NSEND)
				race_send(i);
			race_recv(i);
		}
	}
	srandom(getpid());
	for (end = now() + secs; now() < end && !sh->bug;) {
		usleep(random() % 20000);
		i = random() % NQ;
		if ((q = newq()) != -1) {
			n = sh->qid[i];
			sh->qid[i] = q;
			if (msgctl(n, IPC_RMID, NULL) == -1)
				bug("race: IPC_RMID", errno, 0);
			sh->removed++;
		}
		for (i = 0; i < NSEND; i++) {
			t = sh->since[i];
			if (t && now() - t > 10)
				bug("race: msgsnd asleep for 10 s, flags",
				    sh->sflags[i], i);
		}
	}
	sh->stop = 1;
	/* whoever sleeps gets EIDRM */
	for (i = 0; i < NQ; i++)
		msgctl(sh->qid[i], IPC_RMID, NULL);
	for (slow = 0, left = NSEND + NRECV; left > 0 && slow < 300; slow++) {
		for (i = 0; i < NSEND + NRECV; i++)
			if (p[i] && waitpid(p[i], NULL, WNOHANG) == p[i]) {
				p[i] = 0;
				left--;
			}
		usleep(100000);
	}
	if (left > 0)
		bug("race: processes do not exit", left, 0);
	after = capacity();
	if (after < before)
		bug("race: message count leaked, before, after", before, after);
	printf("INFO race: %ld sent, %ld received, %ld EAGAIN, %ld queue gone, "
	    "%ld queues removed\n", sh->sent, sh->got, sh->again, sh->gone,
	    sh->removed);
	if (sh->sent < 100 || sh->again == 0)
		return (sh->bug ? 1 : 2);
	return (sh->bug);
}

int
main(int argc, char **argv)
{
	int r;

	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_SHARED, -1, 0);
	if (sh == MAP_FAILED)
		err(2, "mmap");
	if (argc > 1 && strcmp(argv[1], "basic") == 0)
		r = basic();
	else if (argc > 1 && strcmp(argv[1], "starve") == 0)
		r = starve();
	else if (argc > 2 && strcmp(argv[1], "race") == 0)
		r = race(atoi(argv[2]));
	else
		errx(2, "usage: msgnowait basic | starve | race secs");
	fflush(stdout);
	return (r);
}
