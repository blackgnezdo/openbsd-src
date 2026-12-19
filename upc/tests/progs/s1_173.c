/*
 * 1.173: uvn_io() accepted a VOP_WRITE that returned 0 with bytes left over.
 *
 * usage: s1_173 FILE      (on an FFS filesystem)
 *
 * A 4 page file is mapped MAP_SHARED and every page dirtied.  RLIMIT_FSIZE is
 * lowered to one page, so ffs_write() clips the single 4 page cluster write
 * and returns 0 with uio_resid != 0.
 *   stock: msync(MS_SYNC) returns 0 and the pages are marked clean; after the
 *          limit is restored, msync(MS_INVALIDATE) drops them and the data
 *          of pages 1..3 is gone (re-read from disk shows zeros)
 *   patched: msync returns an error and the pages stay dirty
 */
#include "s1_common.h"

int
main(int argc, char **argv)
{
	long ps = sysconf(_SC_PAGESIZE);
	size_t len = 4 * ps;
	struct rlimit rl, orl;
	char *p, *buf;
	int fd, fd2, r, e, r2, lost = 0, i;

	if (argc != 2)
		errx(1, "usage: s1_173 FILE");
	signal(SIGXFSZ, SIG_IGN);
	if ((fd = open(argv[1], O_RDWR | O_CREAT | O_TRUNC, 0600)) == -1 ||
	    ftruncate(fd, len) == -1 || fsync(fd) == -1) {
		s1chk("1.173", "SKIP", "file: %s", strerror(errno));
		return 0;
	}
	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) {
		s1chk("1.173", "SKIP", "mmap: %s", strerror(errno));
		return 0;
	}
	memset(p, 0x5a, len);
	if (getrlimit(RLIMIT_FSIZE, &orl) == -1)
		err(1, "getrlimit");
	rl = orl;
	rl.rlim_cur = ps;
	if (setrlimit(RLIMIT_FSIZE, &rl) == -1) {
		s1chk("1.173", "SKIP", "setrlimit: %s", strerror(errno));
		return 0;
	}
	r = msync(p, len, MS_SYNC);
	e = errno;
	setrlimit(RLIMIT_FSIZE, &orl);
	r2 = msync(p, len, MS_SYNC | MS_INVALIDATE);
	if ((fd2 = open(argv[1], O_RDONLY)) != -1 &&
	    (buf = malloc(len)) != NULL &&
	    pread(fd2, buf, len, 0) == (ssize_t)len) {
		for (i = 1; i < 4; i++)
			if (buf[i * ps] != 0x5a)
				lost++;
	} else
		lost = -1;
	s1info("msync under the limit: %d (%s); second msync(MS_INVALIDATE): %d; pages 1..3 with lost data: %d",
	    r, r ? strerror(e) : "ok", r2, lost);
	if (r == 0)
		s1chk("1.173", "BUG", "msync returned 0 after a short vnode write (pages 1..3 lost: %d)",
		    lost);
	else
		s1chk("1.173", "OK", "msync reported the short write (%s), pages 1..3 lost: %d",
		    strerror(e), lost);
	unlink(argv[1]);
	return 0;
}
