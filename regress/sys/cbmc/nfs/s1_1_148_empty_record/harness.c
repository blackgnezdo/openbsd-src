/*
 * nfs/s1_1_148_empty_record: nfsrv_getstream() of sys/nfs/nfs_socket.c
 * (patch 1.148) keeps the queue of complete TCP records intact when a
 * record mark closes a record that has no data.
 *
 * The socket has 1 or 2 records already queued (ns_rec .. ns_recend, one
 * mbuf each) and a stream in ns_raw made of 1..2 RPC fragments, each
 * with an arbitrary last-fragment bit and a length of 0..2 bytes with
 * arbitrary payload; the stream is spread over 2 mbufs split at an
 * arbitrary byte (so a record mark can straddle the mbufs, and the
 * first mbuf may be empty).  nfsrv_getstream() runs once (it loops until
 * the raw data is used up).  m_copym is a model: a fresh single mbuf
 * of the requested length.
 * Properties after the call: the records queued before are still the
 * first records of the ns_rec list in their order; the list is
 * NULL terminated within 8 elements and ns_recend is its last element
 * (ns_recend NULL only for an empty list); when the stream ends with a
 * last fragment ns_frag is NULL.
 * Not covered: stream data cut inside a fragment (waits for more), more
 * than 3 fragments, fragments above 3 bytes, m_copym failure, the
 * consumer nfsrv_dorec, mbuf contents (payload is not checked).
 */
/* NFSSERVER is a kernel config option; nfsrv_getstream is #ifdef NFSSERVER. */
#define NFSSERVER 1
#include "nfs_socket.c"
#include "cbmc_harness.h"

#define MAXFRAG 2
#define MAXPAY 2
#define STREAMMAX (MAXFRAG * (4 + MAXPAY))

struct mbuf *
model_m_copym(struct mbuf *m, int off, int len, int wait)
{
	struct mbuf *n = CBMC_NEW(struct mbuf);

	n->m_len = len;
	return (n);
}

static int
upto(int n)
{
	unsigned int v = nondet_uint();

	return (v > (unsigned int)n ? n : (int)v);
}

int
main(void)
{
	static struct nfssvc_sock slp;
	struct mbuf *a, *b, *r1, *r2, *m, *q[3];
	unsigned char *buf;
	int nfrag, i, j, total = 0, len, last = 0, npre, nq, split, err;
	u_int32_t mark;

	/* queued records */
	npre = 1 + upto(1);
	r1 = CBMC_NEW(struct mbuf);
	r2 = CBMC_NEW(struct mbuf);
	slp.ns_rec = r1;
	if (npre == 2) {
		r1->m_nextpkt = r2;
		slp.ns_recend = r2;
	} else
		slp.ns_recend = r1;

	/* the stream */
	buf = CBMC_NEW_ARRAY(unsigned char, STREAMMAX);
	nfrag = 1 + upto(MAXFRAG - 1);
	for (i = 0; i < nfrag; i++) {
		len = upto(MAXPAY);
		last = nondet_int() & 1;
		mark = (last ? 0x80000000U : 0) | (u_int32_t)len;
		buf[total++] = mark >> 24;
		buf[total++] = mark >> 16;
		buf[total++] = mark >> 8;
		buf[total++] = mark;
		for (j = 0; j < len; j++)
			buf[total++] = nondet_uchar();
	}
	split = upto(total);
	a = CBMC_NEW(struct mbuf);
	b = CBMC_NEW(struct mbuf);
	a->m_data = (caddr_t)buf;
	a->m_len = split;
	a->m_next = b;
	b->m_data = (caddr_t)buf + split;
	b->m_len = total - split;
	slp.ns_raw = a;
	slp.ns_rawend = b;
	slp.ns_cc = total;
	slp.ns_flag = SLP_VALID;

	err = nfsrv_getstream(&slp, M_WAIT);
	__CPROVER_assert(err == 0, "nfsrv_getstream: no error for a valid stream");

	if (last)
		__CPROVER_assert(slp.ns_frag == NULL,
		    "fragment chain: closed by the last fragment");

	/* the queue */
	nq = 0;
	for (m = slp.ns_rec; m != NULL && nq < 8; m = m->m_nextpkt) {
		if (nq < 3)
			q[nq] = m;
		nq++;
	}
	__CPROVER_assert(nq >= npre && nq < 8, "record queue: ends, keeps its records");
	__CPROVER_assert(slp.ns_rec == r1, "record queue: head is still the first record");
	if (npre == 2)
		__CPROVER_assert(r1->m_nextpkt == r2,
		    "record queue: queued records keep their order");
	__CPROVER_assert(slp.ns_recend != NULL, "record queue: tail is set");
	if (nq <= 3)
		__CPROVER_assert(slp.ns_recend == q[nq - 1] &&
		    slp.ns_recend->m_nextpkt == NULL,
		    "record queue: ns_recend is the last element");
	return (0);
}
