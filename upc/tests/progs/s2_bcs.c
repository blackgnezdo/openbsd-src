/*
 * Prints the buffer cache counters of sysctl vfs.generic.bcachestat on one
 * line: "pendingreads=N pendingwrites=N numreads=N numwrites=N" (1.81).
 * With an argument "pr", "pw", "nr" or "nw" prints only that number.
 */
#include "s1_common.h"
#include <sys/mount.h>

int
main(int argc, char **argv)
{
	struct bcachestats bc;
	int mib[3] = { CTL_VFS, VFS_GENERIC, VFS_BCACHESTAT };
	size_t size = sizeof bc;

	if (sysctl(mib, 3, &bc, &size, NULL, 0) == -1)
		err(1, "sysctl vfs.generic.bcachestat");
	if (argc == 2) {
		if (strcmp(argv[1], "pr") == 0)
			printf("%lld\n", (long long)bc.pendingreads);
		else if (strcmp(argv[1], "pw") == 0)
			printf("%lld\n", (long long)bc.pendingwrites);
		else if (strcmp(argv[1], "nr") == 0)
			printf("%lld\n", (long long)bc.numreads);
		else if (strcmp(argv[1], "nw") == 0)
			printf("%lld\n", (long long)bc.numwrites);
		return 0;
	}
	printf("pendingreads=%lld pendingwrites=%lld numreads=%lld numwrites=%lld\n",
	    (long long)bc.pendingreads, (long long)bc.pendingwrites,
	    (long long)bc.numreads, (long long)bc.numwrites);
	return 0;
}
