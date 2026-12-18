/*
 * 1.25: NFSv3 server error mapping (nfsrv_errmap).
 *
 * usage: s1_nfs25 DIR      (DIR on an NFSv3 client mount of a loopback
 *                           export with -maproot=root, run as root)
 *
 * As uid 65534 on the client, on files created by root:
 *   chmod(f, 01644) on a regular file owned by 65534   ufs_setattr: EFTYPE
 *   unlink(sticky/rf), rename(sticky/rf2, sticky/rf3)   sticky dir: EPERM
 *   stock: all three come back as EIO (not in the per-procedure v3 lists)
 *   patched: chmod EINVAL, unlink and rename EACCES
 */
#include "s1_common.h"

#define NOP	3

static void
child(const char *dir, int wfd)
{
	char f[PATH_MAX], rf[PATH_MAX], rf2[PATH_MAX], rf3[PATH_MAX];
	int res[NOP];

	snprintf(f, sizeof f, "%s/f", dir);
	snprintf(rf, sizeof rf, "%s/sd/rf", dir);
	snprintf(rf2, sizeof rf2, "%s/sd/rf2", dir);
	snprintf(rf3, sizeof rf3, "%s/sd/rf3", dir);
	if (setgroups(0, NULL) == -1 || setgid(65534) == -1 ||
	    setuid(65534) == -1)
		_exit(2);
	res[0] = chmod(f, 01644) == -1 ? errno : 0;
	res[1] = unlink(rf) == -1 ? errno : 0;
	res[2] = rename(rf2, rf3) == -1 ? errno : 0;
	write(wfd, res, sizeof res);
	_exit(0);
}

int
main(int argc, char **argv)
{
	char path[PATH_MAX];
	int res[NOP] = { -1, -1, -1 }, pfd[2], fd, i, nio = 0, nok = 0;
	const char *what[NOP] = { "chmod 01644", "unlink in sticky dir",
	    "rename in sticky dir" };
	const int want[NOP] = { EINVAL, EACCES, EACCES };
	char detail[256] = "";

	if (argc != 2)
		errx(1, "usage: s1_nfs25 DIR");
	snprintf(path, sizeof path, "%s/f", argv[1]);
	unlink(path);
	if ((fd = open(path, O_CREAT | O_WRONLY, 0644)) == -1 ||
	    fchown(fd, 65534, 65534) == -1) {
		s1chk("1.25", "SKIP", "create f: %s", strerror(errno));
		return 0;
	}
	close(fd);
	snprintf(path, sizeof path, "%s/sd", argv[1]);
	mkdir(path, 0700);
	if (chmod(path, 01777) == -1) {
		s1chk("1.25", "SKIP", "sticky dir: %s", strerror(errno));
		return 0;
	}
	for (i = 0; i < 2; i++) {
		snprintf(path, sizeof path, "%s/sd/rf%s", argv[1], i ? "2" : "");
		if ((fd = open(path, O_CREAT | O_WRONLY, 0644)) == -1) {
			s1chk("1.25", "SKIP", "create %s: %s", path, strerror(errno));
			return 0;
		}
		close(fd);
	}
	if (pipe(pfd) == -1)
		err(1, "pipe");
	switch (fork()) {
	case -1:
		err(1, "fork");
	case 0:
		close(pfd[0]);
		child(argv[1], pfd[1]);
	}
	close(pfd[1]);
	if (read(pfd[0], res, sizeof res) != sizeof res) {
		s1chk("1.25", "SKIP", "child could not drop privileges");
		return 0;
	}
	wait(NULL);
	for (i = 0; i < NOP; i++) {
		snprintf(detail + strlen(detail), sizeof detail - strlen(detail),
		    "%s: %s; ", what[i], res[i] ? strerror(res[i]) : "ok");
		if (res[i] == EIO)
			nio++;
		else if (res[i] == want[i])
			nok++;
	}
	s1info("%s", detail);
	if (nio > 0)
		s1chk("1.25", "BUG", "%s", detail);
	else if (nok == NOP)
		s1chk("1.25", "OK", "%s", detail);
	else
		s1chk("1.25", "SKIP", "unexpected errors, neither EIO nor the mapped ones: %s", detail);
	return 0;
}
