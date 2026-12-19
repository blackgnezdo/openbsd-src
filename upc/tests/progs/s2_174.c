/*
 * 1.174: uvn_flush() marked pages clean after a failed pageout.
 *
 * usage: s2_174 FILE      (on an FFS)
 *
 * Two pages of a MAP_SHARED mapping are dirtied and RLIMIT_FSIZE is set to 0,
 * so that every VOP_WRITE of the pageout fails with EFBIG (a real error, not
 * the short write of 1.173).  msync(MS_SYNC) fails.  Then the limit is
 * restored and msync(MS_SYNC|MS_INVALIDATE) is called: if the pages are
 * still dirty they are written, if they were marked clean the invalidation
 * drops the data.  The file is then read back.
 *   stock:   data lost (zeros)
 *   patched: data on disk
 */
#include "s1_common.h"

int
main(int argc, char **argv)
{
	long ps = sysconf(_SC_PAGESIZE);
	size_t len = 2 * ps;
	struct rlimit rl, orl;
	char *p, *buf;
	int fd, fd2, r, e, r2, lost = 0, i;

	if (argc != 2)
		errx(1, "usage: s2_174 FILE");
	signal(SIGXFSZ, SIG_IGN);
	if ((fd = open(argv[1], O_RDWR | O_CREAT | O_TRUNC, 0600)) == -1 ||
	    ftruncate(fd, len) == -1 || fsync(fd) == -1) {
		s1chk("1.174", "SKIP", "file: %s", strerror(errno));
		return 0;
	}
	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) {
		s1chk("1.174", "SKIP", "mmap: %s", strerror(errno));
		return 0;
	}
	memset(p, 0x5a, len);
	if (getrlimit(RLIMIT_FSIZE, &orl) == -1)
		err(1, "getrlimit");
	rl = orl;
	rl.rlim_cur = 0;
	if (setrlimit(RLIMIT_FSIZE, &rl) == -1) {
		s1chk("1.174", "SKIP", "setrlimit: %s", strerror(errno));
		return 0;
	}
	errno = 0;
	r = msync(p, len, MS_SYNC);
	e = errno;
	setrlimit(RLIMIT_FSIZE, &orl);
	r2 = msync(p, len, MS_SYNC | MS_INVALIDATE);
	if ((fd2 = open(argv[1], O_RDONLY)) != -1 &&
	    (buf = malloc(len)) != NULL &&
	    pread(fd2, buf, len, 0) == (ssize_t)len) {
		for (i = 0; i < 2; i++)
			if (buf[i * ps] != 0x5a)
				lost++;
	} else
		lost = -1;
	s1info("msync under the limit: %d (%s); second msync: %d; pages with lost data: %d",
	    r, r ? strerror(e) : "ok", r2, lost);
	if (lost > 0)
		s1chk("1.174", "BUG", "%d of 2 pages lost their data after a failed pageout (msync returned %d)", lost, r);
	else if (lost == 0)
		s1chk("1.174", "OK", "failed pageout kept the pages dirty, data written by the second msync (first msync: %s)",
		    r ? strerror(e) : "0");
	else
		s1chk("1.174", "SKIP", "could not read the file back");
	unlink(argv[1]);
	return 0;
}
