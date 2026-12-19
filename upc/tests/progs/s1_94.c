/*
 * 1.94: dt static probes vfs:bufcache_take and vfs:bufcache_rel must declare
 * the two arguments their tracepoints pass.
 *
 * usage: s1_94
 *
 * DTIOCGPLIST on /dev/dt lists every probe with dtpi_nargs.
 *   stock: 3 arguments (a third is read from nothing)
 *   patched: 2
 */
#include "s1_common.h"
#include <dev/dt/dtvar.h>

int
main(void)
{
	struct dtioc_probe dtpr;
	struct dtioc_probe_info *p;
	size_t i, n;
	int fd, found = 0, bad = 0;
	char detail[256] = "";

	if ((fd = open("/dev/dt", O_RDONLY)) == -1) {
		s1chk("1.94", "SKIP", "open /dev/dt: %s", strerror(errno));
		return 0;
	}
	memset(&dtpr, 0, sizeof dtpr);
	if (ioctl(fd, DTIOCGPLIST, &dtpr) == -1) {
		s1chk("1.94", "SKIP", "DTIOCGPLIST size: %s", strerror(errno));
		return 0;
	}
	n = dtpr.dtpr_size / sizeof(*p);
	if ((p = calloc(n ? n : 1, sizeof(*p))) == NULL)
		err(1, "calloc");
	dtpr.dtpr_probes = p;
	if (ioctl(fd, DTIOCGPLIST, &dtpr) == -1) {
		s1chk("1.94", "SKIP", "DTIOCGPLIST: %s", strerror(errno));
		return 0;
	}
	for (i = 0; i < n; i++) {
		if (strcmp(p[i].dtpi_func, "vfs") != 0 ||
		    strncmp(p[i].dtpi_name, "bufcache_", 9) != 0)
			continue;
		found++;
		if (p[i].dtpi_nargs != 2)
			bad++;
		snprintf(detail + strlen(detail), sizeof detail - strlen(detail),
		    "%s:%s:%s has %d args; ", p[i].dtpi_prov, p[i].dtpi_func,
		    p[i].dtpi_name, p[i].dtpi_nargs);
	}
	s1info("%zu probes listed; %s", n, detail);
	if (found != 2)
		s1chk("1.94", "SKIP", "found %d bufcache probes (%s)", found, detail);
	else if (bad)
		s1chk("1.94", "BUG", "%s", detail);
	else
		s1chk("1.94", "OK", "%s", detail);
	return 0;
}
