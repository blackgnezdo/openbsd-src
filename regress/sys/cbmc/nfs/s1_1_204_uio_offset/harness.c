/*
 * Harness (series1 1.204): nfsm_buftombuf() and nfsm_strtombuf() of
 * sys/nfs/nfs_subs.c, with the real nfsm_uiotombuf().
 * Property: the struct uio these callers pass to uiomove() has a defined
 * uio_offset.  uiomove() does "uio->uio_offset += cnt" for every
 * UIO_SYSSPACE transfer, so the offset is read; an uninitialised stack
 * struct gives an indeterminate value (CBMC: arbitrary).  The model of
 * uiomove asserts that the offset it is handed is 0 (the callers build
 * a fresh uio that starts at offset 0 and nothing else sets it), and
 * that the unused uio_procp is not what makes the difference.  The
 * signed overflow check cannot see this: uio_offset += size_t is
 * unsigned arithmetic in C.
 * Model: the destination is one mbuf with MLEN bytes of trailing space
 * (no MGET path); a buffer of 0, 3 or 5 bytes (string: that length plus
 * the 4 byte length word and padding, all within MLEN), one constant
 * per path (a merged symbolic length makes the mbuf writes symbolic
 * stores and ran out of memory).  uiomove is replaced by a model with
 * its offset and resid effects and no data copy (it is in kern_subr.c,
 * not changed by the patch); m_trailingspace is modelled for a plain
 * mbuf (MLEN - m_len).
 * Not covered: a chain of several mbufs (MGET/MCLGET), user-space uio,
 * the data bytes, the other callers of uiomove.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/mbuf.h>
#include <sys/uio.h>
#include "cbmc_harness.h"

void nfsm_buftombuf(struct mbuf **, void *, size_t);
void nfsm_strtombuf(struct mbuf **, void *, size_t);

int
model_uiomove(void *cp, size_t n, struct uio *uio)
{
	__CPROVER_assert(uio->uio_offset == 0,
	    "uiomove: uio_offset is initialised by the caller");
	if (n > uio->uio_resid)
		n = uio->uio_resid;
	uio->uio_offset += n;
	uio->uio_resid -= n;
	return (0);
}

/* m_trailingspace() of uipc_mbuf.c for an mbuf without M_EXT */
int
model_trailingspace(struct mbuf *m)
{
	return (m->m_dat + MLEN - (m->m_data + m->m_len));
}

static void
run(size_t len)
{
	struct mbuf *m = CBMC_NEW(struct mbuf);
	struct mbuf *orig = m;
	char buf[8];

	m->m_data = m->m_dat;
	m->m_len = 0;
	m->m_flags = 0;

	if (nondet_int())
		nfsm_buftombuf(&m, buf, len);
	else
		nfsm_strtombuf(&m, buf, len);

	__CPROVER_assert(m == orig, "chain stayed in the one mbuf");
}

int
main(void)
{
	/*
	 * Constant lengths per path: a length that is a merge of the
	 * cases is symbolic again and every mbuf byte write is a store at
	 * a symbolic offset (the first runs ran out of memory).
	 */
	switch (nondet_uint() % 3) {
	case 0: run(0); break;
	case 1: run(3); break;
	default: run(5); break;
	}
	return (0);
}
