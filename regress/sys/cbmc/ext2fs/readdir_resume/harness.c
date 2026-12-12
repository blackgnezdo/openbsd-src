/*
 * Harness: ext2fs_readdir() of sys/ufs/ext2fs/ext2fs_lookup.c
 * (#included) on a fixed 2-block directory (BSIZE 32): block 0 holds
 * one entry "a" (reclen 32), block 1 one entry "b" (reclen 32).
 * getdents with an arbitrary buffer length from 32 to 96, from offset
 * 0, then again from the returned offset while it is below the size
 * (at most 3 calls), as readdir(3) does.  VOP_READ copies from the
 * image, uiomove records each d_off, memchr finds no '/', strncpy and
 * ext2fs_size are models.
 *
 * Property: every entry is returned by some call.  The read ends on a
 * block boundary, so an entry that ends past the bytes read can only
 * be at a short read; mutant_noround/ reads exactly the buffer length
 * and skips "b", which straddles the end of the read, for good.
 */
#include "cbmc_harness.h"
#include "ext2fs_lookup.c"

#define BSIZE	32
static unsigned char img[2 * BSIZE];
static int seen[2];

void ufs_dirbad(struct inode *ip, doff_t offset, char *how) { }

int
VOP_READ(struct vnode *vp, struct uio *uio, int ioflag, struct ucred *cred)
{
	size_t n = uio->uio_resid;

	if (uio->uio_offset >= (off_t)sizeof(img))
		return (0);
	if (n > sizeof(img) - uio->uio_offset)
		n = sizeof(img) - uio->uio_offset;
	memcpy(uio->uio_iov->iov_base, img + uio->uio_offset, n);
	uio->uio_resid -= n;
	return (0);
}

int
uiomove(void *cp, size_t n, struct uio *uio)
{
	struct dirent *d = cp;

	if (n > uio->uio_resid)
		return (EINVAL);
	/* d_off is the offset after the entry */
	if (d->d_off == BSIZE) seen[0] = 1;
	if (d->d_off == 2 * BSIZE) seen[1] = 1;
	uio->uio_resid -= n;
	uio->uio_offset += n;
	return (0);
}

char *strncpy(char *dst, const char *src, size_t n) { return (dst); }
void *memchr(const void *b, int c, size_t n) { return (NULL); }	/* names have no '/' */
u_int64_t ext2fs_size(struct inode *ip) { return (sizeof(img)); }

static void
mkent(int at, char c)
{
	img[at] = 2;			/* e2d_ino 2 */
	img[at + 4] = BSIZE;		/* e2d_reclen, little-endian */
	img[at + 6] = 1;		/* e2d_namlen */
	img[at + 8] = c;
}

int
main(void)
{
	static struct m_ext2fs fs;
	static struct inode ino;
	static struct vnode vn;
	static struct uio uio;
	static struct vop_readdir_args a;
	int eof, calls;
	size_t len = nondet_ulong();
	off_t off = 0;

	__CPROVER_assume(len >= 32 && len <= 96);
	mkent(0, 'a');
	mkent(BSIZE, 'b');
	fs.e2fs_bsize = BSIZE;
	ino.i_e2fs = &fs;
	ino.i_vnode = &vn;
	vn.v_data = &ino;
	vn.v_type = VDIR;
	for (calls = 0; calls < 3 && off < (off_t)sizeof(img); calls++) {
		memset(&uio, 0, sizeof(uio));
		uio.uio_offset = off;
		uio.uio_resid = len;
		uio.uio_rw = UIO_READ;
		a.a_vp = &vn;
		a.a_uio = &uio;
		a.a_eofflag = &eof;
		if (ext2fs_readdir(&a) != 0)
			break;
		off = uio.uio_offset;
	}
	__CPROVER_assert(seen[0] && seen[1], "readdir: no entry lost");
	return (0);
}
