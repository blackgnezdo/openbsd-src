/*
 * nfs/s1_1_149_zapsock_frag: nfsrv_zapsock() of sys/nfs/nfs_syscalls.c
 * (patch 1.149) releases every mbuf a TCP server socket holds: the
 * unread data (ns_raw), the incomplete record being assembled (ns_frag),
 * the queued records (ns_rec, linked by m_nextpkt) and the client's
 * address (ns_nam).
 *
 * nfs_syscalls.c is included with NFSSERVER defined (the function is
 * #ifdef NFSSERVER).  The socket is valid with an open file, so_upcall
 * set; ns_raw and ns_frag are chains of 0..2 mbufs, ns_rec holds 0..2
 * records of 1..2 mbufs each, ns_nam is absent or one mbuf; every mbuf
 * is a CBMC_NEW object.  m_freem frees a chain and m_free one mbuf
 * (returning m_next), as the real ones do; soshutdown and closef have
 * no body.  --memory-leak-check: after the call no mbuf the harness made
 * is left.
 * Not covered: the call with ns_fp NULL (frees nothing by design),
 * m_freem's handling of M_EXT clusters and tags (a mbuf is an mbuf
 * here), shared chains (the three chains are disjoint, as nfsrv_getstream
 * builds them), the callers (nfsrv_rcv, nfssvc_nfsd), the slp itself
 * (freed by nfsrv_slpderef).
 */
#define NFSSERVER 1
#include "nfs_syscalls.c"
#include "cbmc_harness.h"

struct mbuf *
model_m_freem(struct mbuf *m)
{
	struct mbuf *n;

	while (m != NULL) {
		n = m->m_next;
		free(m, 0, sizeof(*m));
		m = n;
	}
	return (NULL);
}

struct mbuf *
model_m_free(struct mbuf *m)
{
	struct mbuf *n = m->m_next;

	free(m, 0, sizeof(*m));
	return (n);
}

static int
upto(int n)
{
	unsigned int v = nondet_uint();

	return (v > (unsigned int)n ? n : (int)v);
}

static struct mbuf *
chain(int n)
{
	struct mbuf *head = NULL, *m;
	int i;

	for (i = 0; i < n; i++) {
		m = CBMC_NEW(struct mbuf);
		m->m_next = head;
		head = m;
	}
	return (head);
}

int
main(void)
{
	static struct nfssvc_sock slp;
	static struct file fp;
	static struct socket so;
	struct mbuf *prev = NULL, *r;
	int i, nrec;

	slp.ns_flag = SLP_VALID | SLP_LASTFRAG;
	slp.ns_fp = &fp;
	slp.ns_so = &so;
	slp.ns_nam = upto(1) ? chain(1) : NULL;
	slp.ns_raw = chain(upto(2));
	slp.ns_frag = chain(upto(2));
	nrec = upto(2);
	for (i = 0; i < nrec; i++) {
		r = chain(1 + upto(1));
		if (prev != NULL)
			prev->m_nextpkt = r;
		else
			slp.ns_rec = r;
		prev = r;
	}
	slp.ns_recend = prev;

	nfsrv_zapsock(&slp);

	__CPROVER_assert((slp.ns_flag & SLP_VALID) == 0,
	    "nfsrv_zapsock: socket no longer valid");
	return (0);
}
