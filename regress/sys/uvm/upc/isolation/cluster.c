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

/* Retain and rewrite all four pages after a single rejected device request. */
#include <sys/types.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BLOCK 16384
#define START 32768
#define NPAGES 4

static void
readat(int fd, void *p, size_t n, off_t off)
{
	ssize_t count = pread(fd, p, n, off);

	if (count == -1)
		err(1, "pread");
	if ((size_t)count != n)
		errx(1, "short read");
}

static int
checkpages(const unsigned char *actual, const unsigned char *expected,
    const char *phase)
{
	size_t offset;
	int errors = 0;

	for (offset = 0; offset < BLOCK; offset += BLOCK / NPAGES) {
		if (memcmp(actual + offset, expected + offset, BLOCK / NPAGES)) {
			warnx("%s: page at %zu differs", phase, START + offset);
			errors++;
		}
	}
	printf("%s: %d of %d pages match\n", phase, NPAGES - errors, NPAGES);
	return errors;
}

int
main(int argc, char **argv)
{
	unsigned char old[BLOCK], expected[BLOCK], check[BLOCK];
	int backing, writer, raw, error, rv, failed = 0;
	const char *why;
	off_t physical;
	ssize_t count;
	size_t i;

	if (argc != 5 && (argc != 6 || strcmp(argv[5], "rewrite")))
		errx(1, "usage: cluster writer backing raw-disk data-sector"
		    " [rewrite]");
	if (getpagesize() != BLOCK / NPAGES)
		errx(1, "test requires four 4 KiB pages");
	physical = strtonum(argv[4], 0, 32767 - BLOCK / 512, &why) * 512;
	if (why != NULL)
		errx(1, "bad fixture sector: %s", why);

	if ((backing = open(argv[2], O_RDONLY)) == -1 ||
	    (writer = open(argv[1], O_RDWR | O_SYNC)) == -1 ||
	    (raw = open(argv[3], O_RDONLY)) == -1)
		err(1, "open test files");
	readat(backing, old, sizeof(old), START);
	readat(raw, check, sizeof(check), physical);
	if (memcmp(old, check, BLOCK))
		errx(1, "expected physically contiguous fixture block");

	for (i = 0; i < sizeof(expected); i++)
		expected[i] = old[i] ^ (0xa1 + i / (BLOCK / NPAGES));
	count = pwrite(writer, expected, BLOCK, START);
	error = count == -1 ? errno : 0;
	printf("first synchronous pwrite %zd errno %d\n", count, error);
	if (count != -1 || error != EIO)
		failed = 1;
	readat(raw, check, BLOCK, physical);
	failed |= checkpages(check, old, "raw disk before retry");
	readat(backing, check, BLOCK, START);
	failed |= checkpages(check, expected, "cached data before retry");

	/* The first case relies on fsync alone to rewrite dirty data. */
	if (argc == 6) {
		count = pwrite(writer, expected, BLOCK, START);
		error = count == -1 ? errno : 0;
		printf("retry synchronous pwrite %zd errno %d\n", count, error);
		if (count != BLOCK)
			failed = 1;
		readat(raw, check, BLOCK, physical);
		failed |= checkpages(check, expected, "raw disk after pwrite");
	}

	/* A successful rewrite must preserve the previously recorded EIO. */
	rv = fsync(backing);
	error = rv == -1 ? errno : 0;
	printf("first fsync %d errno %d\n", rv, error);
	if (rv != -1 || error != EIO)
		failed = 1;
	readat(raw, check, BLOCK, physical);
	failed |= checkpages(check, expected, "raw disk after retry");

	rv = fsync(backing);
	error = rv == -1 ? errno : 0;
	printf("second fsync %d errno %d\n", rv, error);
	if (rv != 0)
		failed = 1;
	return failed != 0;
}
