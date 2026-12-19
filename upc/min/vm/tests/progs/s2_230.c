/*
 * 1.230: two racing cross-parent directory renames can each pass the
 * "not into its own subtree" check and together create a directory loop.
 *
 * usage: s2_230 DIR SECONDS     (DIR on an FFS)
 *
 * DIR/a/x and DIR/b/y are directories.  One child moves x into y and back,
 * the other moves y into x and back, in tight loops, for SECONDS seconds.
 * Prints INFO only; the caller unmounts and runs fsck_ffs -n: a loop shows
 * as unreferenced directories.
 */
#include "s1_common.h"

int
main(int argc, char **argv)
{
	char a[PATH_MAX], b[PATH_MAX], ax[PATH_MAX], by[PATH_MAX];
	char bxy[PATH_MAX], ayx[PATH_MAX];
	pid_t p1, p2;
	long n1 = 0, n2 = 0;
	int secs, st;

	if (argc != 3)
		errx(1, "usage: s2_230 DIR SECONDS");
	secs = atoi(argv[2]);
	snprintf(a, sizeof a, "%s/a", argv[1]);
	snprintf(b, sizeof b, "%s/b", argv[1]);
	snprintf(ax, sizeof ax, "%s/a/x", argv[1]);
	snprintf(by, sizeof by, "%s/b/y", argv[1]);
	snprintf(bxy, sizeof bxy, "%s/b/y/x", argv[1]);
	snprintf(ayx, sizeof ayx, "%s/a/x/y", argv[1]);
	if (mkdir(a, 0755) == -1 || mkdir(b, 0755) == -1 ||
	    mkdir(ax, 0755) == -1 || mkdir(by, 0755) == -1)
		err(1, "mkdir");
	if ((p1 = fork()) == 0) {
		alarm(secs);
		for (;;) {
			rename(ax, bxy);
			rename(bxy, ax);
		}
	}
	if ((p2 = fork()) == 0) {
		alarm(secs);
		for (;;) {
			rename(by, ayx);
			rename(ayx, by);
		}
	}
	waitpid(p1, &st, 0);
	waitpid(p2, &st, 0);
	(void)n1;
	(void)n2;
	s1info("rename loops ran %d seconds", secs);
	return 0;
}
