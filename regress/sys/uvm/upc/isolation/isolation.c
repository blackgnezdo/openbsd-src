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

/* Verify disjoint synchronous writes and the retained file error. */
#include <sys/types.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	unsigned char page[4096], sector[512];
	const char *why;
	off_t physical;
	int device, backing, raw, error, failures = 0, rv;
	ssize_t n;

	if (argc != 5)
		errx(1, "usage: isolation vnd backing raw-disk data-sector");
	physical = strtonum(argv[4], 0, (16 * 1024 * 1024 / 512) - 1, &why);
	if (why != NULL)
		errx(1, "data sector %s is %s", argv[4], why);
	physical *= sizeof(sector);
	if ((raw = open(argv[3], O_RDONLY)) == -1)
		err(1, "%s", argv[3]);
	if ((backing = open(argv[2], O_RDONLY)) == -1)
		err(1, "%s", argv[2]);
	if ((device = open(argv[1], O_RDWR | O_SYNC)) == -1)
		err(1, "%s", argv[1]);

	memset(page, 0x5a, sizeof(page));
	n = pwrite(device, page, sizeof(page), 32768);
	error = n < 0 ? errno : 0;
	printf("first pwrite: %zd, errno %d\n", n, error);
	if (n != -1 || error != EIO)
		failures++;

	memset(page, 0xa6, sizeof(page));
	n = pwrite(device, page, sizeof(page), 262144);
	printf("disjoint pwrite: %zd, errno %d\n", n, n < 0 ? errno : 0);
	if (n != sizeof(page))
		failures++;

	rv = fsync(backing);
	error = rv < 0 ? errno : 0;
	printf("backing fsync: %d, errno %d\n", rv, error);
	if (rv != -1 || error != EIO)
		failures++;

	/* Bypass the backing vnode page cache while both descriptors are live. */
	n = pread(raw, sector, sizeof(sector), physical);
	if (n < 0)
		err(1, "read back failed sector");
	if ((size_t)n != sizeof(sector))
		errx(1, "short sector read");
	memset(page, 0x5a, sizeof(sector));
	if (memcmp(page, sector, sizeof(sector)) != 0)
		errx(1, "failed page at file offset 32768 was not rewritten");
	puts("file offset 32768 rewritten on disk after fsync");

	return (failures != 0);
}
