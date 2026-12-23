/*
 * x.2: ffs_checkrange() must reject the first inode that lazy UFS2 inode
 * initialization has not written yet, inode cg * fs_ipg + cg_initediblk.
 *
 * usage: s5_x2 plant RAWDEV SECRETINO GEN
 *            RAWDEV (e.g. /dev/rvnd0a) holds an unmounted UFS2 filesystem.
 *            Read cg_initediblk of cylinder group 0, copy the dinode of
 *            SECRETINO (a regular file with known contents) into the slot of
 *            inode T = cg_initediblk (never initialized), with generation
 *            GEN.  Prints "PREP ino=T".  A failure prints "S1CHK x.2 SKIP".
 *        s5_x2 test MNTDIR INO GEN SECRET
 *            MNTDIR: that filesystem, mounted read-only.  fhopen() of a
 *            handle naming inode INO with generation GEN; ffs_fhtovp()
 *            calls ffs_checkrange() before ffs_vget().
 *
 * stock:   the boundary inode passes ffs_checkrange(); ffs_vget() builds it
 *          from the planted bytes, the handle opens and reads SECRET
 *          through an inode the filesystem never allocated -> BUG
 * patched: ESTALE from ffs_checkrange() -> OK
 */
#include "s4_ffs.h"

static int
plant(const char *raw, unsigned long long secret, unsigned gen)
{
	struct fs *fs;
	struct cg *cgp;
	struct ufs2_dinode din;
	off_t poff, soff, toff;
	char *cgbuf, *sblk, *tblk;
	unsigned long long t;
	int fd;

	if ((fd = s4_open_fs(raw, &poff)) == -1) {
		s1chk("x.2", "SKIP", "%s", s4_why);
		return 0;
	}
	close(fd);
	fs = S4FS;
	if (fs->fs_magic != FS_UFS2_MAGIC) {
		s1chk("x.2", "SKIP", "not UFS2 (magic 0x%x)", (unsigned)fs->fs_magic);
		return 0;
	}
	if ((fd = open(raw, O_RDWR)) == -1) {
		s1chk("x.2", "SKIP", "open %s rw: %s", raw, strerror(errno));
		return 0;
	}
	/* raw device: whole, sector-aligned blocks only */
	if ((cgbuf = malloc(fs->fs_bsize)) == NULL ||
	    (sblk = malloc(fs->fs_bsize)) == NULL ||
	    (tblk = malloc(fs->fs_bsize)) == NULL)
		err(1, "malloc");
	if (pread(fd, cgbuf, fs->fs_bsize,
	    (off_t)cgtod(fs, 0) * fs->fs_fsize) != fs->fs_bsize) {
		s1chk("x.2", "SKIP", "read cg 0: %s", strerror(errno));
		return 0;
	}
	cgp = (struct cg *)cgbuf;
	if (!cg_chkmagic(cgp)) {
		s1chk("x.2", "SKIP", "cg 0 has a bad magic number");
		return 0;
	}
	t = cgp->cg_initediblk;
	s1info("fs: bsize %d fsize %d ipg %d inopb %d; cg 0: initediblk %u, niblk %u",
	    (int)fs->fs_bsize, (int)fs->fs_fsize, (int)fs->fs_ipg,
	    (int)INOPB(fs), (unsigned)cgp->cg_initediblk,
	    (unsigned)cgp->cg_ffs2_niblk);
	if (t >= fs->fs_ipg || t <= secret) {
		s1chk("x.2", "SKIP", "no uninitialized inode in cg 0 above the secret file (initediblk %llu, ipg %d, secret %llu)",
		    t, (int)fs->fs_ipg, secret);
		return 0;
	}
	soff = (off_t)ino_to_fsba(fs, secret) * fs->fs_fsize;
	toff = (off_t)ino_to_fsba(fs, t) * fs->fs_fsize;
	if (pread(fd, sblk, fs->fs_bsize, soff) != fs->fs_bsize ||
	    pread(fd, tblk, fs->fs_bsize, toff) != fs->fs_bsize) {
		s1chk("x.2", "SKIP", "read inode blocks: %s", strerror(errno));
		return 0;
	}
	memcpy(&din, sblk + ino_to_fsbo(fs, secret) * sizeof din, sizeof din);
	if ((din.di_mode & IFMT) != IFREG || din.di_size == 0) {
		s1chk("x.2", "SKIP", "inode %llu is not a non-empty regular file (mode 0%o)",
		    secret, (unsigned)din.di_mode);
		return 0;
	}
	din.di_gen = gen;
	memcpy(tblk + ino_to_fsbo(fs, t) * sizeof din, &din, sizeof din);
	if (pwrite(fd, tblk, fs->fs_bsize, toff) != fs->fs_bsize) {
		s1chk("x.2", "SKIP", "write dinode %llu: %s", t, strerror(errno));
		return 0;
	}
	fsync(fd);
	close(fd);
	s1info("copied dinode %llu (size %lld) into uninitialized slot %llu, gen 0x%x",
	    secret, (long long)din.di_size, t, gen);
	printf("PREP ino=%llu\n", t);
	fflush(stdout);
	return 0;
}

