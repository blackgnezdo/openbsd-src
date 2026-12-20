/*
 * 1.164: ffs_vget() must reject an inode block that was read short without
 * an error (b_resid != 0).  Also the helper that builds the short read for
 * 1.14 (s4_14, s4p1.14.sh).
 *
 * usage: s4_164 cut RAWDEV BACKING BLK [ID]
 *            truncate the backing file of the vnd (RAWDEV = rvnd0a, the FFS
 *            must be unmounted) in the middle of inode block BLK of
 *            cylinder group 0: the first half of the block is still there,
 *            the second half and everything after it is gone.  A read of
 *            the whole block now returns half of it without an error.
 *            Prints "PREP ino=N ..." with the number of an inode in the
 *            lost half.  A failure prints "S1CHK ID SKIP ..." (ID defaults
 *            to 1.164).
 *        s4_164 test MNTDIR INO
 *            MNTDIR: the cut filesystem, mounted read-only.  fhstat() of
 *            a handle that names inode INO (and a made-up generation
 *            number) goes straight to ffs_vget() without a directory.
 *            Control first: the handle of MNTDIR itself works.
 *
 * stock: the inode is built from the unread, stale half of the buffer; the
 *        generation number of a made-up handle cannot match, so the handle
 *        is reported stale (ESTALE) (or, if the stale bytes happen to
 *        match, accepted)
 * patched: bp->b_resid != 0 -> EIO
 */
#include "s4_ffs.h"

static int
cutcmd(const char *raw, const char *backing, int blk, const char *id)
{
	struct fs *fs;
	off_t poff, off;
	unsigned long long ino;
	char *buf;
	ssize_t n;
	int fd;

	if ((fd = s4_open_fs(raw, &poff)) == -1) {
		s1chk(id, "SKIP", "%s", s4_why);
		return 0;
	}
	fs = S4FS;
	if (blk < 0 || (blk + 1) * INOPB(fs) >= (int)fs->fs_ipg) {
		s1chk(id, "SKIP", "inode block %d is not inside group 0 (ipg %d)",
		    blk, (int)fs->fs_ipg);
		return 0;
	}
	off = (off_t)ino_to_fsba(fs, (ino_t)blk * INOPB(fs)) * fs->fs_fsize;
	ino = (unsigned long long)blk * INOPB(fs) + (INOPB(fs) * 5) / 8;
	if (s4_cut(backing, poff + off + fs->fs_bsize / 2) == -1) {
		s1chk(id, "SKIP", "%s", s4_why);
		return 0;
	}
	/* what the vnd now does with a whole-block read at that place */
	if ((buf = malloc(fs->fs_bsize)) != NULL) {
		n = pread(fd, buf, fs->fs_bsize, off);
		s1info("raw read of the inode block (%d bytes) returned %lld (errno %d)",
		    (int)fs->fs_bsize, (long long)n, n == -1 ? errno : 0);
		free(buf);
	}
	close(fd);
	s1info("fs: bsize %d fsize %d ipg %d inopb %d magic 0x%x; inode block %d at %lld in the partition, cut at its middle",
	    (int)fs->fs_bsize, (int)fs->fs_fsize, (int)fs->fs_ipg,
	    (int)INOPB(fs), (unsigned)fs->fs_magic, blk, (long long)off);
	printf("PREP ino=%llu\n", ino);
	fflush(stdout);
	return 0;
}

static int
testcmd(const char *dir, unsigned long long ino)
{
	fhandle_t fh, fh2;
	struct stat sb;
	u_int32_t ino32 = ino, gen = 0x4a1b2c3d;
	int r, e;

	if (getfh(dir, &fh) == -1) {
		s1chk("1.164", "SKIP", "getfh %s: %s", dir, strerror(errno));
		return 0;
	}
	if (fhstat(&fh, &sb) == -1) {
		s1chk("1.164", "SKIP", "control: fhstat of %s itself failed: %s",
		    dir, strerror(errno));
		return 0;
	}
	fh2 = fh;
	memcpy(fh2.fh_fid.fid_data, &ino32, sizeof ino32);
	memcpy(fh2.fh_fid.fid_data + sizeof ino32, &gen, sizeof gen);
	errno = 0;
	r = fhstat(&fh2, &sb);
	e = errno;
	s1info("fhstat(inode %u) -> %d (%s)", (unsigned)ino32, r,
	    r ? strerror(e) : "ok");
	if (r == -1 && e == EIO)
		s1chk("1.164", "OK", "inode %u lies in a short-read block: EIO", (unsigned)ino32);
	else if (r == -1 && e == ESTALE)
		s1chk("1.164", "BUG", "inode %u was built from the unread half of a short-read block (the handle came back stale, not EIO)", (unsigned)ino32);
	else if (r == 0)
		s1chk("1.164", "BUG", "inode %u was built from the unread half of a short-read block and accepted (mode 0%o)", (unsigned)ino32, (unsigned)sb.st_mode);
	else
		s1chk("1.164", "SKIP", "fhstat failed with %s, neither EIO nor ESTALE", strerror(e));
	return 0;
}

int
main(int argc, char **argv)
{
	if ((argc == 5 || argc == 6) && strcmp(argv[1], "cut") == 0)
		return cutcmd(argv[2], argv[3], atoi(argv[4]),
		    argc == 6 ? argv[5] : "1.164");
	if (argc == 4 && strcmp(argv[1], "test") == 0)
		return testcmd(argv[2], strtoull(argv[3], NULL, 10));
	errx(1, "usage: s4_164 cut RAWDEV BACKING BLK [ID] | test MNTDIR INO");
}
