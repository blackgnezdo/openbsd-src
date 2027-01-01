/*
 * exit1 and wait4(2) with a tracer that is not the parent.
 *	tracerexit [-r] <mode> [<count>]
 * Three processes: T, its child Q, and Q's child C.  T attaches to C, lets
 * it run, and C exits with status 42.  Q is asleep in wait4 for C and has
 * to get that status, whatever T does.  The modes:
 *  lost	T exits when C has been a zombie for a while.
 *		Bug: Q is not woken.
 *  status	T, with SA_NOCLDWAIT, exits while C is in exit1.
 *		Bug: Q gets ECHILD.
 *  panic	T, with SA_NOCLDWAIT, waits for C and then exits.
 *		Bug: KASSERT in process_reparent when C exits.
 *  orphan	Q exits first.  T, with SA_NOCLDWAIT, waits for C and exits.
 *		Bug: KASSERT(qr->ps_opptr == pr) when T exits, if the
 *		reaper has not got to C yet.
 *  race	the first three at random, with random delays.
 * Runs as nobody, or with -r as the caller.  The exit status is 0 if all
 * rounds went well, 1 if one showed a bug, 2 if the test itself failed.
 */
#include <sys/types.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <err.h>
#include <errno.h>
#include <grp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define NOBODY	32767
#define STATUS	42
#define HERD	100	/* processes that exit together with C (orphan) */
#define WAKEUP	10	/* seconds until Q gives up on being woken */

enum { LOST, STATUSLOST, PANIC, ORPHAN, RACE };
static const char *names[] = { "lost", "status", "panic", "orphan", "race" };

enum what { GOT, LATE, NONE, STUCK, TFAIL };
struct result {
	char		who;		/* Q or T */
	enum what	what;
	int		status;		/* or errno */
};

static int out[2];		/* struct result to the main process */

static long long
us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (ts.tv_sec * 1000000LL + ts.tv_nsec / 1000);
}

static void
spin(long long n)
{
	long long end = us() + n;

	while (us() < end)
		;
}

static void
report(char who, enum what what, int status)
{
	struct result r;

	memset(&r, 0, sizeof(r));
	r.who = who;
	r.what = what;
	r.status = status;
	if (write(out[1], &r, sizeof(r)) != sizeof(r))
		_exit(2);
}

static void
tfail(const char *what)
{
	int e = errno;

	warn("%s", what);
	report('T', TFAIL, e);
	_exit(2);
}

/* 1, or 0 at the end of file */
static int
rd(int fd, void *buf, size_t len)
{
	ssize_t n;

	while ((n = read(fd, buf, len)) == -1 && errno == EINTR)
		;
	if (n == -1)
		tfail("read");
	return (n == (ssize_t)len);
}

static void
onalarm(int sig)
{
	(void)sig;
}

/* wait for pid's exit and report it */
static void
waitfor(char who, pid_t pid)
{
	struct sigaction sa;
	pid_t n;
	int status;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = onalarm;	/* no SA_RESTART */
	if (sigaction(SIGALRM, &sa, NULL) == -1)
		tfail("sigaction");
	alarm(WAKEUP);
	n = waitpid(pid, &status, 0);
	if (n == pid)
		report(who, GOT, status);
	else if (n == -1 && errno == ECHILD)
		report(who, NONE, 0);
	else if (n == -1 && errno == EINTR) {
		/* asleep all the time; was there something to wait for? */
		n = waitpid(pid, &status, WNOHANG);
		if (n == pid)
			report(who, LATE, status);
		else
			report(who, STUCK, n == -1 ? errno : 0);
	} else
		tfail("waitpid");
	alarm(0);
}

static void
child(int go, size_t mb)
{
	char c, *p = NULL;

	if (mb != 0 && (p = malloc(mb << 20)) == NULL)
		tfail("malloc");
	if (mb != 0)
		memset(p, 1, mb << 20);
	(void)rd(go, &c, 1);
	_exit(STATUS);
}

static void
tracer(int mode, int nocld, int dowait, size_t mb, long long settle,
    long long delay)
{
	struct sigaction sa;
	int pidp[2], go[2], life[2], quit[2], herd[2], status, i;
	pid_t q, c, h;
	char ch;

	if (pipe(pidp) == -1 || pipe(go) == -1 || pipe(life) == -1 ||
	    pipe(quit) == -1)
		tfail("pipe");
	if ((q = fork()) == -1)
		tfail("fork");
	if (q == 0) {
		/* Q */
		close(go[1]);
		close(quit[1]);
		close(life[0]);
		if ((c = fork()) == -1)
			tfail("fork");
		if (c == 0) {
			close(quit[0]);
			child(go[0], mb);
		}
		close(life[1]);		/* only C has it now */
		close(go[0]);
		if (write(pidp[1], &c, sizeof(c)) != sizeof(c))
			tfail("write");
		if (mode == ORPHAN) {
			(void)rd(quit[0], &ch, 1);
			_exit(0);
		}
		waitfor('Q', c);
		_exit(0);
	}
	close(life[1]);
	close(go[0]);
	close(quit[0]);
	if (!rd(pidp[0], &c, sizeof(c)))
		tfail("no pid from Q");

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = SIG_DFL;
	sa.sa_flags = nocld ? SA_NOCLDWAIT : 0;
	if (sigaction(SIGCHLD, &sa, NULL) == -1)
		tfail("sigaction");
	if (ptrace(PT_ATTACH, c, 0, 0) == -1)
		tfail("PT_ATTACH");
	if (waitpid(c, &status, 0) != c || !WIFSTOPPED(status))
		tfail("waitpid for the attach");
	if (ptrace(PT_CONTINUE, c, (caddr_t)1, 0) == -1)
		tfail("PT_CONTINUE");

	if (mode == ORPHAN) {
		/* Q is our child: gone without a zombie if nocld */
		close(quit[1]);
		while (waitpid(q, &status, 0) == -1 && errno == EINTR)
			;
		/* to keep the reaper busy when C exits */
		if (pipe(herd) == -1)
			tfail("pipe");
		for (i = 0; i < HERD; i++) {
			if ((h = fork()) == -1)
				tfail("fork");
			if (h == 0) {
				close(herd[1]);
				(void)rd(herd[0], &ch, 1);
				_exit(0);
			}
		}
	}
	usleep(settle);			/* Q is asleep in wait4 */
	if (mode == ORPHAN)
		close(herd[1]);
	if (write(go[1], "x", 1) != 1)
		tfail("write");
	if (mode == ORPHAN) {
		if (waitpid(c, &status, 0) == c)
			report('T', GOT, status);
		else
			report('T', NONE, errno);
		_exit(0);
	}
	/* C's exit1 closes its files before it looks at our flags */
	(void)rd(life[0], &ch, 1);
	spin(delay);
	if (dowait)
		waitfor('T', c);
	_exit(0);
}

