/*
 * 1.171: ufs_link() used the inode of a source vnode that had been reclaimed
 * while link() waited for its lock (NULL v_data, dead vnode ops).
 *
 * usage: s3_171 RAWDEV DIR SECS
 *
 * DIR is a mount point.  Cycle for SECS seconds: mount the FFS (synchronous),
 * start four processes that link() and unlink() names of four source files in
 * the root of the filesystem as fast as they can, wait a few milliseconds,
 * unmount -f (MNT_FORCE; every vnode is reclaimed), kill the processes.
 * Stock: a link() that already has the source vnode (namei done) and takes its
 * lock after the reclaim dereferences the NULL inode: panic.  That panic is
 * the BUG outcome (no S1CHK line).  Probabilistic: OK on stock means that
 * no link() ran into the window.
 */
#include "s1_common.h"
#include <sys/mount.h>
#include <ufs/ufs/ufsmount.h>
#include <time.h>

static int
mnt(const char *raw, const char *dir)
{
	struct ufs_args ua;

	memset(&ua, 0, sizeof ua);
	ua.fspec = (char *)raw;
	return mount(MOUNT_FFS, dir, MNT_FORCE | MNT_SYNCHRONOUS, &ua);
}

static void
linker(const char *dir, int k)
{
	char src[PATH_MAX], dst[PATH_MAX];
	int i;

	snprintf(src, sizeof src, "%s/src%d", dir, k);
	for (i = 0;; i++) {
		snprintf(dst, sizeof dst, "%s/l%d_%d", dir, k, i & 15);
		(void)link(src, dst);
		(void)unlink(dst);
	}
}

int
main(int argc, char **argv)
{
	char name[PATH_MAX];
	pid_t pids[4];
	time_t end;
	int i, k, fd, cycles = 0, fails = 0, nolink = 0;

	if (argc != 4)
		errx(1, "usage: s3_171 RAWDEV DIR SECS");
	if (mnt(argv[1], argv[2]) == -1) {
		s1chk("1.171", "SKIP", "first mount: %s", strerror(errno));
		return 0;
	}
	for (k = 0; k < 4; k++) {
		snprintf(name, sizeof name, "%s/src%d", argv[2], k);
		if ((fd = open(name, O_CREAT | O_WRONLY, 0644)) == -1) {
			s1chk("1.171", "SKIP", "create %s: %s", name, strerror(errno));
			return 0;
		}
		write(fd, "x", 1);
		close(fd);
	}
	sync();
	if (unmount(argv[2], 0) == -1) {
		s1chk("1.171", "SKIP", "first unmount: %s", strerror(errno));
		return 0;
	}
	srandom(getpid());
	end = time(NULL) + atoi(argv[3]);
	while (time(NULL) < end) {
		if (mnt(argv[1], argv[2]) == -1) {
			if (++fails >= 5) {
				s1chk("1.171", "SKIP", "mount failed %d times: %s", fails, strerror(errno));
				return 0;
			}
			continue;
		}
		fails = 0;
		for (k = 0; k < 4; k++) {
			if ((pids[k] = fork()) == -1)
				err(1, "fork");
			if (pids[k] == 0)
				linker(argv[2], k);
		}
		usleep(500 + random() % 4000);
		if (unmount(argv[2], MNT_FORCE) == -1)
			nolink++;
		for (k = 0; k < 4; k++) {
			kill(pids[k], SIGKILL);
			waitpid(pids[k], NULL, 0);
		}
		cycles++;
		if (cycles % 200 == 0)
			s1info("%d mount/link/forced-unmount cycles", cycles);
	}
	/* leave the filesystem unmounted */
	(void)unmount(argv[2], MNT_FORCE);
	(void)i;
	s1chk("1.171", "OK", "%d mount, link storm, forced unmount cycles without a fault (%d unmounts failed; race may not have been hit)",
	    cycles, nolink);
	return 0;
}
