/*
 * 1.188: a failed NFS mount (the GETATTR of the root fails after nfs_nget
 * succeeded) freed the mount point data while a root vnode, the rtimeout
 * timer and the mount's vnode list still pointed at it.
 *
 * usage: s2_188 MOUNTDIR N
 *
 * fake_server(1) denies every call but NULL, so each mount(2) fails in
 * mountnfs() right after the root GETATTR.  N attempts are made.  Stock:
 * use after free (panic or pool corruption, shortly after; the caller then
 * recycles vnodes and waits for the timers).  Patched: EACCES every time.
 */
#include "s2_rpc.h"

int
main(int argc, char **argv)
{
	pid_t pid;
	int port, i, n, e, refused = 0, other = 0, last = 0;

	if (argc != 3)
		errx(1, "usage: s2_188 MOUNTDIR N");
	n = atoi(argv[2]);
	if ((port = fake_server(1, &pid)) == -1) {
		s1chk("1.188", "SKIP", "fake server: %s", strerror(errno));
		return 0;
	}
	for (i = 0; i < n; i++) {
		e = fake_mount(argv[1], port);
		if (e == 0) {
			s1chk("1.188", "SKIP", "the fake mount succeeded");
			unmount(argv[1], MNT_FORCE);
			break;
		}
		if (e == EACCES)
			refused++;
		else {
			other++;
			last = e;
		}
		usleep(20000);
	}
	s1info("%d mounts refused with EACCES, %d with another error (%s)",
	    refused, other, other ? strerror(last) : "none");
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
	if (refused == 0)
		s1chk("1.188", "SKIP", "no mount reached the failing GETATTR");
	return 0;
}