/* 0 ok, 1 bug, 2 test failure */
static int
judge(int mode, const struct result *r)
{
	const char *m = names[mode];
	int ok = WIFEXITED(r->status) && WEXITSTATUS(r->status) == STATUS;

	switch (r->what) {
	case GOT:
		if (ok)
			return (0);
		printf("INFO %s: %c got wait status 0x%x\n", m, r->who,
		    r->status);
		return (2);
	case LATE:
		printf("INFO %s: %c not woken, C was a zombie (lost wakeup)\n",
		    m, r->who);
		return (1);
	case NONE:
		if (mode == ORPHAN)
			return (0);	/* no status with SA_NOCLDWAIT */
		printf("INFO %s: %c got ECHILD (exit status lost)\n", m,
		    r->who);
		return (1);
	case STUCK:
		printf("INFO %s: %c asleep for %d s, then %d\n", m, r->who,
		    WAKEUP, r->status);
		return (1);
	case TFAIL:
		printf("INFO %s: test failed, errno %d\n", m, r->status);
		return (2);
	}
	return (2);
}

static int
round1(int mode)
{
	struct pollfd pfd;
	struct result r;
	pid_t t;
	char last = mode == ORPHAN ? 'T' : 'Q';
	int nocld = mode != LOST, dowait = mode == PANIC, v, ret = 0;
	long long settle = 200000, delay = 0;
	size_t mb = mode == STATUSLOST ? 256 : 0;

	if (mode == LOST)
		delay = 1000000;
	if (mode == RACE) {
		nocld = random() % 2;
		dowait = random() % 4 == 0;
		mb = random() % 3 ? 0 : random() % 64;
		settle = 20000;
		delay = random() % 2 ? random() % 300 : random() % 20000;
	}
	if (pipe(out) == -1)
		err(2, "pipe");
	fflush(stdout);
	if ((t = fork()) == -1)
		err(2, "fork");
	if (t == 0) {
		close(out[0]);
		tracer(mode, nocld, dowait, mb, settle, delay);
	}
	close(out[1]);
	pfd.fd = out[0];
	pfd.events = POLLIN;
	for (;;) {
		if (poll(&pfd, 1, 3 * WAKEUP * 1000) <= 0) {
			printf("INFO %s: no result from %c\n", names[mode],
			    last);
			ret = 1;
			break;
		}
		if (read(out[0], &r, sizeof(r)) != sizeof(r)) {
			printf("INFO %s: no result, all ends closed\n",
			    names[mode]);
			ret = 2;
			break;
		}
		if ((v = judge(mode, &r)) > ret)
			ret = v;
		if (r.who == last || r.what == TFAIL)
			break;
	}
	close(out[0]);
	while (waitpid(t, NULL, 0) == -1 && errno == EINTR)
		;
	return (ret);
}

int
main(int argc, char *argv[])
{
	int ch, mode, i, n, v, bad = 0, ret = 0, root = 0;
	gid_t g = NOBODY;

	while ((ch = getopt(argc, argv, "r")) != -1) {
		if (ch != 'r')
			errx(2, "usage: tracerexit [-r] mode [count]");
		root = 1;
	}
	if (argc - optind < 1)
		errx(2, "usage: tracerexit [-r] mode [count]");
	if (!root && geteuid() == 0) {
		/* exec again: a process that changed its ids isn't traceable */
		if (setgroups(1, &g) == -1 || setresgid(g, g, g) == -1 ||
		    setresuid(NOBODY, NOBODY, NOBODY) == -1)
			err(2, "setresuid");
		execv(argv[0], argv);
		err(2, "%s", argv[0]);
	}
	for (mode = 0; mode <= RACE; mode++)
		if (strcmp(argv[optind], names[mode]) == 0)
			break;
	if (mode > RACE)
		errx(2, "unknown mode %s", argv[optind]);
	n = argc - optind > 1 ? atoi(argv[optind + 1]) : 1;
	srandom(getpid());
	printf("INFO %s: %d rounds, uid %d\n", names[mode], n, (int)getuid());
	for (i = 0; i < n; i++) {
		if ((v = round1(mode)) != 0)
			bad++;
		if (v > ret)
			ret = v;
		if (bad >= 5)
			break;		/* each can take 10 s */
	}
	printf("INFO %s: %d of %d rounds bad\n", names[mode], bad,
	    i < n ? i + 1 : n);
	return (ret);
}
