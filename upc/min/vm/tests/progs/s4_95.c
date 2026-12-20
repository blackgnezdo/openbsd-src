/*
 * 1.95: ffs_read() must not copy bytes beyond the valid prefix of a short
 * buffer read (b_resid != 0 without an error), counted from the START of the
 * block, not from the offset in the block.
 *
 * usage: s4_95 write FILE
 *            5 blocks of 8192 bytes; every 512-byte sector starts with
 *            "S495" and its sector number, the rest is 0xa5
 *        s4_95 cut RAWDEV BACKING
 *            (FFS unmounted) find logical block 3 of the file on the vnd,
 *            truncate the backing file of the vnd after the first 512 bytes
 *            of that block: a read of the whole block returns 512 bytes
 *            without an error
 *        s4_95 read FILE
 *            (FFS mounted read-only) pread() of 100 bytes at offset
 *            3 * 8192 + 1024, in the unread part of the block
 *
 * stock:   size = bsize - b_resid = 512 is compared with xfersize (100)
 *          only: the 100 bytes are copied from b_data + 1024, unread stale
 *          buffer contents, and the read returns 100
 * patched: the valid prefix (512) is not beyond the offset (1024): the read
 *          stops and returns 0
 */
#include "s1_common.h"
#include <sys/mount.h>
#include <ufs/ufs/dinode.h>
#include <ufs/ffs/fs.h>
#include "s4_ffs.h"

#define BLK	8192
#define NBLK	5
#define SEC	512
#define TARGET	3

static int
writecmd(const char *file)
{
	unsigned char buf[BLK];
	u_int32_t idx;
	int fd, b, s;

	if ((fd = open(file, O_WRONLY | O_CREAT | O_TRUNC, 0644)) == -1) {
		s1chk("1.95", "SKIP", "create %s: %s", file, strerror(errno));
		return 0;
	}
	for (b = 0; b < NBLK; b++) {
		memset(buf, 0xa5, sizeof buf);
		for (s = 0; s < BLK / SEC; s++) {
			idx = b * (BLK / SEC) + s;
			memcpy(buf + s * SEC, "S495", 4);
			memcpy(buf + s * SEC + 4, &idx, sizeof idx);
		}
		if (write(fd, buf, sizeof buf) != sizeof buf) {
			s1chk("1.95", "SKIP", "write: %s", strerror(errno));
			close(fd);
			return 0;
		}
	}
	if (fsync(fd) == -1) {
		s1chk("1.95", "SKIP", "fsync: %s", strerror(errno));
		close(fd);
		return 0;
	}
	close(fd);
	return 0;
}

/* sector number tagged at SEC-byte unit s of buf, or -1 */
static long long
tag(const unsigned char *sec)
{
	u_int32_t idx;

	if (memcmp(sec, "S495", 4) != 0)
		return -1;
	memcpy(&idx, sec + 4, sizeof idx);
	return idx;
}

static int
cutcmd(const char *raw, const char *backing)
{
	static unsigned char chunk[65536];
	unsigned char last[SEC];
	off_t poff, off, found = -1;
	ssize_t n;
	int fd, i;
	const long long want = TARGET * (BLK / SEC);

	if ((fd = s4_open_fs(raw, &poff)) == -1) {
		s1chk("1.95", "SKIP", "%s", s4_why);
		return 0;
	}
	if ((int)S4FS->fs_bsize != BLK) {
		s1chk("1.95", "SKIP", "fs_bsize is %d, not %d", (int)S4FS->fs_bsize, BLK);
		return 0;
	}
	/* the file was written to an empty filesystem: look near its start */
	for (off = 0; off < 6 * 1024 * 1024 && found == -1; off += sizeof chunk) {
		n = pread(fd, chunk, sizeof chunk, off);
		if (n <= 0)
			break;
		for (i = 0; i + SEC <= n; i += SEC)
			if (tag(chunk + i) == want) {
				found = off + i;
				break;
			}
	}
	if (found == -1) {
		s1chk("1.95", "SKIP", "block %d of the file was not found in the first 6 MB of the vnd", TARGET);
		return 0;
	}
	if (found % BLK != 0 ||
	    pread(fd, last, SEC, found + BLK - SEC) != SEC ||
	    tag(last) != want + BLK / SEC - 1) {
		s1chk("1.95", "SKIP", "block %d at %lld is not a whole, aligned file system block", TARGET, (long long)found);
		return 0;
	}
	if (s4_cut(backing, poff + found + SEC) == -1) {
		s1chk("1.95", "SKIP", "%s", s4_why);
		return 0;
	}
	{
		char *buf = malloc(BLK);

		if (buf != NULL) {
			n = pread(fd, buf, BLK, found);
			s1info("raw read of the block (%d bytes) returned %lld (errno %d)",
			    BLK, (long long)n, n == -1 ? errno : 0);
			free(buf);
		}
	}
	close(fd);
	s1info("block %d of the file is at %lld in the partition (partition at %lld in the vnd), backing file cut after its first %d bytes",
	    TARGET, (long long)found, (long long)poff, SEC);
	printf("PREP block=%lld\n", (long long)found);
	fflush(stdout);
	return 0;
}

static int
readcmd(const char *file)
{
	unsigned char buf[100];
	ssize_t n;
	int fd, i, nz = 0;
	off_t off = (off_t)TARGET * BLK + 1024;

	if ((fd = open(file, O_RDONLY)) == -1) {
		s1chk("1.95", "SKIP", "open %s: %s", file, strerror(errno));
		return 0;
	}
	/* control: block 0 is intact and holds the first sector tag */
	if (pread(fd, buf, sizeof buf, 0) != (ssize_t)sizeof buf ||
	    memcmp(buf, "S495", 4) != 0) {
		s1chk("1.95", "SKIP", "control read of block 0 failed (%s)", strerror(errno));
		return 0;
	}
	memset(buf, 0, sizeof buf);
	errno = 0;
	n = pread(fd, buf, sizeof buf, off);
	s1info("pread(%d bytes at %lld) -> %lld (errno %d)", (int)sizeof buf,
	    (long long)off, (long long)n, n == -1 ? errno : 0);
	if (n > 0) {
		for (i = 0; i < n; i++)
			if (buf[i] != 0)
				nz++;
		s1info("first bytes 0x%02x 0x%02x 0x%02x 0x%02x, %d of %d nonzero",
		    buf[0], buf[1], buf[2], buf[3], nz, (int)n);
	}
	if (n == 0)
		s1chk("1.95", "OK", "the read at offset 1024 of a block with 512 valid bytes returned 0 bytes");
	else if (n > 0)
		s1chk("1.95", "BUG", "the read returned %lld bytes copied from beyond the 512 valid bytes of the block (offset 1024)", (long long)n);
	else
		s1chk("1.95", "SKIP", "pread failed: %s", strerror(errno));
	close(fd);
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc == 3 && strcmp(argv[1], "write") == 0)
		return writecmd(argv[2]);
	if (argc == 4 && strcmp(argv[1], "cut") == 0)
		return cutcmd(argv[2], argv[3]);
	if (argc == 3 && strcmp(argv[1], "read") == 0)
		return readcmd(argv[2]);
	errx(1, "usage: s4_95 write FILE | cut RAWDEV BACKING | read FILE");
}
