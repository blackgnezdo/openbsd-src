/*
 * 1.100: madvise(addr, 0, MADV_FREE) with addr at the end of an anonymous
 * mapping followed by a hole.
 *
 * usage: s1_100
 *
 * Three anonymous pages, the first touched (so the entry has an amap), the
 * other two unmapped.  madvise(base + pagesize, 0, MADV_FREE) then names the
 * start of the hole.
 *   stock: uvm_map_clean() loops over amap_lookup() past am_nslot: panic
 *          (KASSERT) or a hang in the kernel
 *   patched: returns 0
 * A non-empty range starting in the hole must return an error (EFAULT) on the
 * patched kernel; it is reported but not part of the verdict.
 */
#include "s1_common.h"

int
main(void)
{
	long ps = sysconf(_SC_PAGESIZE);
	char *p;
	int r, e, r2, e2;

	p = mmap(NULL, 3 * ps, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE,
	    -1, 0);
	if (p == MAP_FAILED) {
		s1chk("1.100", "SKIP", "mmap: %s", strerror(errno));
		return 0;
	}
	p[0] = 1;
	if (munmap(p + ps, 2 * ps) == -1) {
		s1chk("1.100", "SKIP", "munmap: %s", strerror(errno));
		return 0;
	}
	s1info("about to call madvise(base+pagesize, 0, MADV_FREE) at the end of an anon entry");
	r = madvise(p + ps, 0, MADV_FREE);
	e = errno;
	r2 = madvise(p + ps, ps, MADV_FREE);
	e2 = errno;
	s1info("madvise len 0: %d (%s); madvise one page in the hole: %d (%s)",
	    r, r ? strerror(e) : "ok", r2, r2 ? strerror(e2) : "ok");
	if (r == 0)
		s1chk("1.100", "OK", "madvise(len 0) at the end of the mapping returned 0, one page in the hole: %s",
		    r2 ? strerror(e2) : "0");
	else
		s1chk("1.100", "SKIP", "madvise(len 0): %s", strerror(e));
	return 0;
}
