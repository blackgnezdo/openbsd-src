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

/* Verify synchronous zero-fill, sparse extension, and payload persistence. */
#include <sys/types.h>
#include <sys/stat.h>

#include <err.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BLOCK	16384
#define FAR	((off_t)5 * 1024 * 1024 * 1024 + 2 * BLOCK)

static void
checkblock(int fd, off_t off, int len, const unsigned char *want)
{
	unsigned char buf[BLOCK];

	if (pread(fd, buf, len, off) != len || memcmp(buf, want, len))
		errx(1, "bad data at %lld", (long long)off);
}

int
main(int argc, char **argv)
{
	struct stat st;
	unsigned char head[BLOCK] = {0}, tail[BLOCK] = {0}, zeros[BLOCK] = {0};
	unsigned char raw[BLOCK];
	const char *why;
	off_t off, rawsize;
	int file, disk, i, heads = 0, tails = 0, check;

	if (argc != 5)
		errx(1, "usage: growth write|remounted file raw-disk sectors");
	check = strcmp(argv[1], "remounted") == 0;
	if (!check && strcmp(argv[1], "write") != 0)
		errx(1, "invalid mode");
	rawsize = strtonum(argv[4], 1, INT32_MAX, &why) * 512;
	if (why != NULL)
		errx(1, "invalid disk size: %s", why);

	for (i = 0; i < 512; i++) {
		head[i] = (i * 13 + 32) & 0xff;
		head[8192 + i] = (i * 19 + 33) & 0xff;
		tail[8192 + i] = (i * 23 + 35) & 0xff;
	}

	if ((file = open(argv[2], check ? O_RDONLY :
	    O_RDWR | O_SYNC | O_CREAT | O_EXCL, 0600)) == -1)
		err(1, "open file");
	if (!check) {
		if (pwrite(file, head, 512, 0) != 512 ||
		    pwrite(file, head + 8192, 512, 8192) != 512 ||
		    pwrite(file, tail + 8192, 512, FAR + 8192) != 512)
			err(1, "synchronous extension");
	}

	if (fstat(file, &st) == -1 || st.st_size != FAR + 8192 + 512)
		errx(1, "wrong sparse EOF");
	checkblock(file, 0, BLOCK, head);
	checkblock(file, BLOCK, BLOCK, zeros);
	checkblock(file, FAR - BLOCK, BLOCK, zeros);
	checkblock(file, FAR, 8192 + 512, tail);
	if (check) {
		puts("remounted sparse file retained zeroes and both ranges");
		return 0;
	}

	/* Read durable data independently, before unmount or another fsync. */
	if ((disk = open(argv[3], O_RDONLY)) == -1)
		err(1, "raw disk");
	for (off = 0; off + BLOCK <= rawsize; off += BLOCK) {
		if (pread(disk, raw, BLOCK, off) != BLOCK)
			err(1, "raw block");
		if (!memcmp(raw, head, sizeof(head)))
			heads++;
		if (!memcmp(raw, tail, 8192 + 512))
			tails++;
	}
	if (heads != 1 || tails != 1)
		errx(1, "raw sparse extents not unique (%d, %d)", heads, tails);
	puts("synchronous writes persisted the old tail and sparse target");
	return 0;
}
