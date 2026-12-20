/*
 * nfs/s1_1_147_inprog_leak: requests that nfssvc_nfsd() abandons while
 * their cache entry is RC_INPROG must not use up the duplicate cache
 * (patch 1.147 and its fixup 4ade3af6541, review concern).
 *
 * nfs_srvcache.c and nfs_syscalls.c (NFSSERVER) are included and the
 * real nfssvc_nfsd() runs: nfsrv_getcache, the checknam test, the
 * procedure call, nfsrv_updatecache, the reply path.  desirednfsrvcache
 * is 2 (stands for 2048), 4 hash chains, UDP (nd_nam2 set).  One nfsd
 * (another one stays registered, nfs_numnfsd 2, so the exit does not
 * reinitialise the cache) serves a queue of two UDP requests with
 * xids x0, x0+1 and arbitrary source addresses, ports (the
 * non-reserved ones make nfssvc_checknam() fail) and procedures.  The
 * procedures nfsrv_null and nfsrv_rename (procedure 0 skips the port test;
 * rename is a non-idempotent one) are one model (model_proc) with three outcomes: no reply
 * (mreq == NULL), an error with a reply, or a reply.  Then nfsrv_getslp
 * returns an error, the nfsd exits, and a fresh request (xid x0+2) arrives
 * with every nfsd idle.
 * Properties:
 *  1. the fresh request is not RC_DROPIT unless the allocation failed in
 *     that very call (the server keeps serving UDP when nothing runs);
 *     the patch alone recycles only RC_DONE entries, so before the
 *     fixup every abandoned request left a RC_INPROG entry for good
 *     and the cache filled up;
 *  2. while a procedure runs, its own entry is RC_INPROG (so the fixup
 *     must not release the entry any earlier than the end of the request);
 *  3. an entry is released (RC_DONE) by the end of every request.
 * The fixup lines of nfs_syscalls.c are the real ones (no copy here); the
 * hunk mutants revert them one at a time.
 * Not covered: procedures other than 0 and rename (they differ only in
 * nonidempotent[] and the NFSv2 status table, which decide whether a
 * reply is cached, not whether the slot is released); nfsrv_getslp/nfsrv_dorec/nfs_getreq (modelled: one socket,
 * three requests, no parse errors); TCP; the real procedures; a second
 * concurrent nfsd; retransmission of an abandoned xid (the entry is
 * RC_DONE with no cached reply, so it runs again: for mreq == NULL
 * after a non-idempotent procedure that is a second execution, where
 * stock kept the entry RC_INPROG and dropped the retransmission);
 * 2048 entries; the non-IPv4 m_copym(M_WAIT) before the insert.
 */
#define NFSSERVER 1
#include "cbmc_harness.h"
#include "nfs_srvcache.c"
#include "nfs_syscalls.c"

struct nfsstats nfsstats;
const int nfsv2_procid[NFS_NPROCS];

static struct nfsrvhash g_hash[4];
static int g_kfail;

