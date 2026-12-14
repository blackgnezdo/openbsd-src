/*
 * vmlog: one CSV line per interval from vm.uvmexp and vfs.generic.bcachestat.
 * Same source for both kernels; build against the running kernel's headers.
 *   stock:            cc -O2 -o vmlog vmlog.c
 *   option UPC tree:  cc -O2 -DUPC_UVMEXP -o vmlog vmlog.c
 *   + obs.diff:       cc -O2 -DUPC_UVMEXP -DUPC_OBS -o vmlog vmlog.c
 * usage: vmlog [interval_seconds [disk ...]]   (default 1, no disks)
 *   e.g. vmlog 1 sd0 sd1: per-disk cumulative rxfer,wxfer,rbytes,wbytes
 *   (hw.diskstats) are appended for each named disk, in that order.
 * Counters (pd*, pgswapout, filereclaimed) are cumulative; diff in analysis.
 */
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/mount.h>
#include <sys/time.h>
#include <sys/disk.h>
#include <uvm/uvmexp.h>

#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int
main(int argc, char *argv[])
{
	struct uvmexp u;
	struct bcachestats bc;
	struct timespec ts;
	int um[2] = { CTL_VM, VM_UVMEXP };
	int bm[3] = { CTL_VFS, VFS_GENERIC, VFS_BCACHESTAT };
	int dm[2] = { CTL_HW, HW_DISKSTATS };
	struct diskstats *ds = NULL;
	size_t len, dslen = 0;
	unsigned int ival = argc > 1 ? strtoul(argv[1], NULL, 10) : 1;
	int i, j, ndisk = argc > 2 ? argc - 2 : 0;
	char **disk = argv + 2;

	setvbuf(stdout, NULL, _IOLBF, 0);
	printf("t,free,active,inactive,paging,wired,freemin,freetarg,inactarg,"
	    "swpages,swpginuse,swpgonly,pgswapout,pdpageouts,pdfreed,pdscans,"
	    "pdanscan,pdobscan,pdwoke,pdrevs,pdreact,pddeact,"
	    "bufpages,bufdirty,bufclean"
#ifdef UPC_UVMEXP
	    ",filepages,filedirty,filewriteback,filereclaimed,anonpages,"
	    "vnodepages,vtextpages,refaultbias"
#endif
#ifdef UPC_OBS
	    ",pdfilefreed,pdpolicyskips,pdrelaxed"
#endif
	    ",pageins");
	for (i = 0; i < ndisk; i++)
		printf(",%s_rxfer,%s_wxfer,%s_rbytes,%s_wbytes",
		    disk[i], disk[i], disk[i], disk[i]);
	printf("\n");
	for (;;) {
		len = sizeof(u);
		if (sysctl(um, 2, &u, &len, NULL, 0) == -1)
			err(1, "vm.uvmexp");
		if (len != sizeof(u))
			errx(1, "vm.uvmexp size %zu, header %zu: wrong -D flags"
			    " or headers", len, sizeof(u));
		len = sizeof(bc);
		if (sysctl(bm, 3, &bc, &len, NULL, 0) == -1)
			err(1, "vfs.generic.bcachestat");
		clock_gettime(CLOCK_MONOTONIC, &ts);
		printf("%lld.%03ld,%d,%d,%d,%d,%d,%d,%d,%d,"
		    "%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,"
		    "%lld,%lld,%lld",
		    (long long)ts.tv_sec, ts.tv_nsec / 1000000,
		    u.free, u.active, u.inactive, u.paging, u.wired,
		    u.freemin, u.freetarg, u.inactarg,
		    u.swpages, u.swpginuse, u.swpgonly, u.pgswapout,
		    u.pdpageouts, u.pdfreed, u.pdscans, u.pdanscan, u.pdobscan,
		    u.pdwoke, u.pdrevs, u.pdreact, u.pddeact,
		    (long long)bc.numbufpages, (long long)bc.numdirtypages,
		    (long long)bc.numcleanpages);
#ifdef UPC_UVMEXP
		printf(",%d,%d,%d,%d,%d,%d,%d,%d",
		    u.filepages, u.filedirtypages, u.filewriteback,
		    u.filereclaimed, u.anonpages, u.vnodepages, u.vtextpages,
		    u.refaultbias);
#endif
#ifdef UPC_OBS
		printf(",%d,%d,%d", u.pdfilefreed, u.pdpolicyskips,
		    u.pdrelaxed);
#endif
		printf(",%d", u.pageins);
		if (ndisk > 0) {
			if (sysctl(dm, 2, NULL, &len, NULL, 0) == -1)
				err(1, "hw.diskstats size");
			if (len > dslen) {
				if ((ds = realloc(ds, len)) == NULL)
					err(1, NULL);
				dslen = len;
			}
			len = dslen;
			if (sysctl(dm, 2, ds, &len, NULL, 0) == -1)
				err(1, "hw.diskstats");
		}
		for (i = 0; i < ndisk; i++) {
			for (j = 0; j < (int)(len / sizeof(*ds)); j++)
				if (strcmp(ds[j].ds_name, disk[i]) == 0)
					break;
			if (j == (int)(len / sizeof(*ds)))
				errx(1, "no disk %s in hw.diskstats", disk[i]);
			printf(",%llu,%llu,%llu,%llu",
			    (unsigned long long)ds[j].ds_rxfer,
			    (unsigned long long)ds[j].ds_wxfer,
			    (unsigned long long)ds[j].ds_rbytes,
			    (unsigned long long)ds[j].ds_wbytes);
		}
		printf("\n");
		sleep(ival);
	}
}
