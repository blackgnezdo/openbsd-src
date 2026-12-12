/*
 * nfshole DIR [N]: N times, on a fresh file: pwrite 0x1f000 bytes at 0,
 * pwrite 0x643b bytes at 0x22437 (past EOF, leaving a hole), then pread
 * 4K inside the hole.  Variants: plain; fsync after the first write; fsync
 * after the second write.  Prints how many reads failed and with which errno.
 */
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static unsigned char buf[0x30000], got[0x1000], zero[0x1000];

static void
variant(const char *dir, const char *name, int sync1, int sync2, int n)
{
	char path[1024];
	int i, fd, eio = 0, other = 0, wrong = 0, ok = 0, firste = 0;
	ssize_t r;

	for (i = 0; i < n; i++) {
		snprintf(path, sizeof(path), "%s/hole.%s.%d", dir, name, i);
		if ((fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644)) == -1)
			err(1, "open %s", path);
		if (pwrite(fd, buf, 0x1f000, 0) != 0x1f000)
			err(1, "pwrite 1");
		if (sync1)
			fsync(fd);
		if (pwrite(fd, buf + 7, 0x643b, 0x22437) != 0x643b)
			err(1, "pwrite 2");
		if (sync2)
			fsync(fd);
		errno = 0;
		r = pread(fd, got, sizeof(got), 0x20000);
		if (r == -1) {
			if (errno == EIO)
				eio++;
			else
				other++;
			if (firste == 0)
				firste = errno;
		} else if (r != sizeof(got) || memcmp(got, zero, sizeof(got)) != 0)
			wrong++;
		else
			ok++;
		close(fd);
		unlink(path);
	}
	printf("  %-22s n=%d ok=%d EIO=%d other-errno=%d wrong-data=%d (first errno %d)\n",
	    name, n, ok, eio, other, wrong, firste);
	fflush(stdout);
}

int
main(int argc, char **argv)
{
	int n, i;

	if (argc < 2)
		errx(2, "usage: nfshole DIR [N]");
	n = argc > 2 ? atoi(argv[2]) : 50;
	for (i = 0; i < (int)sizeof(buf); i++)
		buf[i] = 0x41 + i % 53;
	variant(argv[1], "plain", 0, 0, n);
	variant(argv[1], "fsync-after-1st", 1, 0, n);
	variant(argv[1], "fsync-after-2nd", 0, 1, n);
	return 0;
}
