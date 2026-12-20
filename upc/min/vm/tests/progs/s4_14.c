/*
 * 1.14: a new mount whose VFS_ROOT fails must be undone and reported.
 *
 * usage: s4_14 MNTDIR BLOCKDEV
 *
 * BLOCKDEV (/dev/vnd0a) holds an FFS whose backing file was cut in the
 * middle of the root inode block (s4_164 cut ... 0 1.14), so that the
 * bread() in ffs_vget(ROOTINO) is short without an error.  Only a kernel
 * with the short-read check of 1.164 turns that into a failing VFS_ROOT
 * (EIO); stock ffs_vget() builds the root inode from the valid first half
 * (the root inode is inode 2) and the mount succeeds.  So this check can
 * only be OK on S1; S0 is expected to print SKIP ("VFS_ROOT did not fail").
 *
 * A child process keeps its working directory on MNTDIR, so that the
 * covered vnode has a second reference.  The 1.14 patch does not touch
 * v_mountedhere nor the mount list before VFS_ROOT succeeded; the stock
 * code published the mount first, and checkdirs() then called VFS_ROOT for
 * the processes with a cwd on the covered vnode and panicked "mount: lost
 * mount" if it failed.
 * OK:  mount(2) fails with EIO, MNTDIR is not a mount point afterwards and
 *      the child still sees the covered directory (same device and inode).
 * BUG: mount(2) fails but the filesystem is on the mount list.
 */
#include "s1_common.h"
#include <sys/mount.h>

static int
is_mounted(const char *dir)
{
	struct statfs sf;

	if (statfs(dir, &sf) == -1)
		return -1;
	return strcmp(sf.f_mntonname, dir) == 0;
}

int
main(int argc, char **argv)
{
	struct ufs_args ua;
	struct stat before, cst;
	char cwd[PATH_MAX];
	int p2c[2], c2p[2], r, e, mounted, childok = 0, st = 0;
	pid_t pid;
	char c;

	if (argc != 3)
		errx(1, "usage: s4_14 MNTDIR BLOCKDEV");
	if (stat(argv[1], &before) == -1) {
		s1chk("1.14", "SKIP", "stat %s: %s", argv[1], strerror(errno));
		return 0;
	}
	if (pipe(p2c) == -1 || pipe(c2p) == -1)
		err(1, "pipe");
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		int ok = 0;

		if (chdir(argv[1]) == -1)
			_exit(2);
		if (write(c2p[1], "r", 1) != 1)
			_exit(2);
		if (read(p2c[0], &c, 1) != 1)
			_exit(2);
		/* the covered directory must still be our cwd */
		if (stat(".", &cst) == 0 && cst.st_dev == before.st_dev &&
		    cst.st_ino == before.st_ino &&
		    getcwd(cwd, sizeof cwd) != NULL &&
		    strcmp(cwd, argv[1]) == 0)
			ok = 1;
		_exit(ok ? 0 : 3);
	}
	if (read(c2p[0], &c, 1) != 1) {
		s1chk("1.14", "SKIP", "the child could not chdir to %s", argv[1]);
		waitpid(pid, &st, 0);
		return 0;
	}

	memset(&ua, 0, sizeof ua);
	ua.fspec = argv[2];
	errno = 0;
	r = mount(MOUNT_FFS, argv[1], MNT_RDONLY, &ua);
	e = errno;
	mounted = is_mounted(argv[1]);
	s1info("mount(%s on %s, rdonly) -> %d (%s), mounted afterwards: %d",
	    argv[2], argv[1], r, r ? strerror(e) : "ok", mounted);

	if (write(p2c[1], "g", 1) != 1)
		warn("write to the child");
	if (waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0)
		childok = 1;
	s1info("child with its cwd on the covered directory: %s (status 0x%x)",
	    childok ? "fine" : "lost it", st);

	if (r == 0) {
		s1chk("1.14", "SKIP", "mount succeeded: VFS_ROOT did not fail on this kernel (expected on S0 without 1.164)");
		(void)unmount(argv[1], MNT_FORCE);
	} else if (e != EIO) {
		s1chk("1.14", "SKIP", "mount failed with %s, not EIO", strerror(e));
	} else if (mounted != 0) {
		s1chk("1.14", "BUG", "mount failed with EIO but the filesystem stays on the mount list (mounted %d)", mounted);
		(void)unmount(argv[1], MNT_FORCE);
	} else if (!childok) {
		s1chk("1.14", "BUG", "mount failed with EIO and was undone, but a process with its cwd on the mount point lost the covered directory");
	} else {
		s1chk("1.14", "OK", "mount failed with EIO, the half-built mount was undone (not mounted) and a process with its cwd on the mount point kept the covered directory");
	}
	return 0;
}
