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

/* Preparation and observation are separate from every timed read pass. */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#ifdef __OpenBSD__
#include <sys/param.h>
#include <sys/mount.h>
#include <sys/sysctl.h>
#include <sys/disk.h>
#endif

#include <errno.h>
#include <err.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef MAP_ANON
#define MAP_ANON MAP_ANONYMOUS
#endif

#define MAX_BLOCK (1024 * 1024)
#define MAX_TRACE 4096
#define MAX_CYCLES 16

static uint64_t
number(const char *s, uint64_t max)
{
	char *end;
	unsigned long long n;

	if (*s < '0' || *s > '9')
		errx(1, "invalid unsigned decimal: %s", s);

	errno = 0;
	n = strtoull(s, &end, 10);
	if (errno != 0 || *end != '\0' || n == 0 || n > max)
		errx(1, "value out of range: %s", s);
	return n;
}

static uint64_t
nanoseconds(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) == -1)
		err(1, "clock_gettime");
	return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static uint64_t
length(int fd)
{
	struct stat st;

	if (fstat(fd, &st) == -1)
		err(1, "fstat");
	if (!S_ISREG(st.st_mode) || st.st_size <= 0)
		errx(1, "input must be a nonempty regular file");
	return st.st_size;
}

static int
input(const char *path)
{
	int fd;

	if ((fd = open(path, O_RDONLY | O_NOFOLLOW)) == -1)
		err(1, "%s", path);
	(void)length(fd);
	return fd;
}

/* The selected counter is one disk layer, never a sum of stacked layers. */
static void
disk(const char *name, const char *phase, const char *edge)
{
#ifdef __OpenBSD__
	int mib[2] = { CTL_HW, HW_DISKSTATS }, tries, found = 0;
	struct diskstats *rows = NULL;
	size_t size, capacity = 0, i;

	for (tries = 0; tries < 4; tries++) {
		if (sysctl(mib, 2, NULL, &size, NULL, 0) == -1)
			err(1, "hw.diskstats length");
		if (size == 0 || size > 1024 * 1024)
			errx(1, "invalid hw.diskstats length");
		if (size > capacity) {
			free(rows);
			if ((rows = malloc(size)) == NULL)
				err(1, "diskstats allocation");
			capacity = size;
		}
		size = capacity;
		if (sysctl(mib, 2, rows, &size, NULL, 0) == 0)
			break;
		if (errno != ENOMEM)
			err(1, "hw.diskstats");
	}
	if (tries == 4 || size % sizeof(*rows) != 0)
		errx(1, "unstable or incompatible hw.diskstats");

	for (i = 0; i < size / sizeof(*rows); i++) {
		if (memchr(rows[i].ds_name, '\0', sizeof(rows[i].ds_name)) ==
		    NULL || strcmp(name, rows[i].ds_name) != 0)
			continue;
		if (++found != 1)
			errx(1, "duplicate disk name");
		printf("UPC_DISK phase=%s edge=%s disk=%s "
		    "read_bytes=%" PRIu64 " read_xfers=%" PRIu64
		    " write_bytes=%" PRIu64 " write_xfers=%" PRIu64
		    " attached_s=%lld attached_us=%ld\n", phase, edge, name,
		    (uint64_t)rows[i].ds_rbytes, (uint64_t)rows[i].ds_rxfer,
		    (uint64_t)rows[i].ds_wbytes, (uint64_t)rows[i].ds_wxfer,
		    (long long)rows[i].ds_attachtime.tv_sec,
		    (long)rows[i].ds_attachtime.tv_usec);
	}

	free(rows);
	if (found != 1)
		errx(1, "disk is not present: %s", name);
#else
	(void)name;
	(void)phase;
	(void)edge;
	errx(77, "NOT_RUN: hw.diskstats requires native OpenBSD");
#endif
}

static void
prepare(const char *path, uint64_t bytes)
{
	unsigned char buf[65536];
	uint64_t done = 0;
	size_t i, want, sent;
	ssize_t n;
	int fd;

	for (i = 0; i < sizeof(buf); i++)
		buf[i] = i % 64 == 63 ? '\n' : 'a' + i % 26;

	if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW,
	    0600)) == -1)
		err(1, "%s (preparation never overwrites)", path);
	while (done < bytes) {
		want = bytes - done < sizeof(buf) ? bytes - done : sizeof(buf);
		sent = 0;
		while (sent < want) {
			n = write(fd, buf + sent, want - sent);
			if (n == -1 && errno == EINTR)
				continue;
			if (n <= 0)
				err(1, "prepare write");
			sent += n;
		}
		done += want;
	}

	if (fsync(fd) == -1 || close(fd) == -1)
		err(1, "prepare flush/close");
	printf("UPC_PREPARE bytes=%" PRIu64 "\n", done);
}

