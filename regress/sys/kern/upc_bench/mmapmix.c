/* $OpenBSD$ */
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

/*
 * mmapmix: one writer and many readers on the same file, through
 * different interfaces, checking that each side sees the other's data.
 *
 * Default: the writer uses pwrite(2) and the readers read a MAP_SHARED
 * mapping. With -R the writer stores through the mapping and the readers
 * use pread(2).
 *
 * Every block starts with a header holding its offset and a generation.
 * The writer stores a block's generation after its write completes.
 * A reader loads the saved generation first, then reads the block:
 * the block must show at least that generation. An older one is stale.
 * After the run every block is compared between pread(2) and the mapping.
 *
 * usage: mmapmix [-R] [-b blocks] [-r readers] [-s seconds] file
 */

#include <sys/mman.h>
#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define BLKSZ	4096

struct hdr {
	uint64_t	off;
	uint64_t	gen;
};

struct reader {
	pthread_t	 thr;
	uint64_t	 rnd;
	uint64_t	 reads;
	uint64_t	 stale;
	uint64_t	 misplaced;
} __attribute__((aligned(64)));

static int			 fd, reverse;
static size_t			 nblocks;
static char			*map;
static _Atomic uint64_t		*published;
static atomic_int		 go, stop;
static uint64_t			 writes;

/* Marsaglia's xorshift64 generator with shifts 13, 7 and 17. */
static uint64_t
next_rnd(uint64_t *s)
{
	uint64_t x = *s;

	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	return (*s = x);
}

static void
fill(char *buf, size_t b, uint64_t gen)
{
	struct hdr h = { b * BLKSZ, gen };

	memset(buf, (int)(gen & 0xff), BLKSZ);
	memcpy(buf, &h, sizeof(h));
}

static void *
writer(void *arg)
{
	char buf[BLKSZ];
	uint64_t rnd = 0x2545f4914f6cdd1dULL, gen;
	size_t b;

	(void)arg;
	while (atomic_load(&go) == 0)
		;

	while (atomic_load_explicit(&stop, memory_order_relaxed) == 0) {
		b = next_rnd(&rnd) % nblocks;
		gen = atomic_load_explicit(&published[b],
		    memory_order_relaxed) + 1;
		fill(buf, b, gen);
		if (reverse)
			memcpy(map + b * BLKSZ, buf, BLKSZ);
		else if (pwrite(fd, buf, BLKSZ, (off_t)b * BLKSZ) != BLKSZ)
			err(1, "pwrite");
		atomic_store_explicit(&published[b], gen,
		    memory_order_release);
		writes++;
	}
	return NULL;
}

static void *
reader(void *arg)
{
	struct reader *r = arg;
	struct hdr h;
	volatile uint64_t *p;
	uint64_t want;
	size_t b;

	while (atomic_load(&go) == 0)
		;

	while (atomic_load_explicit(&stop, memory_order_relaxed) == 0) {
		b = next_rnd(&r->rnd) % nblocks;
		want = atomic_load_explicit(&published[b],
		    memory_order_acquire);
		if (reverse) {
			if (pread(fd, &h, sizeof(h), (off_t)b * BLKSZ) !=
			    sizeof(h))
				err(1, "pread");
		} else {
			p = (volatile uint64_t *)(map + b * BLKSZ);
			h.off = p[0];
			h.gen = p[1];
		}
		if (h.off != b * BLKSZ)
			r->misplaced++;
		else if (h.gen < want)
			r->stale++;
		r->reads++;
	}
	return NULL;
}

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void
usage(void)
{
	fprintf(stderr, "usage: mmapmix [-R] [-b blocks] [-r readers] "
	    "[-s seconds] file\n");
	exit(1);
}

