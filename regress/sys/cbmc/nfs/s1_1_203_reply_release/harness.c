/*
 * nfs/s1_1_203_reply_release: nfs_request() of sys/nfs/nfs_socket.c
 * (patch 1.203) does not leak the reply mbuf when nfs_reply() returns an
 * error with a reply already stored in the request, nor when the reply
 * is MSG_DENIED.
 *
 * nfs_socket.c is included with NFSCLIENT defined.  One request on a
 * UDP mount without a socket (nm_so NULL: nothing is sent), non-NFSv3.
 * nfs_reply is replaced by a model: it returns 0 with the reply stored
 * in rep->r_mrep (as the real one guarantees: "nfsreply nil"), or an
 * arbitrary error with a reply stored or not (another receiver may have
 * filled r_mrep).  The reply is one mbuf of 24 bytes with arbitrary
 * content (so accepted, MSG_DENIED with each reject_stat, and short or
 * odd verifier words all occur).  nfsm_disct and nfs_adv, which the
 * real nfsm_dissect/nfsm_adv call when the data in the first mbuf is
 * short, are replaced by the answer the real code gives for a one-mbuf
 * chain: EBADRPC.  pool_get/pool_put (nfsreq), m_gethdr and m_freem are
 * models on typed objects.
 * Properties: the reply is released exactly once by someone: after the
 * call, if it was not handed back in infop->nmi_mrep it has been freed
 * (named separately for the nfs_reply error exit and the MSG_DENIED
 * exit); --memory-leak-check then covers the request and every other
 * mbuf (the harness frees the returned reply, as the nfs_* callers do
 * in their nfsmout: m_freem(info.nmi_mrep)).
 * Not covered: a verifier length above 8 (see model_nfs_reply), replies
 * of several mbufs, NFSv3 NFSERR_TRYLATER retry
 * (nm_flag has no NFSV3 bit), sending (nm_so), timers, the callers.
 */
#define NFSCLIENT 1
#include "nfs_socket.c"
#include "cbmc_harness.h"

struct nfsstats nfsstats;
u_int32_t rpc_msgdenied, rpc_mismatch;

static struct mbuf *g_R;
static int g_Rfreed, g_reply_err;

void *
model_pool_get(struct pool *pp, int flags)
{
	return (CBMC_NEW(struct nfsreq));
}

void
model_pool_put(struct pool *pp, void *v)
{
	free(v, 0, sizeof(struct nfsreq));
}

struct mbuf *
model_m_gethdr(int how, int type)
{
	return (CBMC_NEW(struct mbuf));
}

struct mbuf *
model_m_freem(struct mbuf *m)
{
	struct mbuf *n;

	while (m != NULL) {
		n = m->m_next;
		if (m == g_R)
			g_Rfreed++;
		free(m, 0, sizeof(*m));
		m = n;
	}
	return (NULL);
}

int
model_nfsm_disct(struct mbuf **mdp, caddr_t *dposp, int siz, int left,
    caddr_t *cp2)
{
	return (EBADRPC);
}

int
model_nfs_adv(struct mbuf **mdp, caddr_t *dposp, int offs, int left)
{
	return (EBADRPC);
}

int
model_nfs_reply(struct nfsreq *rep)
{
	struct mbuf *r;
	u_int32_t *w;
	int error = nondet_int() ? 0 : EINTR, i;

	if (error == 0 || nondet_int()) {
		r = CBMC_NEW(struct mbuf);
		r->m_data = r->m_dat;
		r->m_len = 24;
		w = (u_int32_t *)r->m_dat;
		for (i = 0; i < 6; i++)
			w[i] = nondet_uint();
		/*
		 * w[2] is the verifier length: kept in 0..8.  A length of
		 * 0x7ffffffd..0x7fffffff makes nfsm_rndup() overflow and
		 * nfsm_adv() move nmi_dpos 2 GB back (a separate defect of
		 * nfs_request, not touched by 1.203; see not_covered).
		 */
		w[2] = htonl(nondet_uint() % 9);
		rep->r_mrep = r;
		rep->r_md = r;
		rep->r_dpos = r->m_data;
		g_R = r;
	}
	g_reply_err = (error != 0);
	return (error);
}

int
main(void)
{
	static struct nfsmount nmp;
	static struct mount mnt;
	static struct vnode vp;
	static struct nfsm_info info;
	int error;

	rpc_msgdenied = txdr_unsigned(RPC_MSGDENIED);
	rpc_mismatch = txdr_unsigned(RPC_MISMATCH);
	TAILQ_INIT(&nmp.nm_reqsq);
	nmp.nm_sotype = SOCK_DGRAM;
	nmp.nm_flag = 0;
	nmp.nm_so = NULL;
	mnt.mnt_data = &nmp;
	vp.v_mount = &mnt;
	info.nmi_mreq = CBMC_NEW(struct mbuf);

	error = nfs_request(&vp, nondet_uint() % NFS_NPROCS, &info);

	if (g_R != NULL && info.nmi_mrep != g_R) {
		if (g_reply_err)
			__CPROVER_assert(g_Rfreed == 1,
			    "nfs_request: reply freed when nfs_reply failed");
		else if (error == EACCES || error == EOPNOTSUPP)
			__CPROVER_assert(g_Rfreed == 1,
			    "nfs_request: reply freed when it is MSG_DENIED");
	}
	/* the caller (nfsmout of the nfs_* routines) releases the reply */
	if (info.nmi_mrep != NULL)
		model_m_freem(info.nmi_mrep);
	return (0);
}
