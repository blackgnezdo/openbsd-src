/*
 * 1.186: dqget() accepted a quota record that was only partly present in the
 * quota file.
 *
 * usage: s2_186 FSDIR UID      (FSDIR is the root of a fresh, mounted FFS)
 *
 * quota.user gets 16 of the 32 bytes of the record of UID: dqb_bhardlimit 0,
 * dqb_bsoftlimit 0, dqb_curblocks 0, dqb_ihardlimit 100.  User quotas are
 * switched on with quotactl(Q_QUOTAON); a child that runs as UID then creates
 * a file in a directory it owns.
 *   stock:   the half record is used, the create succeeds
 *   patched: dqget() returns EIO, the create fails with EIO
 */
#include "s1_common.h"
#include <grp.h>
#include <ufs/ufs/quota.h>

int
main(int argc, char **argv)
{
	char qf[PATH_MAX], dir[PATH_MAX], file[PATH_MAX];
	unsigned char rec[16];
	pid_t pid;
	uid_t uid;
	int fd, st, e;

	if (argc != 3)
		errx(1, "usage: s2_186 FSDIR UID");
	uid = atoi(argv[2]);
	snprintf(qf, sizeof qf, "%s/quota.user", argv[1]);
	snprintf(dir, sizeof dir, "%s/d", argv[1]);
	snprintf(file, sizeof file, "%s/f", dir);
	memset(rec, 0, sizeof rec);
	rec[12] = 100;			/* dqb_ihardlimit, little endian */
	if ((fd = open(qf, O_RDWR | O_CREAT | O_TRUNC, 0600)) == -1 ||
	    pwrite(fd, rec, sizeof rec, (off_t)uid * 32) != sizeof rec ||
	    fsync(fd) == -1) {
		s1chk("1.186", "SKIP", "quota file: %s", strerror(errno));
		return 0;
	}
	close(fd);
	if (mkdir(dir, 0755) == -1 || chown(dir, uid, uid) == -1) {
		s1chk("1.186", "SKIP", "directory: %s", strerror(errno));
		return 0;
	}
	if (quotactl(argv[1], QCMD(Q_QUOTAON, USRQUOTA), 0, qf) == -1) {
		s1chk("1.186", "SKIP", "quotactl Q_QUOTAON: %s", strerror(errno));
		return 0;
	}
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		int f;

		if (setgroups(0, NULL) == -1 || setgid(uid) == -1 ||
		    setuid(uid) == -1)
			_exit(250);
		if ((f = open(file, O_WRONLY | O_CREAT | O_EXCL, 0600)) == -1)
			_exit(errno);
		close(f);
		_exit(0);
	}
	waitpid(pid, &st, 0);
	e = WIFEXITED(st) ? WEXITSTATUS(st) : 255;
	quotactl(argv[1], QCMD(Q_QUOTAOFF, USRQUOTA), 0, NULL);
	s1info("create as uid %d with a half quota record: exit %d (%s)", (int)uid,
	    e, e ? strerror(e) : "ok");
	if (e == 0)
		s1chk("1.186", "BUG", "a quota record that is only half in the file was used (create succeeded)");
	else if (e == EIO)
		s1chk("1.186", "OK", "partial quota record rejected with EIO");
	else
		s1chk("1.186", "SKIP", "create failed with %s", strerror(e));
	return 0;
}
