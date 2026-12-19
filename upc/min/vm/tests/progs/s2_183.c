/*
 * 1.183: ffs_update() left IN_MODIFIED clear after a failed synchronous
 * inode write, so the change was never written again.
 *
 * usage: s2_183 FILE      (a mode 0644 file on an FFS whose device fails
 *                          every write)
 *
 * fchmod(fd, 0600); fsync(fd) must fail (that is the injected error); the
 * program exits.  The caller then lets writes work again, syncs, remounts
 * and looks at the mode: 0600 = the update was retried (patched), 0644 =
 * lost (stock).  Prints INFO only; the verdict is the caller's.
 */
#include "s1_common.h"

int
main(int argc, char **argv)
{
	int fd, r;

	if (argc != 2)
		errx(1, "usage: s2_183 FILE");
	if ((fd = open(argv[1], O_RDWR)) == -1)
		err(1, "open %s", argv[1]);
	if (fchmod(fd, 0600) == -1)
		err(1, "fchmod");
	errno = 0;
	r = fsync(fd);
	s1info("fsync after fchmod returned %d (%s)", r, r ? strerror(errno) : "ok");
	close(fd);
	return r == 0;
}
