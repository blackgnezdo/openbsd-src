/*
 * 1.05 and 1.212: FFS data write errors.  The filesystem is on a vnd whose
 * backing file lives on a full filesystem: writes to blocks of the backing
 * file that were never written fail (ENOSPC), writes to blocks that exist
 * (inode blocks, cylinder groups) still work.
 *
 * usage:
 *   s1_ffsw sync FILE        1.05: FILE exists and is empty.  O_SYNC write of
 *                            one block that has to be allocated.
 *   s1_ffsw prep DIR N       1.212: create N files of 100 bytes (fsync'ed),
 *                            so their fragments share a block.
 *   s1_ffsw ext DIR N        1.212: O_SYNC write of 100 bytes at 8192 in each
 *                            file (lbn 1); the last fragment has to be
 *                            extended to a full block first.
 *
 * 1.05   stock: write() returns the full count (the bwrite() error is dropped)
 *        patched: write() fails
 * 1.212  stock: write() returns 100 although the extension block could not
 *        be written
 *        patched: write() fails and the file size is still 8192, the value
 *        ffs1_balloc() set before the failed extension write, so the failure
 *        came from the extension and not from the data block (1.05)
 */
#include "s1_common.h"

#define BS	8192

static int
do105(const char *file)
{
	static char buf[BS];
	ssize_t n;
	int fd, e;

	memset(buf, 0x77, sizeof buf);
	if ((fd = open(file, O_WRONLY | O_SYNC)) == -1) {
		s1chk("1.05", "SKIP", "open: %s", strerror(errno));
		return 0;
	}
	errno = 0;
	n = write(fd, buf, sizeof buf);
	e = errno;
	s1info("O_SYNC write of %d bytes returned %zd (%s)", BS, n,
	    n < 0 ? strerror(e) : "ok");
	if (n == BS)
		s1chk("1.05", "BUG", "O_SYNC write returned %zd although the block could not be written", n);
	else if (n == -1)
		s1chk("1.05", "OK", "O_SYNC write failed: %s", strerror(e));
	else
		s1chk("1.05", "SKIP", "short write %zd", n);
	close(fd);
	return 0;
}

static int
doprep(const char *dir, int nf)
{
	char path[PATH_MAX], buf[100];
	int fd, i;

	memset(buf, 0x31, sizeof buf);
	for (i = 0; i < nf; i++) {
		snprintf(path, sizeof path, "%s/e%02d", dir, i);
		if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600)) == -1 ||
		    write(fd, buf, sizeof buf) != sizeof buf || fsync(fd) == -1)
			err(1, "prep %s", path);
		close(fd);
	}
	sync();
	return 0;
}

static int
doext(const char *dir, int nf)
{
	char path[PATH_MAX], buf[100];
	struct stat sb;
	int fd, i, ok = 0, extfail = 0, datafail = 0, e = 0;
	off_t sz;
	ssize_t n;

	memset(buf, 0x32, sizeof buf);
	for (i = 0; i < nf; i++) {
		snprintf(path, sizeof path, "%s/e%02d", dir, i);
		if ((fd = open(path, O_WRONLY | O_SYNC)) == -1)
			err(1, "open %s", path);
		errno = 0;
		n = pwrite(fd, buf, sizeof buf, BS);
		e = errno;
		sz = fstat(fd, &sb) == 0 ? sb.st_size : -1;
		close(fd);
		if (n == sizeof buf)
			ok++;
		else if (n == -1 && sz == BS)
			extfail++;
		else if (n == -1)
			datafail++;
		s1info("%s: pwrite %zd (%s), size now %lld", path, n,
		    n < 0 ? strerror(e) : "ok", (long long)sz);
	}
	if (extfail > 0)
		s1chk("1.212", "OK", "%d of %d writes failed in the fragment extension (size stayed 8192), %d succeeded, %d failed later",
		    extfail, nf, ok, datafail);
	else if (ok == nf)
		s1chk("1.212", "BUG", "all %d writes succeeded although moved fragments could not be written", nf);
	else
		s1chk("1.212", "SKIP", "%d writes failed on the data block only, %d succeeded: the extension write did not fail here",
		    datafail, ok);
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc == 3 && strcmp(argv[1], "sync") == 0)
		return do105(argv[2]);
	if (argc == 4 && strcmp(argv[1], "prep") == 0)
		return doprep(argv[2], atoi(argv[3]));
	if (argc == 4 && strcmp(argv[1], "ext") == 0)
		return doext(argv[2], atoi(argv[3]));
	errx(1, "usage: s1_ffsw sync FILE | prep DIR N | ext DIR N");
}