int
main(int argc, char *argv[])
{
	struct reader *r;
	pthread_t wthr;
	const char *errstr;
	char buf[BLKSZ], *chk;
	uint64_t reads = 0, stale = 0, misplaced = 0, rest = 0;
	double t0, t1;
	size_t b;
	int ch, nreaders = 4, secs = 10, i;

	nblocks = 16384;		/* 64MB */
	while ((ch = getopt(argc, argv, "Rb:r:s:")) != -1) {
		switch (ch) {
		case 'R':
			reverse = 1;
			break;
		case 'b':
			nblocks = strtonum(optarg, 1, 1 << 24, &errstr);
			if (errstr)
				errx(1, "blocks %s", errstr);
			break;
		case 'r':
			nreaders = strtonum(optarg, 1, 1024, &errstr);
			if (errstr)
				errx(1, "readers %s", errstr);
			break;
		case 's':
			secs = strtonum(optarg, 1, 3600, &errstr);
			if (errstr)
				errx(1, "seconds %s", errstr);
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	if (argc != 1)
		usage();

	if ((fd = open(argv[0], O_RDWR | O_CREAT | O_TRUNC, 0644)) == -1)
		err(1, "%s", argv[0]);
	for (b = 0; b < nblocks; b++) {
		fill(buf, b, 0);
		if (pwrite(fd, buf, BLKSZ, (off_t)b * BLKSZ) != BLKSZ)
			err(1, "pwrite");
	}
	if (fsync(fd) == -1)
		err(1, "fsync");
	map = mmap(NULL, nblocks * BLKSZ, PROT_READ | PROT_WRITE, MAP_SHARED,
	    fd, 0);
	if (map == MAP_FAILED)
		err(1, "mmap");
	/* Fault the whole mapping in so readers start from resident pages. */
	for (b = 0; b < nblocks; b++)
		(void)*(volatile char *)(map + b * BLKSZ);

	if ((published = calloc(nblocks, sizeof(*published))) == NULL ||
	    (r = calloc(nreaders, sizeof(*r))) == NULL)
		err(1, NULL);
	for (i = 0; i < nreaders; i++) {
		r[i].rnd = 0x9e3779b97f4a7c15ULL * (i + 1);
		if ((errno = pthread_create(&r[i].thr, NULL, reader,
		    &r[i])) != 0)
			err(1, "pthread_create");
	}
	if ((errno = pthread_create(&wthr, NULL, writer, NULL)) != 0)
		err(1, "pthread_create");
	sleep(1);
	t0 = now();
	atomic_store(&go, 1);
	sleep(secs);
	atomic_store(&stop, 1);
	t1 = now();
	pthread_join(wthr, NULL);
	for (i = 0; i < nreaders; i++) {
		pthread_join(r[i].thr, NULL);
		reads += r[i].reads;
		stale += r[i].stale;
		misplaced += r[i].misplaced;
	}

	/* At rest, read(2) and the mapping must agree on every block. */
	if ((chk = malloc(BLKSZ)) == NULL)
		err(1, NULL);
	for (b = 0; b < nblocks; b++) {
		if (pread(fd, chk, BLKSZ, (off_t)b * BLKSZ) != BLKSZ)
			err(1, "pread");
		fill(buf, b, atomic_load(&published[b]));
		if (memcmp(chk, map + b * BLKSZ, BLKSZ) != 0 ||
		    memcmp(chk, buf, BLKSZ) != 0)
			rest++;
	}

	printf("mmapmix writer=%s readers=%d blocks=%zu writes=%llu "
	    "writes_per_sec=%.0f reads=%llu reads_per_sec=%.0f stale=%llu "
	    "misplaced=%llu rest_mismatch=%llu\n",
	    reverse ? "mmap" : "pwrite", nreaders, nblocks,
	    (unsigned long long)writes, writes / (t1 - t0),
	    (unsigned long long)reads, reads / (t1 - t0),
	    (unsigned long long)stale, (unsigned long long)misplaced,
	    (unsigned long long)rest);
	return (stale | misplaced | rest) != 0;
}
