/*
 * upc/nfs_hole_read: KASAN finding U4.  In LOGICAL mode
 * (vfs.nfs.upcenable=1) a read of a hole between the server's EOF and
 * this client's EOF fails with EIO instead of returning zeros:
 *	pwrite 0x1f000 bytes at 0; fsync	(server EOF 0x1f000)
 *	pwrite at 0x22437			(client EOF past it, dirty)
 *	pread 4096 at 0x20000			-> EIO
 * uvm_pc_fill asks nfs_pageio for the bytes below the client's EOF
 * (uvm_pc.c, io_len = MIN(len, u_size - offset) in LOGICAL mode); the
 * READ RPC stops at the server's EOF, and nfs_pageio turns any short
 * read into EIO ("a concurrent remote shrink").  The buffer-cache client
 * zero-fills that hole (nfs_bio.c, nfs_doio: "there is a hole in the
 * file and no writes after the hole have been pushed to the server
 * yet").
 *
 * Real code: nfs_pageio.
 *
 * Models:
 *   nfs_readrpc_cred: the server holds byte 'S' at every offset below
 *     SRV_EOF; the RPC copies from uio_offset up to that EOF and stops
 *     there (v3 eof), as the real loop does, or fails (EIO); a reply
 *     may also end early (a short READ without eof is a protocol error
 *     the real function returns as EBADRPC: modelled as the failure).
 *   nfs_read_write_image: no saved write image covers the page, or one
 *     does and supplies it ('W' bytes).
 *   crhold/crfree: no effect.
 * Sizes are bytes, not pages: OFF and SRV_EOF below 16, LEN 1 to 8, the
 * client's EOF n_size at least OFF + LEN (the fill's io_len bound).
 *
 * Properties:
 *   H1 with local modifications (NMODIFIED: this client wrote and has not
 *      revalidated since), a read below the client's EOF succeeds unless
 *      the RPC failed;
 *   H2 a successful read returns the server's bytes below its EOF and
 *      zeros above it (or the write image);
 *   H3 without local modifications a short read is still EIO (a remote
 *      shrink is not a page image).
 *
 * Expected: VIOLATED (H1) with mutant_prefix_u4, the tree before the
 * fix; VERIFIED on the tree.  Mutant of the fix: mutant_alwayszero
 * zero-fills also without local modifications (H3).
 *
 * Not covered: NFSv2 (the real loop stops on a short reply there too);
 * whether NMODIFIED is set by every local extension (by reading:
 * nfs_write_pages sets it when a write moves data, nfs_vnops.c; it is
 * cleared by revalidation, invalidation and setattr only).
 */
#define UPC 1

#include <sys/param.h>
#include <sys/proc.h>
#include <machine/cpu.h>

struct cpu_info h_cpu0;
#undef curcpu
#define curcpu()	(&h_cpu0)
static struct proc P;

#include "nfs_vnops.c"
#include "cbmc_harness.h"

#define MAXLEN	8

static struct vnode V;
static struct nfsnode N;
static struct ucred C;
static off_t SRV_EOF;
static int rpc_failed, image;

struct ucred *
h_crhold(struct ucred *cr)
{
	return cr;
}

void
h_crfree(struct ucred *cr)
{
}

int
h_vop_islocked(struct vnode *vp)
{
	return LK_EXCLUSIVE;
}

int
h_read_write_image(struct vnode *vp, struct uio *uio, int *found)
{
	char *p = uio->uio_iov->iov_base;
	size_t i;

	*found = image = nondet_bool();
	if (!*found)
		return 0;
	for (i = 0; i < uio->uio_resid; i++)
		p[i] = 'W';
	uio->uio_iov->iov_base = p + uio->uio_resid;
	uio->uio_iov->iov_len -= uio->uio_resid;
	uio->uio_offset += uio->uio_resid;
	uio->uio_resid = 0;
	return 0;
}

int
h_readrpc(struct vnode *vp, struct uio *uio, struct ucred *cred)
{
	char *p = uio->uio_iov->iov_base;
	size_t n = 0;

	if (nondet_bool()) {
		rpc_failed = 1;
		return EIO;
	}
	while (uio->uio_resid > 0 && uio->uio_offset < SRV_EOF) {
		p[n++] = 'S';
		uio->uio_offset++;
		uio->uio_resid--;
	}
	uio->uio_iov->iov_base = p + n;
	uio->uio_iov->iov_len -= n;
	return 0;
}

int
main(void)
{
	struct vop_pageio_args a;
	char buf[MAXLEN];
	off_t off;
	size_t len, i;
	int error, modified;

	for (i = 0; i < MAXLEN; i++)
		buf[i] = (char)0xaa;	/* the transfer image's old bytes */
	h_cpu0.ci_curproc = &P;
	V.v_data = &N;
	V.v_type = VREG;
	N.n_vnode = &V;
	SRV_EOF = nondet_uint() % 16;
	off = nondet_uint() % 16;
	len = 1 + nondet_uint() % MAXLEN;
	N.n_size = off + len + nondet_uint() % 4;
	modified = nondet_bool();
	N.n_flag = modified ? NMODIFIED : 0;

	memset(&a, 0, sizeof(a));
	a.a_vp = &V;
	a.a_data = buf;
	a.a_offset = off;
	a.a_len = len;
	a.a_rw = UIO_READ;
	a.a_cred = &C;
	error = nfs_pageio(&a);

	if (modified && !rpc_failed)
		__CPROVER_assert(error == 0,
		    "H1: read below this client's EOF fails");
	if (error == 0)
		for (i = 0; i < len; i++)
			__CPROVER_assert(image ? buf[i] == 'W' :
			    off + (off_t)i < SRV_EOF ? buf[i] == 'S' :
			    buf[i] == 0,
			    "H2: page bytes are not the server's data or "
			    "zeros in the hole");
	if (!modified && !rpc_failed && !image && off + (off_t)len > SRV_EOF)
		__CPROVER_assert(error == EIO,
		    "H3: short read without local modifications accepted");
	return 0;
}
