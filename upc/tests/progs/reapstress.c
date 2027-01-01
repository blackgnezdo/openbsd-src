/*
 * Reaper against wait4(2).
 *	reapstress <seconds> <parents> <detachers>
 * Each parent forks children that exit at once.  One of its threads reaps
 * in a WNOHANG loop, to find a zombie the moment it is marked, another in
 * blocking waitpid calls.  Detachers add and delete EVFILT_PROC knotes:
 * EV_DELETE takes kqueue_ps_list_lock without the kernel lock, which
 * makes the reaper sleep in knote_processexit().
 * Each parent checks that it reaped every child exactly once.
 */
#include <sys/types.h>
#include <sys/event.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <err.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define MAXOUT	32

static atomic_long forked, reaped;
static atomic_int done;

static void *
reap(void *arg)
{
	int flags = arg == NULL ? 0 : WNOHANG;
	pid_t pid;

	while (!atomic_load(&done) ||
	    atomic_load(&reaped) < atomic_load(&forked)) {
		pid = waitpid(-1, NULL, flags);
		if (pid > 0)
			atomic_fetch_add(&reaped, 1);
		else if (pid == -1 && errno != ECHILD)
			err(1, "waitpid");
		else if (pid == -1)
			usleep(100);
	}
	return (NULL);
}

static void
parent(time_t end)
{
	pthread_t a, b;
	struct kevent kev;
	int kq;
	pid_t pid;

	if ((kq = kqueue()) == -1)
		err(1, "kqueue");
	if (pthread_create(&a, NULL, reap, NULL) != 0 ||
	    pthread_create(&b, NULL, reap, &kq) != 0)
		errx(1, "pthread_create");
	while (time(NULL) < end) {
		if (atomic_load(&forked) - atomic_load(&reaped) >= MAXOUT) {
			usleep(100);
			continue;
		}
		/* count first: a reaper thread may see the child at once */
		atomic_fetch_add(&forked, 1);
		pid = fork();
		if (pid == 0)
			_exit(0);
		if (pid == -1) {
			atomic_fetch_sub(&forked, 1);
			usleep(1000);
			continue;
		}
		/* fails with ESRCH if the child is gone already */
		EV_SET(&kev, pid, EVFILT_PROC, EV_ADD | EV_ONESHOT,
		    NOTE_EXIT, 0, NULL);
		(void)kevent(kq, &kev, 1, NULL, 0, NULL);
	}
	atomic_store(&done, 1);
	pthread_join(a, NULL);
	pthread_join(b, NULL);
	printf("INFO parent %d: forked %ld reaped %ld\n", getpid(),
	    atomic_load(&forked), atomic_load(&reaped));
	fflush(stdout);
	_exit(atomic_load(&forked) != atomic_load(&reaped) ||
	    waitpid(-1, NULL, WNOHANG) != -1 || errno != ECHILD);
}

static void
detacher(time_t end)
{
	struct kevent kev;
	int kq, i;

	if ((kq = kqueue()) == -1)
		err(1, "kqueue");
	while (time(NULL) < end) {
		for (i = 0; i < 1000; i++) {
			EV_SET(&kev, getppid(), EVFILT_PROC, EV_ADD,
			    NOTE_EXIT, 0, NULL);
			if (kevent(kq, &kev, 1, NULL, 0, NULL) == -1)
				err(1, "EV_ADD");
			EV_SET(&kev, getppid(), EVFILT_PROC, EV_DELETE,
			    0, 0, NULL);
			if (kevent(kq, &kev, 1, NULL, 0, NULL) == -1)
				err(1, "EV_DELETE");
		}
	}
	_exit(0);
}

int
main(int argc, char *argv[])
{
	int i, np, nd, status, bad = 0;
	time_t end;

	if (argc != 4)
		errx(1, "usage: reapstress seconds parents detachers");
	end = time(NULL) + atoi(argv[1]);
	np = atoi(argv[2]);
	nd = atoi(argv[3]);
	for (i = 0; i < np + nd; i++) {
		switch (fork()) {
		case -1:
			err(1, "fork");
		case 0:
			if (i < np)
				parent(end);
			detacher(end);
		}
	}
	for (i = 0; i < np + nd; i++) {
		if (wait(&status) == -1)
			err(1, "wait");
		if (status != 0) {
			printf("INFO a worker failed, status 0x%x\n", status);
			bad = 1;
		}
	}
	printf("%s reapstress\n", bad ? "FAIL" : "OK");
	return (bad);
}
