/*
 * uvmx: print the UPC refault counters from sysctl vm.uvmexp, using the
 * kernel tree's struct uvmexp (uvmexp_upc.h; the guest's vmstat is older).
 * Output: "bias=N filerefaults=N fileevictions=N swpginuse=N swpages=N"
 */
#include <sys/types.h>
#include <sys/sysctl.h>
#include <err.h>
#include <stdio.h>
#include <string.h>
#include "uvmexp_upc.h"

int
main(void)
{
	struct uvmexp_upc u;
	int mib[2] = { CTL_VM, VM_UVMEXP };
	size_t len = sizeof(u);

	memset(&u, 0, sizeof(u));
	if (sysctl(mib, 2, &u, &len, NULL, 0) == -1)
		err(1, "sysctl vm.uvmexp");
	if (len != sizeof(u))
		warnx("size mismatch: kernel %zu, header %zu", len, sizeof(u));
	printf("bias=%d filerefaults=%llu fileevictions=%llu swpginuse=%d swpages=%d\n",
	    u.refaultbias, (unsigned long long)u.filerefaults,
	    (unsigned long long)u.fileevictions, u.swpginuse, u.swpages);
	return 0;
}
