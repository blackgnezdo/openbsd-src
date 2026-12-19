/*
 * Harness (series1 1.145): nfsrv_write() of sys/nfs/nfs_serv.c
 * (#included: its static inline dissect helpers keep their bodies), NFSv2
 * and NFSv3 WRITE.
 * Property: a write is acknowledged (nd_repstat 0, and for v3 the
 * success reply carrying the requested count) only if VOP_WRITE consumed
 * every byte: uio_resid is 0.  VOP_WRITE may return 0 with bytes left
 * (a short write without error); the reply must then be an error.
 *
 * Model:
 *  - request: one 96 byte mbuf; v2 or v3 (arbitrary); file handle valid;
 *    off arbitrary; count word (and the v2 count word) arbitrary in
 *    0..63, so 0 bytes, a count the mbuf cannot supply (EIO) and counts
 *    that fit (data starts after the 13 / 12 header words: 44 / 48 bytes
 *    left) occur.
 *  - nfsrv_fhtovp returns arbitrary error or a VREG vnode (one reference);
 *    nfsrv_access, VOP_GETATTR, the reply builders and microboottime have
 *    no body.  nfs_rephead is not called for real (no body); nfsm_reply
 *    stores the status in nd_repstat, which is what the harness reads.
 *  - VOP_WRITE: arbitrary result; resid arbitrary in [0, requested], also
 *    when it returns 0.
 * nfsm_build returns a static 128 byte buffer.
 * Not covered: real VOP_WRITE implementations (the review notes that
 * ffs and msdosfs return a short count only with an error); the
 * write of data across several mbufs (single mbuf); NFSv3 reply
 * contents; the commit/verifier values.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include "cbmc_harness.h"
#include "nfs_serv.c"

static struct vnode g_vp;
static int g_nfsd_wrote;	/* VOP_WRITE ran */
static int g_left;		/* uio_resid it left */
static struct mount g_mnt;

void
vput(struct vnode *vp)
{
	__CPROVER_assert(vp == &g_vp && vp->v_usecount > 0,
	    "vput of an unreferenced vnode");
	vp->v_usecount--;
}

/* the reply buffer the real nfsm_build extends the mbuf chain for */
void *
nfsm_build(struct mbuf **mb, u_int len)
{
	static uint32_t reply[32];

	__CPROVER_assert(len <= sizeof(reply), "harness: reply buffer size");
	return (reply);
}

int
nfsrv_fhtovp(fhandle_t *fhp, int lockflag, struct vnode **vpp,
    struct ucred *cred, struct nfssvc_sock *slp, struct mbuf *nam,
    int *rdonlyp)
{
	if (nondet_int())
		return (nondet_int() ? ESTALE : EACCES);
	g_vp.v_usecount = 1;
	g_vp.v_type = nondet_int() ? VREG : VDIR;
	g_vp.v_mount = &g_mnt;
	*vpp = &g_vp;
	*rdonlyp = nondet_int() ? 1 : 0;
	return (0);
}

int
VOP_WRITE(struct vnode *vp, struct uio *uio, int ioflag, struct ucred *cred)
{
	int left = nondet_int();
	int rv = nondet_int();

	if (left < 0 || left > uio->uio_resid)
		left = uio->uio_resid;
	g_nfsd_wrote = 1;
	g_left = left;
	uio->uio_resid = left;
	return (rv ? EIO : 0);
}

int
main(void)
{
	struct nfsrv_descript nfsd;
	struct nfssvc_sock slp;
	struct proc p;
	struct mbuf *mrq = NULL, *md;
	unsigned int *buf;
	int v3, r;

	buf = CBMC_NEW_ARRAY(unsigned int, 24);
	buf[0] = htonl(NFSX_V3FH);	/* v3: file handle length */
	buf[11] = htonl(nondet_uint() & 0x3f);	/* v2: byte count */
	buf[12] = htonl(nondet_uint() & 0x3f);	/* v3: byte count */
	v3 = nondet_int();
	md = CBMC_NEW(struct mbuf);
	md->m_data = (caddr_t)buf;
	md->m_len = 96;
	memset(&nfsd, 0, sizeof(nfsd));
	nfsd.nd_mrep = nfsd.nd_md = md;
	nfsd.nd_dpos = (caddr_t)buf;
	nfsd.nd_nam = md;
	nfsd.nd_flag = v3 ? ND_NFSV3 : 0;

	r = nfsrv_write(&nfsd, &slp, &p, &mrq);

	if (g_nfsd_wrote && nfsd.nd_repstat == 0)
		__CPROVER_assert(g_left == 0,
		    "nfsrv_write: success reply with bytes not written");
	return (0);
}