static void
scan(int fd, uint64_t off, uint64_t bytes, size_t block,
    const char *phase, unsigned int worker, int trace, const char *drive)
{
	unsigned char *buf;
	uint64_t done = 0, calls = 0, consume = 0, start, end, a, b;
	size_t want, i, pagesize = sysconf(_SC_PAGESIZE);
	ssize_t n;

	if (off > length(fd) || bytes > length(fd) - off)
		errx(1, "requested read range exceeds file");
	if ((buf = malloc(block)) == NULL)
		err(1, "read buffer");

	/* Pre-fault the private destination, without touching file data. */
	for (i = 0; i < block; i += pagesize)
		((volatile unsigned char *)buf)[i] = 0;
	((volatile unsigned char *)buf)[block - 1] = 0;

	if (trace && strcmp(drive, "-") != 0)
		disk(drive, phase, "initial");
	start = nanoseconds();
	while (done < bytes) {
		want = bytes - done < block ? bytes - done : block;
		a = nanoseconds();
		do {
			n = pread(fd, buf, want, off + done);
		} while (n == -1 && errno == EINTR);
		b = nanoseconds();
		if (n <= 0)
			errx(1, "read failed/short file at offset %" PRIu64
			    ": n=%zd errno=%d", off + done, n, errno);
		consume += buf[0] + buf[n - 1];
		calls++;
		if (trace) {
			printf("UPC_READ request=%" PRIu64 " offset=%" PRIu64
			    " bytes=%zd elapsed_ns=%" PRIu64
			    " since_start_ns=%" PRIu64 "\n",
			    calls, off + done, n, b - a, b - start);
			if (strcmp(drive, "-") != 0)
				disk(drive, phase, "after-read");
		}
		done += n;
	}
	end = nanoseconds();

	printf("UPC_SCAN phase=%s worker=%u offset=%" PRIu64
	    " bytes=%" PRIu64 " block=%zu calls=%" PRIu64
	    " elapsed_ns=%" PRIu64 " consume=%" PRIu64 "\n",
	    phase, worker, off, done, block, calls, end - start, consume);
	free(buf);
}

/* The dup control shares one open file description across both children. */
static void
parallel(const char *path, size_t block, int shared)
{
	int fd, ready[2], go[2], status, bad = 0;
	uint64_t bytes, half;
	pid_t children[2], p;
	char token;
	unsigned int i;

	fd = input(path);
	bytes = length(fd);
	half = (bytes / 2 / block) * block;
	if (half == 0)
		errx(1, "parallel input must contain at least two blocks");

	if (!shared) {
		close(fd);
		fd = -1;
	}
	if (pipe(ready) == -1 || pipe(go) == -1)
		err(1, "pipe");

	fflush(NULL);
	for (i = 0; i < 2; i++) {
		if ((p = fork()) == -1)
			err(1, "fork");
		if (p == 0) {
			close(ready[0]);
			close(go[1]);
			fd = shared ? dup(fd) :
			    open(path, O_RDONLY | O_NOFOLLOW);
			if (fd == -1) {
				(void)write(ready[1], "E", 1);
				_exit(1);
			}
			if (write(ready[1], "R", 1) != 1 ||
			    close(ready[1]) == -1 ||
			    read(go[0], &token, 1) != 1)
				err(1, "start barrier");
			scan(fd, i == 0 ? 0 : half,
			    i == 0 ? half : bytes - half, block,
			    shared ? "dup-fork" : "independent-open", i,
			    0, "-");
			close(fd);
			fflush(stdout);
			_exit(0);
		}
		children[i] = p;
	}

	close(ready[1]);
	close(go[0]);
	for (i = 0; i < 2; i++) {
		if (read(ready[0], &token, 1) != 1)
			err(1, "reader readiness");
		if (token != 'R')
			bad = 1;
	}
	if (!bad && write(go[1], "GG", 2) != 2)
		err(1, "release readers");
	close(ready[0]);
	close(go[1]);
	if (fd != -1)
		close(fd);

	for (i = 0; i < 2; i++) {
		if (waitpid(children[i], &status, 0) == -1)
			err(1, "waitpid");
		if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
			bad = 1;
	}
	if (bad)
		errx(1, "parallel reader failed");
}

