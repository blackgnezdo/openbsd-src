/*
 * Harness (series1 1.25): nfsrv_errmap() of sys/nfs/nfs_subs.c
 * (#included) for an NFSv3 request with an arbitrary procedure number
 * 0..NFSPROC_COMMIT and an arbitrary local errno / error value.
 * Properties:
 *  - the result is always an error the RFC1813 list of that procedure
 *    allows (member of nfsrv_v3errmap[proc], which is what the client
 *    may legally be sent);
 *  - SETATTR failing with EFTYPE or EFBIG is reported as NFSERR_INVAL,
 *    REMOVE/RMDIR/RENAME failing with EPERM as NFSERR_ACCES (not NFSERR_IO).
 * Model: nothing stubbed; the function and its tables are the kernel's.
 */
#include "cbmc_harness.h"
#include "nfs_subs.c"

int
main(void)
{
	struct nfsrv_descript nd;
	int err, proc, res, i, member;
	const short *l;

	proc = nondet_int();
	err = nondet_int();
	__CPROVER_assert(1, "anchor");
	if (proc < 0 || proc > NFSPROC_COMMIT)
		return (0);	/* caller range: nd_procnum <= COMMIT branch */
	nd.nd_flag = ND_NFSV3 | (nondet_int() & ~ND_NFSV3);
	nd.nd_procnum = proc;

	res = nfsrv_errmap(&nd, err);

	l = nfsrv_v3errmap[proc];
	member = 0;
	for (i = 0; i < 40 && l[i] != 0; i++)
		if (i > 0 && l[i] == res)
			member = 1;
	/* the default (first entry) is also a legal reply */
	if (res == l[0])
		member = 1;
	__CPROVER_assert(member, "nfsrv_errmap: result is in the procedure's NFSv3 list");

	if (proc == NFSPROC_SETATTR && (err == EFTYPE || err == EFBIG))
		__CPROVER_assert(res == NFSERR_INVAL,
		    "nfsrv_errmap: SETATTR EFTYPE/EFBIG gives NFSERR_INVAL");
	if (err == EPERM && (proc == NFSPROC_REMOVE ||
	    proc == NFSPROC_RMDIR || proc == NFSPROC_RENAME))
		__CPROVER_assert(res == NFSERR_ACCES,
		    "nfsrv_errmap: REMOVE/RMDIR/RENAME EPERM gives NFSERR_ACCES");
	return (0);
}
