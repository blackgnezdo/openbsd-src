/*
 * nfsrace FILE [secs]: one thread pwrites 4K slots while another preads
 * them, on one fd, for secs seconds per variant; count read and write
 * errors by errno.  Variants: same slot; different 64K-apart slots;
 * reader on its own fd.
 */
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SLOT	4096
static int wfd, rfd, stop, roff_slot, woff_slot;
static long rops, wops, rerr[128], werr[128];

static void *
writer(void *a)
{
	static unsigned char b[SLOT];
	unsigned g = 0;

	while (!__atomic_load_n(&stop, __ATOMIC_RELAXED)) {
		memset(b, g++, sizeof(b));
		if (pwrite(wfd, b, SLOT, (off_t)woff_slot * 65536 + 100) != SLOT)
			werr[errno < 128 ? errno : 0]++;
		wops++;
	}
	return a;
}

static void *
reader(void *a)
{
	static unsigned char b[SLOT];

	while (!__atomic_load_n(&stop, __ATOMIC_RELAXED)) {
		if (pread(rfd, b, SLOT, (off_t)roff_slot * 65536 + 100) != SLOT)
			rerr[errno < 128 ? errno : 0]++;
		rops++;
	}
	return a;
}

static void
variant(const char *f, const char *name, int sep, int rs, int ws, int secs)
{
	static unsigned char z[4 * 65536];
	pthread_t tw, tr;
	int e;

	if ((wfd = open(f, O_RDWR | O_CREAT | O_TRUNC, 0644)) == -1)
		err(1, "open");
	if (pwrite(wfd, z, sizeof(z), 0) != sizeof(z))
		err(1, "init");
	rfd = sep ? open(f, O_RDONLY) : wfd;
	roff_slot = rs; woff_slot = ws;
	memset(rerr, 0, sizeof(rerr)); memset(werr, 0, sizeof(werr));
	rops = wops = 0; stop = 0;
	pthread_create(&tw, NULL, writer, NULL);
	pthread_create(&tr, NULL, reader, NULL);
	sleep(secs);
	__atomic_store_n(&stop, 1, __ATOMIC_RELAXED);
	pthread_join(tw, NULL); pthread_join(tr, NULL);
	printf("  %-22s reads=%ld writes=%ld", name, rops, wops);
	for (e = 0; e < 128; e++) {
		if (rerr[e]) printf(" read-%s=%ld", strerror(e), rerr[e]);
		if (werr[e]) printf(" write-%s=%ld", strerror(e), werr[e]);
	}
	printf("\n");
	fflush(stdout);
	if (sep) close(rfd);
	close(wfd);
}

int
main(int argc, char **argv)
{
	int secs;

	if (argc < 2)
		errx(2, "usage: nfsrace FILE [secs]");
	secs = argc > 2 ? atoi(argv[2]) : 5;
	variant(argv[1], "same slot, one fd", 0, 1, 1, secs);
	variant(argv[1], "other slot, one fd", 0, 0, 2, secs);
	variant(argv[1], "same slot, two fds", 1, 1, 1, secs);
	return 0;
}
