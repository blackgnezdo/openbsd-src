/*
 * 1.06: ffs_truncate() returned the result of vinvalbuf() instead of the
 * first error, so a truncate whose inode update failed reported success.
 *
 * usage: s2_106 FILE      (an existing file with data, on an FFS whose
 *                          device now fails every write: werr_on all)
 *
 * ftruncate(fd, 0): the synchronous UFS_UPDATE() in ffs_truncate() fails.
 *   stock:   returns 0 (the error was overwritten by vinvalbuf())
 *   patched: returns the write error
 */
#include "s1_common.h"

int
main(int argc, char **argv)
{
	int fd, r, e;

	if (argc != 2)
		errx(1, "usage: s2_106 FILE");
	if ((fd = open(argv[1], O_RDWR)) == -1) {
		s1chk("1.06", "SKIP", "open: %s", strerror(errno));
		return 0;
	}
	errno = 0;
	r = ftruncate(fd, 0);
	e = errno;
	s1info("ftruncate(fd, 0) returned %d (%s)", r, r ? strerror(e) : "ok");
	if (r == 0)
		s1chk("1.06", "BUG", "ftruncate reported success although the inode could not be written");
	else
		s1chk("1.06", "OK", "ftruncate failed: %s", strerror(e));
	close(fd);
	return 0;
}
