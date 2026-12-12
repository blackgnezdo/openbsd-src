/*
 * Copyright (c) 2026 Chris Cappuccio
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/* Check provider return against the raw outer FFS image and a reopened file. */
#include <sys/param.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <dev/vndioctl.h>
#include <ufs/ufs/dinode.h>
#include <ufs/ffs/fs.h>

#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BS 8192
#define BYTES 12288
#define SECTOR 512
union block {
	struct fs fs;
	struct ufs1_dinode ino1[BS / sizeof(struct ufs1_dinode)];
	struct ufs2_dinode ino2[BS / sizeof(struct ufs2_dinode)];
	int32_t ptr1[BS / sizeof(int32_t)];
	int64_t ptr2[BS / sizeof(int64_t)];
	unsigned char bytes[BS];
};

static void
readat(int fd, void *p, size_t size, off_t off)
{
	ssize_t got = pread(fd, p, size, off);

	if (got == -1)
		err(1, "pread at %lld", (long long)off);
	if ((size_t)got != size)
		errx(1, "short read at %lld", (long long)off);
}

static void
writeat(int fd, const void *p, size_t size, off_t off)
{
	ssize_t got = pwrite(fd, p, size, off);

	if (got == -1)
		err(1, "pwrite at %lld", (long long)off);
	if ((size_t)got != size)
		errx(1, "short write at %lld", (long long)off);
}

static int
opened(const char *file, int flags)
{
	int fd = open(file, flags | O_NOFOLLOW, 0600);

	if (fd == -1)
		err(1, "%s", file);
	return fd;
}

/* Check the live backing inode on the device used by this operation. */
static void
identity(int raw, const char *file)
{
	struct vnd_user vu;
	struct stat st, dev;

	memset(&vu, 0, sizeof(vu));
	vu.vnu_unit = -1;
	if (fstat(raw, &dev) == -1 || lstat(file, &st) == -1 ||
	    ioctl(raw, VNDIOCGET, &vu) == -1)
		err(1, "verify vnd backing");
	if (!S_ISCHR(dev.st_mode) || !S_ISREG(st.st_mode) ||
	    st.st_dev != vu.vnu_dev || st.st_ino != vu.vnu_ino)
		errx(1, "vnd backing identity changed");
}

static int64_t
pointer(int fmt, const union block *b, int index)
{
	return fmt == 1 ? b->ptr1[index] : b->ptr2[index];
}

static void
checkbytes(const unsigned char *p, const unsigned char *expected, size_t n)
{
	if (memcmp(p, expected, n) != 0)
		errx(1, "data mismatch");
}

static void
snapshot(int raw, const char *file, int fmt, int returned, const unsigned char *payload,
    const unsigned char *prefix)
{
	union block sb, ib, root, leaf;
	unsigned char data[2 * BS];
	struct fs *fs = &sb.fs;
	struct stat st;
	int i, slot, fan, index;
	int64_t parent, child, blk;
	off_t off;

	if (lstat(file, &st) == -1)
		err(1, "lstat backing");
	readat(raw, sb.bytes, BS, fmt == 1 ? SBLOCK_UFS1 : SBLOCK_UFS2);
	if (fs->fs_magic != (fmt == 1 ? FS_UFS1_MAGIC : FS_UFS2_MAGIC) ||
	    fs->fs_bsize != BS || fs->fs_fsize != 1024)
		errx(1, "unexpected outer filesystem geometry");

	fan = NINDIR(fs);
	off = (off_t)ino_to_fsba(fs, st.st_ino) * fs->fs_fsize;
	readat(raw, ib.bytes, BS, off);
	slot = ino_to_fsbo(fs, st.st_ino);
	parent = fmt == 1 ? ib.ino1[slot].di_ib[1] : ib.ino2[slot].di_ib[1];
	if (parent <= 0)
		errx(1, "seeded double-indirect root absent");
	readat(raw, root.bytes, BS, parent * fs->fs_fsize);
	if (pointer(fmt, &root, 3) <= 0)
		errx(1, "existing sibling absent");

	for (i = 0; i < 2; i++) {
		child = pointer(fmt, &root, i);
		if (!returned) {
			if (child != 0)
				errx(1, "initial range was allocated");
			continue;
		}
		if (child <= 0)
			errx(1, "child %d missing at provider return", i);
		readat(raw, leaf.bytes, BS, child * fs->fs_fsize);
		index = i == 0 ? fan - 1 : 0;
		blk = pointer(fmt, &leaf, index);
		if (blk <= 0)
			errx(1, "leaf %d missing data block", i);
		readat(raw, data + i * BS, BS, blk * fs->fs_fsize);
	}

	if (returned) {
		checkbytes(data, prefix, SECTOR);
		checkbytes(data + SECTOR, payload, BYTES);
	}
}

int
main(int argc, char **argv)
{
	unsigned char payload[BYTES], buf[BYTES], prefix[SECTOR], zero[SECTOR] = {0};
	const char *op, *file;
	int fmt, fd, raw;
	off_t first, end, fan;
	size_t i;

	if (argc < 4)
		errx(1, "operation, format and backing path required");
	op = argv[1];
	if (strcmp(argv[2], "1") != 0 && strcmp(argv[2], "2") != 0)
		errx(1, "format must be 1 or 2");
	fmt = atoi(argv[2]);
	file = argv[3];

	fan = BS / (fmt == 1 ? 4 : 8);
	first = (NDADDR + 2 * fan - 1) * BS + SECTOR;
	end = (NDADDR + 4 * fan + 1) * BS;
	for (i = 0; i < sizeof(payload); i++)
		payload[i] = i * 43 + (i >> 7) * 13 + fmt * 41;
	memset(prefix, 0x60 + fmt, sizeof(prefix));

	if (!strcmp(op, "init") && argc == 4) {
		fd = opened(file, O_RDWR | O_CREAT | O_EXCL);
		if (ftruncate(fd, end) == -1)
			err(1, "ftruncate");
		writeat(fd, prefix, SECTOR, end - SECTOR);
		if (fsync(fd) == -1)
			err(1, "fsync seed");
	} else if (!strcmp(op, "prepare") && argc == 4) {
		fd = opened(file, O_RDWR);
		writeat(fd, prefix, SECTOR, first - SECTOR);
	} else if (!strcmp(op, "write") && argc == 5) {
		fd = opened(argv[4], O_RDWR);
		identity(fd, file);
		writeat(fd, payload, sizeof(payload), first);
	} else if ((!strcmp(op, "before") || !strcmp(op, "returned")) && argc == 6) {
		fd = opened(argv[4], O_RDONLY);
		identity(fd, argv[5]);
		snapshot(fd, file, fmt, !strcmp(op, "returned"), payload, prefix);
	} else if (!strcmp(op, "read") && argc == 4) {
		fd = opened(file, O_RDONLY);
		readat(fd, buf, sizeof(buf), first);
		checkbytes(buf, payload, sizeof(buf));
		readat(fd, buf, SECTOR, first - SECTOR);
		checkbytes(buf, prefix, SECTOR);
		readat(fd, buf, SECTOR, first + BYTES);
		checkbytes(buf, zero, SECTOR);
		readat(fd, buf, SECTOR, end - SECTOR);
		checkbytes(buf, prefix, SECTOR);
	} else if (!strcmp(op, "identity") && argc == 5) {
		raw = opened(argv[4], O_RDONLY);
		identity(raw, file);
		return close(raw) == -1;
	} else
		errx(1, "invalid arguments");

	if (close(fd) == -1)
		err(1, "close");
	return 0;
}
