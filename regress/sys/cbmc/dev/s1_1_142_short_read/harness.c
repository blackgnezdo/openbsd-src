/*
 * dev/s1_1_142_short_read: vndstrategy() of sys/dev/vnd.c (patch 1.142)
 * on an encrypted vnd decrypts only complete sectors of the bytes the
 * backing file returned, and restores the whole buffer after a write.
 *
 * vnd.c is included (vndstrategy, vndencryptbuf and the softc are
 * private).  One vnd (unit 0, VNF_HAVELABEL, sc_keyctx set), a buffer
 * of 3 sectors (1536 bytes); b_bcount is arbitrary in 0..1536 (not
 * necessarily whole sectors: the encrypted path does not round it),
 * b_blkno arbitrary, read or write.  Models:
 *  - bounds_check_with_label(): returns 0 (bcount unchanged) or -1.
 *  - vn_rdwr(): arbitrary error, *aresid arbitrary in 0..len (its
 *    contract, see 1.225), no data movement (content is not a
 *    property here).
 *  - vndencrypt() (the blowfish loop) records the byte range it is
 *    asked to process and asserts it lies inside the buffer; for a
 *    decrypt after a read it asserts a whole number of sectors lying
 *    inside the bytes vn_rdwr returned (bcount - resid), i.e. nothing
 *    of the unread tail or of a partial sector is touched.
 * After the call: b_resid never above b_bcount nor below the resid
 * vn_rdwr reported; the buffer's decrypted range ends at or before
 * b_bcount - b_resid; a partial last sector makes the request fail
 * (B_ERROR) and leaves the partial sector in b_resid; a write
 * decrypts (restores) exactly what it encrypted.
 * Not covered: bounds_check_with_label truncating bcount, the
 * unencrypted path, blowfish itself, content of the data, concurrency
 * with VNDIOCCLR (1.24), buffers above 3 sectors.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/errno.h>
#include "cbmc_harness.h"
#include <sys/proc.h>

/*
 * vndstrategy passes curproc to vn_rdwr; cpu_info_primary is overlaid on
 * an object of the kernel that this target does not compile.  A local
 * cpu_info stands in for it.
 */
static struct cpu_info g_ci;
#undef curcpu
#define curcpu() (&g_ci)
#include "vnd.c"

#define NSEC	3
#define BUFSZ	(NSEC * DEV_BSIZE)

static char *g_data;
static size_t g_len, g_resid;
static int g_read, g_vnrdwr_done, g_enc_n, g_dec_n;
static size_t g_enc_size, g_dec_size, g_dec_end;

int
model_bounds_check(struct buf *bp, struct disklabel *lp)
{
	if (nondet_int()) {
		bp->b_flags |= B_ERROR;
		return (-1);
	}
	return (0);
}

int
model_vn_rdwr(enum uio_rw rw, struct vnode *vp, caddr_t base, int len,
    off_t offset, enum uio_seg segflg, int ioflg, struct ucred *cred,
    size_t *aresid, struct proc *p)
{
	size_t r = nondet_uint();

	g_vnrdwr_done = 1;
	g_len = len;
	if (r > (size_t)len)
		r = (size_t)len;
	g_resid = r;
	*aresid = r;
	return (nondet_int() ? 0 : EIO);
}

void
model_vndencrypt(struct vnd_softc *sc, caddr_t addr, size_t size,
    daddr_t off, int encrypt)
{
	__CPROVER_assert(addr == g_data, "vndencrypt: starts at the buffer");
	__CPROVER_assert(size <= BUFSZ, "vndencrypt: size inside the buffer");
	if (encrypt) {
		g_enc_n++;
		g_enc_size = size;
		return;
	}
	g_dec_n++;
	g_dec_size = size;
	g_dec_end = size / DEV_BSIZE * DEV_BSIZE;
	if (g_read && g_vnrdwr_done) {
		__CPROVER_assert(size % DEV_BSIZE == 0,
		    "vnd: decrypt covers whole sectors only");
		__CPROVER_assert(size <= g_len - g_resid,
		    "vnd: decrypt stays inside the bytes read");
	}
}

void
model_biodone(struct buf *bp)
{
}

int
main(void)
{
	static struct vnd_softc sc;
	static struct disklabel dl;
	static struct buf bp;
	static blf_ctx key;
	static struct vnode vn;
	size_t bcount;

	static struct proc p0;

	g_ci.ci_curproc = &p0;
	g_data = CBMC_NEW_ARRAY(char, BUFSZ);
	numvnd = 1;
	vnd_softc = &sc;
	sc.sc_flags = VNF_INITED | VNF_HAVELABEL;
	sc.sc_keyctx = &key;
	sc.sc_vp = &vn;
	dl.d_secsize = DEV_BSIZE;
	sc.sc_dk.dk_label = &dl;

	bcount = nondet_uint();
	if (bcount > BUFSZ)
		bcount = BUFSZ;
	bp.b_dev = makedev(0, 0);
	bp.b_data = g_data;
	bp.b_bcount = bcount;
	bp.b_blkno = nondet_long();
	bp.b_flags = nondet_int() ? B_READ : 0;
	g_read = (bp.b_flags & B_READ) != 0;
	bp.b_resid = 0;
	bp.b_error = 0;

	vndstrategy(&bp);

	if (g_vnrdwr_done) {
		__CPROVER_assert(bp.b_bcount == bcount, "vnd: bcount kept");
		__CPROVER_assert(bp.b_resid <= bp.b_bcount,
		    "vnd: b_resid not above b_bcount");
		__CPROVER_assert(bp.b_resid >= g_resid,
		    "vnd: b_resid not below what vn_rdwr left");
		if (g_read) {
			__CPROVER_assert(g_dec_n == 1 && g_enc_n == 0,
			    "vnd: a read decrypts once, never encrypts");
			__CPROVER_assert(g_dec_end <= bcount - bp.b_resid,
			    "vnd: unread tail of the buffer left alone");
			if ((g_len - g_resid) % DEV_BSIZE != 0)
				__CPROVER_assert(
				    (bp.b_flags & B_ERROR) != 0 &&
				    bp.b_resid > g_resid,
				    "vnd: partial sector fails the request");
		} else {
			__CPROVER_assert(g_enc_n == 1 && g_dec_n == 1 &&
			    g_dec_size == g_enc_size && g_enc_size == bcount,
			    "vnd: a write restores what it encrypted");
		}
	}
	return (0);
}
