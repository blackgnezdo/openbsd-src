/* $OpenBSD$ */

/*
 * Copyright (c) 2026 Chris Cappuccio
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

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <util.h>

#define TIMEOUT	30

/*
 * The supervisor must not keep an fd open if close waits on the failed
 * revoke.
 */
static void
exercise(const char *dir)
{
	struct stat st;
	char old[PATH_MAX], alias[PATH_MAX];
	int master, slave, held;

	if (snprintf(old, sizeof(old), "%s/unlinked", dir) >=
	    (int)sizeof(old) || snprintf(alias, sizeof(alias), "%s/alias",
	    dir) >= (int)sizeof(alias))
		errx(1, "path too long");
	if (openpty(&master, &slave, NULL, NULL, NULL) == -1)
		err(1, "openpty");
	if (fstat(slave, &st) == -1)
		err(1, "fstat slave");
	if (!S_ISCHR(st.st_mode))
		errx(1, "PTY slave is not a character device");
	if (mknod(old, S_IFCHR | 0600, st.st_rdev) == -1 ||
	    mknod(alias, S_IFCHR | 0600, st.st_rdev) == -1)
		err(1, "mknod slave aliases");
	held = open(old, O_RDWR | O_NONBLOCK | O_NOCTTY);
	if (held == -1)
		err(1, "open old slave alias");
	if (unlink(old) == -1)
		err(1, "unlink open slave alias");
	if (fstat(held, &st) == -1)
		err(1, "fstat unlinked slave alias");
	if (st.st_nlink != 0)
		errx(1, "slave alias still has a link");

	/*
	 * Revoking the other alias cleans the active, unlinked vnode. Its
	 * inactive callback tries to recycle it while the outer clean holds
	 * VXLOCK and a reference. That idle recycle must return, not wait.
	 */
	puts("revoking private PTY aliases with an open unlinked vnode");
	if (revoke(alias) == -1)
		err(1, "revoke slave alias");
	errno = 0;
	if (write(held, "x", 1) != -1 || errno != EIO)
		errx(1, "revoked descriptor did not return EIO");
	if (close(held) == -1 || close(slave) == -1 || close(master) == -1)
		err(1, "close PTY descriptors");
	if (unlink(alias) == -1)
		err(1, "unlink slave alias");
	if (rmdir(dir) == -1)
		err(1, "rmdir");
	puts("active unlinked vnode recycle passed");
	_exit(0);
}

int
main(int argc, char **argv)
{
	struct statfs fs;
	struct timespec now, deadline, delay = { 0, 10000000 };
	char dir[PATH_MAX];
	pid_t child, result;
	int status;

	if (argc != 2)
		errx(1, "usage: vnode_recycle directory-on-writable-ffs");
	if (geteuid() != 0)
		errx(1, "requires root for private PTY device aliases");
	if (statfs(argv[1], &fs) == -1)
		err(1, "statfs %s", argv[1]);
	if (strcmp(fs.f_fstypename, "ffs") != 0 ||
	    (fs.f_flags & (MNT_RDONLY | MNT_NODEV)) != 0)
		errx(1, "requires writable FFS with device nodes enabled");
	if (snprintf(dir, sizeof(dir), "%s/vnode-recycle.XXXXXXXXXX",
	    argv[1]) >= (int)sizeof(dir))
		errx(1, "path too long");
	if (mkdtemp(dir) == NULL)
		err(1, "mkdtemp");
	if (clock_gettime(CLOCK_MONOTONIC, &deadline) == -1)
		err(1, "clock_gettime");
	deadline.tv_sec += TIMEOUT;
	setvbuf(stdout, NULL, _IONBF, 0);
	child = fork();
	if (child == -1)
		err(1, "fork");
	if (child == 0)
		exercise(dir);

	for (;;) {
		result = waitpid(child, &status, WNOHANG);
		if (result == child)
			break;
		if (result == -1 && errno != EINTR)
			err(1, "waitpid");
		if (clock_gettime(CLOCK_MONOTONIC, &now) == -1)
			err(1, "clock_gettime");
		if (now.tv_sec > deadline.tv_sec ||
		    (now.tv_sec == deadline.tv_sec &&
		    now.tv_nsec >= deadline.tv_nsec)) {
			(void)kill(child, SIGKILL);
			/* This sleep can remain uninterruptible. */
			errx(1, "revoke timed out; child %d and %s retained",
			    child, dir);
		}
		(void)nanosleep(&delay, NULL);
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
		errx(1, "child failed, status %#x; inspect %s", status, dir);
	return 0;
}
