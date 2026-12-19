/*
 * nfs/s1_1_147_inprog_leak: requests that nfssvc_nfsd() abandons while
 * their cache entry is RC_INPROG must not use up the duplicate cache
 * (patch 1.147, review concern).
 *
 * nfs_srvcache.c is included; desirednfsrvcache is 3 (stands for 2048),
 * 4 hash chains.  The nfsd loop of sys/nfs/nfs_syscalls.c is modelled
 * at its calls into the cache, for UDP (nd_nam2 set): getcache returns
 * RC_DOIT; then the request either completes with nfsrv_updatecache
 * (the normal path), or is dropped without it because the source port is
 * not a reserved one (nfs_syscalls.c, "nfssvc_checknam(nd->nd_nam) ==
 * -1": m_freem and break), or its procedure returned mreq == NULL (the
 * "if (mreq == NULL)" branch: m_freem and break).  Three requests with
 * distinct xids x0, x0+1, x0+2 and arbitrary addresses and procedures are
 * served with an arbitrary one of these outcomes each; every nfsd is
 * then idle (nothing is running).  Then a fresh request (xid x0+3, from
 * a reserved port) arrives.
 * Property: the fresh request gets RC_DOIT (the server keeps serving UDP
 * when no request is in progress).  The entries of the abandoned
 * requests are RC_INPROG forever; the patch recycles only RC_DONE
 * entries, so once the cache is full of them every new request is
 * RC_DROPIT until the last nfsd exits (nfsrv_cleancache).
 * The first-request-fails-to-allocate path (RC_DROPIT from kmalloc) is
 * left out by returning: the property is about a full cache.
 * With the fixup in nfs_syscalls.c (both abandon exits call
 * nfsrv_updatecache(nd, 0, NULL)) the model mirrors that and is VERIFIED;
 * without it, VIOLATED.
 * Not covered: the real nfssvc_nfsd (it is replaced by the model above
 * of its three outcomes); TCP; retransmissions of an abandoned xid.
 */
#include "cbmc_harness.h"
#include "nfs_srvcache.c"

struct nfsstats nfsstats;
const int nfsv2_procid[NFS_NPROCS];

static struct nfsrvhash g_hash[4];

void *
model_kmalloc(size_t size, int type, int flags)
{
	__CPROVER_assert(size == sizeof(struct nfsrvcache), "kmalloc: an nfsrvcache");
	if ((flags & M_NOWAIT) && nondet_int())
		return (NULL);
	return (CBMC_NEW(struct nfsrvcache));
}

uint64_t
model_siphash(const SIPHASH_KEY *key, int rc, int rf, const void *src,
    size_t len)
{
	return (*(const u_int32_t *)src);
}

int
model_netaddr_match(int family, union nethostaddr *haddr, struct mbuf *nam)
{
	struct sockaddr_in *sin = mtod(nam, struct sockaddr_in *);

	return (family == AF_INET && sin->sin_family == AF_INET &&
	    haddr->had_inetaddr == sin->sin_addr.s_addr);
}

#define NREQ 5
static struct nfsrv_descript g_nd[NREQ];
static struct mbuf g_nam[NREQ], g_nam2;
static struct sockaddr_in g_sin[NREQ];

static void
mkreq(int i, u_int32_t xid, u_int32_t addr, unsigned int proc)
{
	g_sin[i].sin_family = AF_INET;
	g_sin[i].sin_addr.s_addr = addr;
	g_nam[i].m_data = (caddr_t)&g_sin[i];
	g_nd[i].nd_nam = &g_nam[i];
	g_nd[i].nd_nam2 = &g_nam2;
	g_nd[i].nd_retxid = xid;
	g_nd[i].nd_procnum = proc;
	g_nd[i].nd_flag = nondet_int() ? ND_NFSV3 : 0;
}

int
main(void)
{
	struct mbuf *rep = NULL;
	u_int32_t x0;
	int i, r, mode;

	desirednfsrvcache = 3;
	nfsrvhashtbl = g_hash;
	nfsrvhash = 3;

	x0 = nondet_uint();
	for (i = 0; i < 3; i++) {
		mkreq(i, x0 + i, nondet_uint(), 1 + nondet_uint() % (NFS_NPROCS - 1));
		r = nfsrv_getcache(&g_nd[i], NULL, &rep);
		if (r != RC_DOIT)
			return (0);	/* kmalloc failed: not a full cache */
		mode = nondet_int() % 3;
		if (mode == 0)
			nfsrv_updatecache(&g_nd[i], nondet_int(), NULL);
		else {
			/*
			 * mode 1: nfssvc_checknam() == -1, dropped;
			 * mode 2: procedure returned mreq == NULL.
			 * With the 1.147 fixup both exits release the entry
			 * with nfsrv_updatecache(nd, 0, NULL); before it they
			 * did not call the cache at all (VIOLATED then).
			 */
			nfsrv_updatecache(&g_nd[i], 0, NULL);
		}
	}

	mkreq(3, x0 + 3, nondet_uint(), 1 + nondet_uint() % (NFS_NPROCS - 1));
	r = nfsrv_getcache(&g_nd[3], NULL, &rep);
	__CPROVER_assert(r == RC_DOIT || r == RC_REPLY,
	    "nfs cache: an idle server still serves a new request");
	return (0);
}
