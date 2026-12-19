/*
 * Harness (series1 1.150): nfs_sysctl() NFS_NFSSTATS of sys/nfs/nfs_vfsops.c.
 *
 * sysctl(2) hands the caller *oldlenp as the number of bytes returned.
 * Property: when the call succeeds and copied the statistics out
 * (oldp != NULL), *oldlenp is sizeof(struct nfsstats) whatever size of
 * buffer the caller offered (smaller: ENOMEM and the size needed; larger:
 * the size actually written).  oldp == NULL reports the size too.
 *
 * Model: oldp is an arbitrary non-user-dereferenced pointer (copyout is
 * the common stub: any copy may fail), *oldlenp arbitrary, newp NULL or a
 * pointer with arbitrary newlen; nfsstats is a global the harness defines
 * (nfs_subs.c is not compiled).
 * Not covered: NFS_NIOTHREADS, namelen > 1, the real user copy.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/mbuf.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/errno.h>
#include <nfs/nfsproto.h>
#include <nfs/nfs.h>
#include "cbmc_harness.h"

struct nfsstats nfsstats;

int
main(void)
{
	static int name[1] = { NFS_NFSSTATS };
	size_t oldlen = nondet_ulong();
	size_t offered = oldlen;
	void *oldp = nondet_bool() ? (void *)&oldlen : NULL;
	void *newp = nondet_bool() ? (void *)&offered : NULL;
	int error;

	error = nfs_sysctl(name, 1, oldp, &oldlen, newp, nondet_ulong(), NULL);

	if (oldp == NULL) {
		__CPROVER_assert(error == 0 && oldlen == sizeof(nfsstats),
		    "nfs_sysctl: no buffer reports the statistics size");
	} else if (offered < sizeof(nfsstats)) {
		__CPROVER_assert(error == ENOMEM && oldlen == sizeof(nfsstats),
		    "nfs_sysctl: small buffer gives ENOMEM and the size");
	} else if (error == 0) {
		__CPROVER_assert(oldlen == sizeof(nfsstats),
		    "nfs_sysctl: success reports the bytes copied out");
	}
	return (0);
}
