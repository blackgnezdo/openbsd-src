/*
 * 1.170: ufs_rename() leaked the locked parent directory and a reference
 * when the source name had vanished at the final relookup.
 *
 * usage: s3_170 DIR SECS   (DIR on an FFS mounted with -o sync, so that the
 *                           directory updates sleep on disk writes)
 *
 * Four directories, each with three processes working on the names a and b:
 *   R: rename(a, b); rename(b, a)       (in a loop)
 *   C: create a
 *   U: unlink a, unlink b
 * for SECS seconds.  Stock: when U removes the source while R sleeps in the
 * rename, the directory stays locked and referenced; every later process that
 * touches that directory sleeps forever in vnlock (uninterruptible: it cannot
 * be killed) and the processes do not finish.  The parent waits 30 s past the
 * end; processes still alive then are the BUG outcome.  Probabilistic: OK on
 * stock means the window was not hit.
 */
#include "s1_common.h"
#include <time.h>

#define NDIR 4

static void
work(const char *dir, int role, time_t end)
{
	int fd;

	if (chdir(dir) == -1)
		_exit(2);
	while (time(NULL) < end) {
		switch (role) {
		case 0:
			(void)rename("a", "b");
			(void)rename("b", "a");
			break;
		case 1:
			if ((fd = open("a", O_CREAT | O_WRONLY, 0600)) != -1)
				close(fd);
			break;
		default:
			(void)unlink("a");
			(void)unlink("b");
			break;
		}
	}
	_exit(0);
}

int
main(int argc, char **argv)
{
	char d[NDIR][PATH_MAX];
	pid_t pids[NDIR * 3];
	time_t end, limit;
	int i, r, n = 0, alive, secs, st;

	if (argc != 3)
		errx(1, "usage: s3_170 DIR SECS");
	secs = atoi(argv[2]);
	for (i = 0; i < NDIR; i++) {
		snprintf(d[i], sizeof d[i], "%s/r%d", argv[1], i);
		if (mkdir(d[i], 0755) == -1 && errno != EEXIST)
			err(1, "mkdir %s", d[i]);
	}
	end = time(NULL) + secs;
	limit = end + 30;
	for (i = 0; i < NDIR; i++)
		for (r = 0; r < 3; r++) {
			pid_t p = fork();

			if (p == -1)
				err(1, "fork");
			if (p == 0)
				work(d[i], r, end);
			pids[n++] = p;
		}
	alive = n;
	while (alive > 0 && time(NULL) < limit) {
		for (i = 0; i < n; i++)
			if (pids[i] > 0 && waitpid(pids[i], &st, WNOHANG) == pids[i]) {
				pids[i] = 0;
				alive--;
			}
		usleep(200000);
	}
	if (alive > 0) {
		s1info("%d of %d processes did not finish 30 s after the end", alive, n);
		(void)system("ps -axk -o pid,wchan,comm | grep -E 's3_170|vnlock|vnode' | head -20 | sed 's/^/INFO /'");
		s1chk("1.170", "BUG", "%d of %d rename/create/unlink processes are stuck: a directory lock was leaked by a rename whose source vanished",
		    alive, n);
	} else
		s1chk("1.170", "OK", "%d processes finished after %d s of racing rename, create and unlink (no directory lock leaked; race may not have been hit)",
		    n, secs);
	return 0;
}
