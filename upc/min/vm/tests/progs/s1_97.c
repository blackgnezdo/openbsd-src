/*
 * 1.97: filt_ufsread() on a vnode whose inode was reclaimed.
 *
 * usage: s1_97 FILE MOUNTPOINT
 *   FILE is on the FFS mounted at MOUNTPOINT.
 *
 * An EVFILT_READ knote is registered on FILE, MOUNTPOINT is unmounted with
 * umount -f (the descriptor stays open, the vnode is reclaimed and v_data is
 * NULL), and then kevent() re-adds the knote and waits.
 *   stock: filt_ufsread() runs with hint 0 and dereferences the NULL inode:
 *          kernel trap
 *   patched: the knote reports EV_EOF
 */
#include "s1_common.h"
#include <sys/event.h>

int
main(int argc, char **argv)
{
	struct kevent kev, out;
	struct timespec ts = { 3, 0 };
	char cmd[PATH_MAX + 32];
	int fd, kq, n;

	if (argc != 3)
		errx(1, "usage: s1_97 FILE MOUNTPOINT");
	if ((fd = open(argv[1], O_RDONLY)) == -1) {
		s1chk("1.97", "SKIP", "open: %s", strerror(errno));
		return 0;
	}
	if ((kq = kqueue()) == -1) {
		s1chk("1.97", "SKIP", "kqueue: %s", strerror(errno));
		return 0;
	}
	EV_SET(&kev, fd, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, NULL);
	if (kevent(kq, &kev, 1, NULL, 0, NULL) == -1) {
		s1chk("1.97", "SKIP", "kevent add: %s", strerror(errno));
		return 0;
	}
	snprintf(cmd, sizeof cmd, "umount -f %s", argv[2]);
	if (system(cmd) != 0) {
		s1chk("1.97", "SKIP", "%s failed", cmd);
		return 0;
	}
	s1info("unmounted with the knote registered; re-adding it now (stock kernel traps here)");
	n = kevent(kq, &kev, 1, &out, 1, &ts);
	s1info("kevent returned %d (flags 0x%x)", n, n > 0 ? out.flags : 0);
	if (n == -1)
		s1chk("1.97", "OK", "no trap; kevent after the forced unmount failed: %s",
		    strerror(errno));
	else
		s1chk("1.97", "OK", "no trap; kevent returned %d event%s%s", n,
		    n == 1 ? "" : "s", n > 0 && (out.flags & EV_EOF) ? " with EV_EOF" : "");
	return 0;
}
