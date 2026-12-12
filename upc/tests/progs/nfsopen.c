/*
 * nfsopen DIR [N]: N times on a fresh file: open O_RDWR|O_CREAT|O_TRUNC,
 * pwrite SIZE bytes, then open the file again (O_RDONLY) and fstat it.
 * Count errors by errno, for several sizes, with and without fsync first.
 */
#include <sys/stat.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static unsigned char buf[1 << 20];

static void
variant(const char *dir, size_t size, int dosync, int n)
{
	char path[1024];
	struct stat st;
	int i, fd, fd2, ok = 0, oerr[128] = { 0 }, serr[128] = { 0 }, e;

	for (i = 0; i < n; i++) {
		snprintf(path, sizeof(path), "%s/open.%zu.%d", dir, size, i);
		if ((fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644)) == -1)
			err(1, "open %s", path);
		if (pwrite(fd, buf, size, 0) != (ssize_t)size)
			err(1, "pwrite");
		if (dosync)
			fsync(fd);
		if ((fd2 = open(path, O_RDONLY)) == -1)
			oerr[errno < 128 ? errno : 0]++;
		else {
			if (fstat(fd2, &st) == -1)
				serr[errno < 128 ? errno : 0]++;
			else
				ok++;
			close(fd2);
		}
		close(fd);
		unlink(path);
	}
	printf("  size %7zu %-8s n=%d ok=%d", size, dosync ? "fsync" : "no-fsync", n, ok);
	for (e = 0; e < 128; e++) {
		if (oerr[e]) printf(" open-%s=%d", strerror(e), oerr[e]);
		if (serr[e]) printf(" fstat-%s=%d", strerror(e), serr[e]);
	}
	printf("\n");
	fflush(stdout);
}

int
main(int argc, char **argv)
{
	size_t sizes[] = { 512, 4096, 65536, 262144, 1048576 };
	int n, i, s;

	if (argc < 2)
		errx(2, "usage: nfsopen DIR [N]");
	n = argc > 2 ? atoi(argv[2]) : 50;
	for (i = 0; i < 5; i++)
		for (s = 0; s < 2; s++)
			variant(argv[1], sizes[i], s, n);
	return 0;
}
