/*
 * 1.203: nfs_request() leaked the reply mbuf chain of a rejected (MSG_DENIED)
 * RPC.  No real nfsd rejects a client it accepted a connection from (an
 * unprivileged source port is dropped silently), so a fake server answers.
 *
 * usage: s2_203 MOUNTDIR N
 *
 * fake_server(2) answers NULL and GETATTR of the root and denies the rest.
 * The program mounts it (NFSv2, UDP, soft) on MOUNTDIR, does N lookups of
 * names that do not exist (each is one denied LOOKUP call), unmounts and
 * kills the server.  The caller compares the mbufs in use before and after.
 */
#include "s2_rpc.h"

int
main(int argc, char **argv)
{
	struct stat sb;
	char path[PATH_MAX];
	pid_t pid;
	int port, i, n, e, denied = 0, st;

	if (argc != 3)
		errx(1, "usage: s2_203 MOUNTDIR N");
	n = atoi(argv[2]);
	if ((port = fake_server(2, &pid)) == -1) {
		s1chk("1.203", "SKIP", "fake server: %s", strerror(errno));
		return 0;
	}
	if ((e = fake_mount(argv[1], port)) != 0) {
		s1chk("1.203", "SKIP", "mount of the fake server failed: %s", strerror(e));
		kill(pid, SIGKILL);
		return 0;
	}
	for (i = 0; i < n; i++) {
		snprintf(path, sizeof path, "%s/f%d", argv[1], i);
		st = stat(path, &sb);
		if (st == -1 && errno == EACCES)
			denied++;
		if (i < 2)
			s1info("stat %s: %s", path, st == -1 ? strerror(errno) : "ok");
	}
	s1info("%d of %d lookups were answered with MSG_DENIED (EACCES)", denied, n);
	if (denied < n / 2)
		s1chk("1.203", "SKIP", "only %d of %d lookups were denied", denied, n);
	if (unmount(argv[1], MNT_FORCE) == -1)
		s1info("unmount: %s", strerror(errno));
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
	return 0;
}
