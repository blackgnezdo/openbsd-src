/*
 * nfs/s1_1_147_inprog_recycle: nfsrv_getcache()/nfsrv_updatecache() of
 * sys/nfs/nfs_srvcache.c (patch 1.147) never recycle the entry of a
 * request whose procedure is still running.
 *
 * nfs_srvcache.c is included.  desirednfsrvcache is 3 (stands for 2048),
 * the hash table has 4 chains.  Scenario, as the nfsd loop of
 * nfs_syscalls.c drives the functions for UDP (nd_nam2 set):
 *  1. request A (arbitrary xid, address, procedure) gets RC_DOIT and its
 *     procedure starts: its entry is RC_INPROG and unlocked;
 *  2. three other requests with arbitrary xids, addresses and procedures
 *     arrive one after the other; each that gets RC_DOIT completes with
 *     nfsrv_updatecache (arbitrary repvalid/NFSv3 flag);
 *  3. A's client retransmits it while the procedure still runs.
 * Properties: the retransmission is RC_DROPIT (it is not executed a
 * second time), and when A's procedure then completes, the update finds
 * A's own entry and leaves it RC_DONE with a hash entry.
 * Models: kmalloc returns typed nfsrvcache objects and fails for
 * M_NOWAIT; SipHash returns the xid (deterministic, the key is
 * irrelevant); netaddr_match compares the family and the IPv4 address;
 * m_copym, m_freem, m_free, nfs_rephead, wakeup, tsleep_nsec have no
 * body (arbitrary results, no side effects; no mbuf is dereferenced).
 * Not covered: TCP (no cache), non-IPv4 addresses (m_copym of the
 * address), concurrent nfsd (the lock/WANTED handshake), 2048 entries
 * (a smaller cache runs the same code), the replay of cached replies
 * beyond what step 2 produces.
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
	struct nfsrvcache *rp;
	u_int32_t xa;
	int i, r;

	desirednfsrvcache = 3;
	nfsrvhashtbl = g_hash;
	nfsrvhash = 3;

	xa = nondet_uint();
	mkreq(0, xa, nondet_uint(), nondet_uint() % NFS_NPROCS);
	r = nfsrv_getcache(&g_nd[0], NULL, &rep);
	if (r != RC_DOIT)
		return (0);		/* allocation failed: A is dropped */

	for (i = 1; i <= 3; i++) {
		mkreq(i, nondet_uint(), nondet_uint(),
		    nondet_uint() % NFS_NPROCS);
		r = nfsrv_getcache(&g_nd[i], NULL, &rep);
		if (r == RC_DOIT)
			nfsrv_updatecache(&g_nd[i], nondet_int(), NULL);
	}

	/* retransmission of A while its procedure still runs */
	mkreq(4, xa, g_sin[0].sin_addr.s_addr, g_nd[0].nd_procnum);
	g_nd[4].nd_flag = g_nd[0].nd_flag;
	r = nfsrv_getcache(&g_nd[4], NULL, &rep);
	__CPROVER_assert(r == RC_DROPIT,
	    "nfs cache: a request still running is not executed again");

	/* A's procedure completes */
	nfsrv_updatecache(&g_nd[0], 1, NULL);
	rp = nfsrv_lookupcache(&g_nd[0]);
	__CPROVER_assert(rp != NULL && rp->rc_state == RC_DONE,
	    "nfs cache: the update of A finds A's own entry");
	return (0);
}