static int
test(const char *dir, unsigned long long ino, unsigned gen, const char *secret)
{
	fhandle_t fh, fh2;
	struct stat sb;
	u_int32_t ino32 = ino, gen32 = gen;
	char buf[256];
	ssize_t n;
	int fd, e;

	if (getfh(dir, &fh) == -1) {
		s1chk("x.2", "SKIP", "getfh %s: %s", dir, strerror(errno));
		return 0;
	}
	if (fhstat(&fh, &sb) == -1) {
		s1chk("x.2", "SKIP", "control: fhstat of %s itself failed: %s",
		    dir, strerror(errno));
		return 0;
	}
	fh2 = fh;
	memcpy(fh2.fh_fid.fid_data, &ino32, sizeof ino32);
	memcpy(fh2.fh_fid.fid_data + sizeof ino32, &gen32, sizeof gen32);
	errno = 0;
	fd = fhopen(&fh2, O_RDONLY);
	e = errno;
	s1info("fhopen(inode %u, gen 0x%x) -> %d (%s)", (unsigned)ino32,
	    gen, fd, fd == -1 ? strerror(e) : "ok");
	if (fd == -1 && e == ESTALE) {
		s1chk("x.2", "OK", "inode %u (first uninitialized) rejected: ESTALE",
		    (unsigned)ino32);
		return 0;
	}
	if (fd == -1) {
		s1chk("x.2", "SKIP", "fhopen failed with %s, not ESTALE", strerror(e));
		return 0;
	}
	memset(buf, 0, sizeof buf);
	n = read(fd, buf, sizeof buf - 1);
	close(fd);
	s1info("read %lld bytes: \"%.40s\"", (long long)n, n > 0 ? buf : "");
	if (n > 0 && strncmp(buf, secret, strlen(secret)) == 0)
		s1chk("x.2", "BUG", "inode %u, never initialized, opened by file handle and read another file's data",
		    (unsigned)ino32);
	else
		s1chk("x.2", "BUG", "inode %u, never initialized, opened by file handle (read %lld bytes)",
		    (unsigned)ino32, (long long)n);
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc == 5 && strcmp(argv[1], "plant") == 0)
		return plant(argv[2], strtoull(argv[3], NULL, 10),
		    (unsigned)strtoul(argv[4], NULL, 0));
	if (argc == 6 && strcmp(argv[1], "test") == 0)
		return test(argv[2], strtoull(argv[3], NULL, 10),
		    (unsigned)strtoul(argv[4], NULL, 0), argv[5]);
	errx(1, "usage: s5_x2 plant RAWDEV SECRETINO GEN | test MNTDIR INO GEN SECRET");
}