void *
model_kmalloc(size_t size, int type, int flags)
{
	if (type == M_NFSD && size == sizeof(struct nfsrvcache)) {
		if ((flags & M_NOWAIT) && nondet_int()) {
			g_kfail = 1;
			return (NULL);
		}
		return (CBMC_NEW(struct nfsrvcache));
	}
	__CPROVER_assert(0, "kmalloc: unexpected allocation");
	return (NULL);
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

struct mbuf *model_m_copym(struct mbuf *, int, int, int);
#define NREQ 3
static struct mbuf g_nam[NREQ], g_rep;
static struct sockaddr_in g_sin[NREQ];
static struct nfssvc_sock g_slp;
static struct socket g_so;
static struct protosw g_pr;
static u_int32_t g_x0;
static int g_next, g_getslp;

struct mbuf *
model_m_copym(struct mbuf *m, int off, int len, int wait)
{
	g_rep.m_len = 8;
	g_rep.m_next = NULL;
	return (&g_rep);
}

/* the port tested by nfssvc_checknam: arbitrary, reserved or not */
int
model_in_nam2sin(struct mbuf *nam, struct sockaddr_in **sin)
{
	*sin = mtod(nam, struct sockaddr_in *);
	return (nondet_int());
}

static void
mkreq(struct nfsrv_descript *nd, int i, unsigned int proc)
{
	g_sin[i].sin_family = AF_INET;
	g_sin[i].sin_addr.s_addr = nondet_uint();
	g_sin[i].sin_port = nondet_ushort();
	g_nam[i].m_data = (caddr_t)&g_sin[i];
	nd->nd_nam = &g_nam[i];
	nd->nd_nam2 = &g_nam[i];
	nd->nd_retxid = g_x0 + i;
	nd->nd_procnum = proc;
	nd->nd_flag = nondet_int() ? ND_NFSV3 : 0;
}

int
model_getslp(struct nfsd *nfsd)
{
	if (g_getslp++ > 0)
		return (EINTR);		/* the nfsd is told to exit */
	nfsd->nfsd_slp = &g_slp;
	g_slp.ns_sref++;
	return (0);
}

int
nfsrv_dorec(struct nfssvc_sock *slp, struct nfsd *nfsd,
    struct nfsrv_descript **ndp)
{
	struct nfsrv_descript *nd;

	*ndp = NULL;
	if (g_next >= NREQ - 1)
		return (ENOBUFS);
	nd = CBMC_NEW(struct nfsrv_descript);
	mkreq(nd, g_next, nondet_bool() ? NFSPROC_NULL : NFSPROC_RENAME);
	g_next++;
	*ndp = nd;
	nfsd->nfsd_nd = nd;
	return (0);
}

/* The procedure: the entry of the request is still RC_INPROG here. */
int
model_proc(struct nfsrv_descript *nd, struct nfssvc_sock *slp,
    struct proc *p, struct mbuf **mrq)
{
	struct nfsrvcache *rp;
	int o;

	/* the entry of the request just served is the newest in the LRU */
	rp = TAILQ_LAST(&nfsrvlruhead, nfsrvlru);
	__CPROVER_assert(rp != NULL && rp->rc_xid == nd->nd_retxid,
	    "nfs cache: a running request has an entry");
	__CPROVER_assert(rp->rc_state == RC_INPROG,
	    "nfs cache: the entry of a running request is RC_INPROG");

	o = nondet_int() % 3;
	if (o == 0) {
		*mrq = NULL;
		return (0);
	}
	g_rep.m_len = 8;
	g_rep.m_next = NULL;
	*mrq = &g_rep;
	return (o == 1 ? nondet_int() | 1 : 0);
}

int nfsrv_null(struct nfsrv_descript *nd, struct nfssvc_sock *slp,
    struct proc *p, struct mbuf **mrq)
{
	return (model_proc(nd, slp, p, mrq));
}

int nfsrv_rename(struct nfsrv_descript *nd, struct nfssvc_sock *slp,
    struct proc *p, struct mbuf **mrq)
{
	return (model_proc(nd, slp, p, mrq));
}

int
main(void)
{
	struct nfsd *nfsd;
	struct nfsrv_descript *fresh;
	struct mbuf *rep = NULL;
	struct nfsrvcache *rp;
	int r;

	desirednfsrvcache = 2;
	nfsrvhashtbl = g_hash;
	nfsrvhash = 3;
	nfsrv_descript_pl.pr_size = sizeof(struct nfsrv_descript);
	g_x0 = nondet_uint();

	g_slp.ns_flag = SLP_VALID;
	g_slp.ns_so = &g_so;
	g_slp.ns_sref = 5;
	g_so.so_type = SOCK_DGRAM;
	g_so.so_proto = &g_pr;
	TAILQ_INIT(&nfsd_head);
	nfs_numnfsd = 1;		/* another nfsd stays */

	nfsd = CBMC_NEW(struct nfsd);
	(void)nfssvc_nfsd(nfsd);

	/* every nfsd idle: every request has been released */
	TAILQ_FOREACH(rp, &nfsrvlruhead, rc_lru)
		__CPROVER_assert(rp->rc_state == RC_DONE,
		    "nfs cache: no entry stays in progress when every nfsd is idle");

	fresh = CBMC_NEW(struct nfsrv_descript);
	mkreq(fresh, 2, nondet_bool() ? NFSPROC_NULL : NFSPROC_RENAME);
	g_kfail = 0;
	r = nfsrv_getcache(fresh, NULL, &rep);
	__CPROVER_assert(r == RC_DOIT || r == RC_REPLY || g_kfail,
	    "nfs cache: an idle server still serves a new request");
	return (0);
}