static void
refault(const char *path, uint64_t hot, size_t pressure,
    unsigned int cycles, size_t block, const char *drive)
{
	volatile unsigned char *memory;
	uint64_t bytes, physmem;
	size_t pagesize = sysconf(_SC_PAGESIZE), i;
	unsigned int cycle;
	int hotfd, streamfd;
#ifdef __OpenBSD__
	int mib[2] = { CTL_HW, HW_PHYSMEM64 };
	size_t len = sizeof(physmem);

	if (sysctl(mib, 2, &physmem, &len, NULL, 0) == -1 ||
	    len != sizeof(physmem))
		err(1, "hw.physmem");
#else
	physmem = (uint64_t)sysconf(_SC_PHYS_PAGES) * pagesize;
#endif
	if (pressure > physmem / 4 * 3)
		errx(1, "pressure exceeds 75 percent of physical memory");

	hotfd = input(path);
	streamfd = input(path);
	bytes = length(hotfd);
	if (hot >= bytes || hot % pagesize != 0)
		errx(1, "hot range must be page aligned and smaller than file");

	scan(hotfd, 0, hot, block, "hot-initial", 0, 0, "-");
	memory = mmap(NULL, pressure, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANON, -1, 0);
	if (memory == MAP_FAILED)
		err(1, "pressure mmap");
	for (i = 0; i < pressure; i += pagesize)
		memory[i] = 1;

	printf("UPC_PRESSURE bytes=%zu cycles=%u\n", pressure, cycles);
	for (cycle = 0; cycle < cycles; cycle++) {
		for (i = 0; i < pressure; i += pagesize)
			memory[i]++;
		printf("UPC_CYCLE index=%u\n", cycle);
		if (strcmp(drive, "-") != 0)
			disk(drive, "stream", "before");
		scan(streamfd, hot, bytes - hot, block, "stream", 0, 0, "-");
		if (strcmp(drive, "-") != 0)
			disk(drive, "stream", "after");
		if (strcmp(drive, "-") != 0)
			disk(drive, "hot-refault", "before");
		scan(hotfd, 0, hot, block, "hot-refault", 0, 0, "-");
		if (strcmp(drive, "-") != 0)
			disk(drive, "hot-refault", "after");
	}

	if (munmap((void *)memory, pressure) == -1)
		err(1, "pressure munmap");
	close(hotfd);
	close(streamfd);
}

static void
usage(void)
{
	fprintf(stderr,
	    "usage: coldread prepare path bytes\n"
	    "       coldread length path\n"
	    "       coldread disk name phase edge\n"
	    "       coldread scope path type|mount|from\n"
	    "       coldread scan path block-bytes\n"
	    "       coldread independent|dup path block-bytes\n"
	    "       coldread trace path block-bytes calls disk|-\n"
	    "       coldread refault path hot-bytes pressure-bytes "
	    "cycles block-bytes disk|-\n");
	exit(1);
}

int
main(int argc, char **argv)
{
	int fd;
	uint64_t block, bytes, calls;

	if (argc < 2)
		usage();

	if (strcmp(argv[1], "prepare") == 0 && argc == 4)
		prepare(argv[2], number(argv[3], LLONG_MAX));
	else if (strcmp(argv[1], "length") == 0 && argc == 3) {
		fd = input(argv[2]);
		printf("%" PRIu64 "\n", length(fd));
		close(fd);
	} else if (strcmp(argv[1], "disk") == 0 && argc == 5)
		disk(argv[2], argv[3], argv[4]);
	else if (strcmp(argv[1], "scope") == 0 && argc == 4) {
#ifdef __OpenBSD__
		struct statfs st;

		if (statfs(argv[2], &st) == -1)
			err(1, "statfs");
		if (strcmp(argv[3], "type") == 0)
			puts(st.f_fstypename);
		else if (strcmp(argv[3], "mount") == 0)
			puts(st.f_mntonname);
		else if (strcmp(argv[3], "from") == 0)
			puts(st.f_mntfromname);
		else
			usage();
#else
		errx(77, "NOT_RUN: mount scope requires native OpenBSD");
#endif
	} else if (strcmp(argv[1], "scan") == 0 && argc == 4) {
		block = number(argv[3], MAX_BLOCK);
		fd = input(argv[2]);
		scan(fd, 0, length(fd), block, "sequential", 0, 0, "-");
		close(fd);
	} else if ((strcmp(argv[1], "independent") == 0 ||
	    strcmp(argv[1], "dup") == 0) && argc == 4)
		parallel(argv[2], number(argv[3], MAX_BLOCK),
		    strcmp(argv[1], "dup") == 0);
	else if (strcmp(argv[1], "trace") == 0 && argc == 6) {
		block = number(argv[3], MAX_BLOCK);
		calls = number(argv[4], MAX_TRACE);
		fd = input(argv[2]);
		bytes = block * calls;
		if (bytes > length(fd))
			errx(1, "trace range exceeds file");
		scan(fd, 0, bytes, block, "trace", 0, 1, argv[5]);
		close(fd);
	} else if (strcmp(argv[1], "refault") == 0 && argc == 8)
		refault(argv[2], number(argv[3], LLONG_MAX),
		    number(argv[4], SIZE_MAX), number(argv[5], MAX_CYCLES),
		    number(argv[6], MAX_BLOCK), argv[7]);
	else
		usage();
	return 0;
}
