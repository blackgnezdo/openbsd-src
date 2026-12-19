/*
 * 1.139: msync(MS_INVALIDATE) must refuse a range containing a wired
 * mapping with EBUSY instead of freeing its pages.
 *
 * usage: s1_139 FILE
 *
 * Two shared file pages; the first is mlock()ed.
 *   msync(page 0, MS_SYNC|MS_INVALIDATE): stock 0, patched EBUSY
 *   msync(page 1, MS_SYNC|MS_INVALIDATE): 0 on both (control)
 */
#include "s1_common.h"

int
main(int argc, char **argv)
{
	long ps = sysconf(_SC_PAGESIZE);
	char *p;
	int fd, r0, e0, r1, e1;

	if (argc != 2)
		errx(1, "usage: s1_139 FILE");
	if ((fd = open(argv[1], O_RDWR | O_CREAT | O_TRUNC, 0600)) == -1 ||
	    ftruncate(fd, 2 * ps) == -1) {
		s1chk("1.139", "SKIP", "file: %s", strerror(errno));
		return 0;
	}
	p = mmap(NULL, 2 * ps, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) {
		s1chk("1.139", "SKIP", "mmap: %s", strerror(errno));
		return 0;
	}
	memset(p, 0x5a, 2 * ps);
	if (mlock(p, ps) == -1) {
		s1chk("1.139", "SKIP", "mlock: %s", strerror(errno));
		return 0;
	}
	r1 = msync(p + ps, ps, MS_SYNC | MS_INVALIDATE);
	e1 = errno;
	r0 = msync(p, ps, MS_SYNC | MS_INVALIDATE);
	e0 = errno;
	munlock(p, ps);
	s1info("msync wired page: %d (%s); msync unwired page: %d (%s)",
	    r0, r0 ? strerror(e0) : "ok", r1, r1 ? strerror(e1) : "ok");
	if (r1 != 0)
		s1chk("1.139", "SKIP", "control msync of the unwired page failed: %s",
		    strerror(e1));
	else if (r0 == -1 && e0 == EBUSY)
		s1chk("1.139", "OK", "msync(MS_INVALIDATE) of a wired page returned EBUSY");
	else if (r0 == 0)
		s1chk("1.139", "BUG", "msync(MS_INVALIDATE) of a wired page returned 0");
	else
		s1chk("1.139", "SKIP", "msync: %s", strerror(e0));
	unlink(argv[1]);
	return 0;
}
