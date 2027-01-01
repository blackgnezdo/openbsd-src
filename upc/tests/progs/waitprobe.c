/*
 * Time fork + _exit + waitpid of an unrelated child, over and over.
 *	waitprobe <seconds>
 * Prints each wait over 100 ms and the longest one.  A thread reports a
 * wait that is still blocked, and runs ps(1) once after 20 seconds.
 */
#include <sys/types.h>
#include <sys/wait.h>
#include <err.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static atomic_llong began;	/* ms; 0: not waiting */

static long long
ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (ts.tv_sec * 1000LL + ts.tv_nsec / 1000000);
}

static void *
watch(void *arg)
{
	long long b, d;
	int dumped = 0;

	(void)arg;
	for (;;) {
		sleep(1);
		if ((b = atomic_load(&began)) == 0 || (d = ms() - b) < 1000)
			continue;
		printf("INFO BLOCKED in waitpid for %lld ms\n", d);
		fflush(stdout);
		if (d > 20000 && !dumped) {
			dumped = 1;
			/* not waited for: wait4 is what is stuck */
			if (fork() == 0) {
				execl("/bin/ps", "ps", "-axo",
				    "pid,ppid,stat,wchan,command",
				    (char *)NULL);
				_exit(1);
			}
		}
	}
	return (NULL);
}

int
main(int argc, char *argv[])
{
	pthread_t t;
	long long end, d, max = 0;
	long n = 0;
	pid_t pid;

	if (argc != 2)
		errx(1, "usage: waitprobe seconds");
	end = ms() + atoi(argv[1]) * 1000LL;
	if (pthread_create(&t, NULL, watch, NULL) != 0)
		errx(1, "pthread_create");
	while (ms() < end) {
		if ((pid = fork()) == -1)
			err(1, "fork");
		if (pid == 0)
			_exit(0);
		atomic_store(&began, ms());
		if (waitpid(pid, NULL, 0) != pid)
			err(1, "waitpid");
		d = ms() - atomic_load(&began);
		atomic_store(&began, 0);
		if (d > 100) {
			printf("INFO slow wait: %lld ms\n", d);
			fflush(stdout);
		}
		if (d > max)
			max = d;
		n++;
		usleep(10000);
	}
	printf("INFO waits %ld longest_ms %lld\n", n, max);
	return (0);
}
