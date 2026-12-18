/*
 * 1.88: a fault in an already wired mapping must not take another wire
 * reference when the PTE already maps the same page.
 *
 * usage: s1_188
 *
 * 128 anonymous pages are touched and mlock()ed.  mprotect(PROT_READ) then
 * mprotect(PROT_READ|PROT_WRITE) leaves read-only PTEs, so writing every page
 * takes one protection fault per page inside the wired entry.  munlock()
 * drops one reference per page through the PTE.  uvmexp.wired is sampled
 * before mlock, after mlock and after munlock (pages still mapped).
 *   stock: every fault wired the page again, so wired stays about +128
 *   patched: back to the starting value
 * (The review's mlock+fork+write scenario cannot leak: uvm_mapent_forkcopy
 * resolves copy-on-write for a wired parent entry with amap_cow_now.)
 */
#include "s1_common.h"
#include <uvm/uvmexp.h>

#define NPG	128

static int
wired(void)
{
	struct uvmexp ue;
	int mib[2] = { CTL_VM, VM_UVMEXP };
	size_t len = sizeof ue;

	if (sysctl(mib, 2, &ue, &len, NULL, 0) == -1)
		err(1, "sysctl vm.uvmexp");
	return ue.wired;
}

int
main(void)
{
	long ps = sysconf(_SC_PAGESIZE);
	size_t len = NPG * ps;
	char *p;
	int w0, w1, w2, i, rep;

	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE,
	    -1, 0);
	if (p == MAP_FAILED) {
		s1chk("1.88", "SKIP", "mmap: %s", strerror(errno));
		return 0;
	}
	for (i = 0; i < NPG; i++)
		p[i * ps] = 1;
	sleep(1);
	w0 = wired();
	if (mlock(p, len) == -1) {
		s1chk("1.88", "SKIP", "mlock: %s", strerror(errno));
		return 0;
	}
	w1 = wired();
	for (rep = 0; rep < 2; rep++) {
		if (mprotect(p, len, PROT_READ) == -1 ||
		    mprotect(p, len, PROT_READ | PROT_WRITE) == -1) {
			s1chk("1.88", "SKIP", "mprotect: %s", strerror(errno));
			return 0;
		}
		for (i = 0; i < NPG; i++)
			p[i * ps] = 2 + rep;
	}
	if (munlock(p, len) == -1) {
		s1chk("1.88", "SKIP", "munlock: %s", strerror(errno));
		return 0;
	}
	w2 = wired();
	s1info("uvmexp.wired: before mlock %d, after mlock %d, after munlock %d (%d pages)",
	    w0, w1, w2, NPG);
	munmap(p, len);
	if (w1 - w0 < NPG * 3 / 4)
		s1chk("1.88", "SKIP", "mlock wired only %d of %d pages", w1 - w0, NPG);
	else if (w2 - w0 >= NPG * 3 / 4)
		s1chk("1.88", "BUG", "after munlock %d of %d pages stay wired (wire references leaked by faults in the wired entry)",
		    w2 - w0, NPG);
	else if (w2 - w0 <= NPG / 4)
		s1chk("1.88", "OK", "after munlock wired is back to the start (+%d of %d pages)",
		    w2 - w0, NPG);
	else
		s1chk("1.88", "SKIP", "wired count noisy: +%d of %d pages", w2 - w0, NPG);
	return 0;
}
