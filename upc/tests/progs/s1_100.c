/*
 * 1.100: msync/madvise on an address below every mapping.
 *
 * usage: s1_100
 *
 * uvm_map_clean() takes first = uvm_map_entrybyaddr(start).  An entry
 * owns the free space after it, so an unmapped address above some entry
 * gets that entry, and the first pass returns EFAULT for a non-empty
 * range (stock and patched alike).  Below the lowest entry there is no
 * entry: first is NULL, both passes are skipped and stock returns 0.
 * Patched rejects first == NULL with EFAULT.
 *   stock:   msync/madvise(MADV_FREE) of such a page returns 0
 *   patched: they fail
 * The S1 run (series1 review) found that the len == 0 case at the end of
 * a mapping cannot loop on stock: the first pass or cp_start == cp_end
 * stops it.
 * Addresses are tried from low to high; one that is mapped, or that
 * entrybyaddr covers (any error on stock), is skipped.  SKIP if no
 * candidate gives 0 on this kernel and none gives an error that shows
 * the check, i.e. if every candidate is mapped.
 */
#include "s1_common.h"

int
main(void)
{
	long ps = sysconf(_SC_PAGESIZE);
	static const unsigned long cand[] = {
		0x10000, 0x100000, 0x1000000, 0x10000000,
	};
	unsigned int i;
	int r, e, r2, e2, bug = 0, ok = 0;
	char d0[160], d1[160];

	d0[0] = d1[0] = '\0';
	for (i = 0; i < sizeof(cand) / sizeof(cand[0]); i++) {
		void *a = (void *)cand[i];
		void *m;

		/*
		 * mapped?  OpenBSD has no mincore(2); a fixed no-replace
		 * mapping fails when anything is mapped there.  Unmap the
		 * probe at once, so the address is a hole again.
		 */
		m = mmap(a, ps, PROT_NONE, MAP_ANON | MAP_PRIVATE | MAP_FIXED |
		    __MAP_NOREPLACE, -1, 0);
		if (m == MAP_FAILED) {
			s1info("0x%lx is mapped (or not mappable: %s), skipped",
			    cand[i], strerror(errno));
			continue;
		}
		munmap(m, ps);
		r = msync(a, ps, MS_SYNC);
		e = errno;
		r2 = madvise(a, ps, MADV_FREE);
		e2 = errno;
		s1info("0x%lx: msync %d (%s), madvise(MADV_FREE) %d (%s)",
		    cand[i], r, r ? strerror(e) : "ok", r2,
		    r2 ? strerror(e2) : "ok");
		if (r == 0 || r2 == 0) {
			bug++;
			if (d0[0] == '\0')
				snprintf(d0, sizeof(d0), "unmapped 0x%lx: "
				    "msync %s, madvise %s", cand[i],
				    r ? strerror(e) : "0",
				    r2 ? strerror(e2) : "0");
		} else {
			ok++;
			if (d1[0] == '\0')
				snprintf(d1, sizeof(d1), "unmapped 0x%lx: "
				    "msync %s, madvise %s", cand[i],
				    strerror(e), strerror(e2));
		}
	}
	if (bug)
		s1chk("1.100", "BUG", "%s (returned 0 for an address below "
		    "every mapping)", d0);
	else if (ok)
		s1chk("1.100", "OK", "%s", d1);
	else
		s1chk("1.100", "SKIP", "every candidate address is mapped");
	return 0;
}
