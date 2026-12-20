/*
 * 1.87: blocks must stay allocated when the inode update that removes their
 * pointers failed.
 *
 * usage: s3_87 FILE   FILE has 40 blocks (indirect block used), its FFS is
 *                     on a vnd whose writes all fail (werr_on all)
 *
 * ftruncate(fd, 0): the synchronous UFS_UPDATE fails.
 *   stock:   ffs_truncate() frees the direct and indirect blocks anyway:
 *            free space (statfs) grows by about the size of the file and the
 *            old pointers may still be on disk (two owners after reuse)
 *   patched: nothing is returned to the free map (and the fs is marked
 *            unclean for fsck)
 */
#include "s1_common.h"
#include <sys/mount.h>

int
main(int argc, char **argv)
{
	struct statfs a, b;
	long long gain;
	int fd, r, e;

	if (argc != 2)
		errx(1, "usage: s3_87 FILE");
	if ((fd = open(argv[1], O_RDWR)) == -1) {
		s1chk("1.87", "SKIP", "open: %s", strerror(errno));
		return 0;
	}
	if (fstatfs(fd, &a) == -1) {
		s1chk("1.87", "SKIP", "fstatfs: %s", strerror(errno));
		return 0;
	}
	errno = 0;
	r = ftruncate(fd, 0);
	e = errno;
	if (fstatfs(fd, &b) == -1) {
		s1chk("1.87", "SKIP", "fstatfs: %s", strerror(errno));
		return 0;
	}
	gain = ((long long)b.f_bfree - (long long)a.f_bfree) * (long long)b.f_bsize;
	s1info("ftruncate(fd, 0) -> %d (%s); free space %lld -> %lld bytes (+%lld)",
	    r, r ? strerror(e) : "ok", (long long)a.f_bfree * a.f_bsize,
	    (long long)b.f_bfree * b.f_bsize, gain);
	if (gain >= 64 * 1024)
		s1chk("1.87", "BUG", "free space grew by %lld bytes although the inode update failed: the blocks were freed under pointers still on disk",
		    gain);
	else if (gain <= 8192)
		s1chk("1.87", "OK", "free space changed by %lld bytes only: blocks retained after the failed inode update", gain);
	else
		s1chk("1.87", "SKIP", "free space grew by %lld bytes: neither the whole file nor nothing", gain);
	return 0;
}
