/*
 * nfs/s1_1_147_inprog_recycle: nfsrv_getcache()/nfsrv_updatecache() of
 * sys/nfs/nfs_srvcache.c (patch 1.147) never recycle the entry of a
 * request whose procedure is still running, never sleep between the
 * miss and the insert, and keep serving when an entry can be had.
 *
 * nfs_srvcache.c is included.  desirednfsrvcache is 3 (stands for 2048),
 * the hash table has 4 chains.  Scenario, as the nfsd loop of
 * nfs_syscalls.c drives the functions for UDP (nd_nam2 set):
 *  1. request A (arbitrary xid, address, procedure) gets RC_DOIT and its
 *     procedure starts: its entry is RC_INPROG and unlocked;
 *  2. three other requests (xids xa+1..xa+3, so every one is a miss) with
 *     arbitrary addresses and procedures arrive; each that gets RC_DOIT
 *     either completes at once with nfsrv_updatecache (arbitrary
 *     repvalid) or keeps running;
 *  3. A's client retransmits it while the procedure still runs.
 * Properties (g_running counts requests granted RC_DOIT and not updated):
 *  1. a miss gets RC_DOIT only while fewer than 3 requests run (an entry
 *     of a running request is never recycled; this is the 1.147 claim);
 *  2. a miss gets RC_DROPIT only if 3 requests run or kmalloc failed
 *     (the patch does not turn away requests it could serve: a DONE
 *     entry is recycled, a free slot is allocated);
 *  3. kmalloc between the miss and the insert is M_NOWAIT;
 *  4. the retransmission of A is RC_DROPIT (not executed a second time);
 *  5. when A's procedure then completes, the update finds A's own entry
 *     and leaves it RC_DONE with a hash entry;
 *  6. (by pointer checks) a full cache of running requests does not make
 *     the recycle walk dereference NULL; kmalloc failure is handled.
 * Models: kmalloc returns typed nfsrvcache objects and fails for
 * M_NOWAIT; SipHash returns the xid (deterministic, the key is
 * irrelevant); netaddr_match compares the family and the IPv4 address;
 * m_copym, m_freem, m_free, nfs_rephead, wakeup, tsleep_nsec have no
 * body (arbitrary results, no side effects; no mbuf is dereferenced).
 * Not covered: TCP (no cache), non-IPv4 addresses (m_copym(M_WAIT) of the
 * address between the miss and the insert, still a sleep there), concurrent
 * nfsd (the lock/WANTED handshake), 2048 entries (a smaller cache runs
 * the same code), the replay of cached replies beyond what step 2
 * produces, equal xids among requests 1..3 and A (xa+i differ).
 */
#include "cbmc_harness.h"
#include "nfs_srvcache.c"

struct nfsstats nfsstats;
const int nfsv2_procid[NFS_NPROCS];

static struct nfsrvhash g_hash[4];
static int g_kfail;

void *
model_kmalloc(size_t size, int type, int flags)
{
	__CPROVER_assert(size == sizeof(struct nfsrvcache), "kmalloc: an nfsrvcache");
	__CPROVER_assert((flags & M_NOWAIT) != 0,
	    "nfs cache: no sleeping allocation between the miss and the insert");
	if ((flags & M_NOWAIT) && nondet_int()) {
		g_kfail = 1;
		return (NULL);
	}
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

/* requests granted RC_DOIT whose update has not happened yet */
static int g_running;

static int
serve(int i, u_int32_t xid)
{
	struct mbuf *rep = NULL;
	int before = g_running, r;

	mkreq(i, xid, nondet_uint(), nondet_uint() % NFS_NPROCS);
	g_kfail = 0;
	r = nfsrv_getcache(&g_nd[i], NULL, &rep);
	if (r == RC_DOIT) {
		__CPROVER_assert(before < 3,
		    "nfs cache: a running request's entry is never recycled");
		g_running++;
	} else {
		__CPROVER_assert(r == RC_DROPIT, "nfs cache: a miss is DOIT or DROPIT");
		__CPROVER_assert(before == 3 || g_kfail,
		    "nfs cache: a request is dropped only if every entry runs or kmalloc failed");
	}
	return (r);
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
	if (serve(0, xa) != RC_DOIT)
		return (0);		/* allocation failed: A is dropped */

	/* three more requests; each that runs completes or keeps running */
	for (i = 1; i <= 3; i++) {
		r = serve(i, xa + i);
		if (r == RC_DOIT && nondet_int()) {
			nfsrv_updatecache(&g_nd[i], nondet_int(), NULL);
			g_running--;
		}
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
