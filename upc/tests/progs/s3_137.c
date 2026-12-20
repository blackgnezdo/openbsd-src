/*
 * 1.137: uvm_pageclean() removed a page from its object before taking it off
 * the page queues; a pagedaemon scan in between found a queued page with
 * neither object nor anon (KASSERT(anon != NULL) in uvmpd_trylockowner).
 *
 * usage: s3_137 DIR SECS NWORK FILEMB HOGMB
 *
 * NWORK workers each map a FILEMB file on DIR (MAP_SHARED), dirty every
 * page, and ftruncate() it to zero (the object's pages are freed through
 * uvm_pageclean) in a loop; a hog process allocates and touches HOGMB of
 * anonymous memory in a loop so that the pagedaemon keeps scanning the
 * queues.  Run it in a small guest (--mem 256M).
 *   stock:   a panic in the pagedaemon is the BUG outcome (no S1CHK line)
 *   patched: runs to the end
 * Probabilistic: OK on stock means that the window was not hit.
 */
#include "s1_common.h"
#include <time.h>

static void
worker(const char *dir, int k, size_t mb, time_t end, volatile long *cnt)
{
	char name[PATH_MAX];
	size_t len = mb << 20, i, ps = getpagesize();
	volatile char *m;
	int fd;

	snprintf(name, sizeof name, "%s/w%d", dir, k);
	if ((fd = open(name, O_RDWR | O_CREAT | O_TRUNC, 0600)) == -1)
		_exit(2);
	while (time(NULL) < end) {
		if (ftruncate(fd, len) == -1)
			_exit(3);
		m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (m == MAP_FAILED)
			_exit(4);
		for (i = 0; i < len; i += ps)
			m[i] = 1;
		(void)ftruncate(fd, 0);
		munmap((void *)m, len);
		(*cnt)++;
	}
	unlink(name);
	_exit(0);
}

static void
hog(size_t mb, time_t end)
{
	size_t len = mb << 20, i, ps = getpagesize();
	char *m;

	while (time(NULL) < end) {
		m = mmap(NULL, len, PROT_READ | PROT_WRITE,
		    MAP_ANON | MAP_PRIVATE, -1, 0);
		if (m == MAP_FAILED)
			_exit(2);
		for (i = 0; i < len && time(NULL) < end; i += ps)
			m[i] = 1;
		munmap(m, len);
	}
	_exit(0);
}

int
main(int argc, char **argv)
{
	volatile long *cnt;
	pid_t pids[16];
	time_t end;
	long total = 0;
	int i, n, nw, st, bad = 0;

	if (argc != 6)
		errx(1, "usage: s3_137 DIR SECS NWORK FILEMB HOGMB");
	nw = atoi(argv[3]);
	if (nw < 1 || nw > 15)
		errx(1, "NWORK");
	cnt = mmap(NULL, 16 * sizeof(long), PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_SHARED, -1, 0);
	if (cnt == MAP_FAILED)
		err(1, "mmap");
	memset((void *)cnt, 0, 16 * sizeof(long));
	end = time(NULL) + atoi(argv[2]);
	for (i = 0; i < nw; i++) {
		if ((pids[i] = fork()) == -1)
			err(1, "fork");
		if (pids[i] == 0)
			worker(argv[1], i, atoi(argv[4]), end, &cnt[i]);
	}
	if ((pids[nw] = fork()) == -1)
		err(1, "fork");
	if (pids[nw] == 0)
		hog(atoi(argv[5]), end);
	n = nw + 1;
	for (i = 0; i < n; i++) {
		if (waitpid(pids[i], &st, 0) == -1)
			err(1, "waitpid");
		if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
			s1info("process %d ended with status 0x%x", i, st);
			bad++;
		}
	}
	for (i = 0; i < nw; i++)
		total += cnt[i];
	if (bad)
		s1chk("1.137", "SKIP", "%d of %d processes failed (memory or file space?)", bad, n);
	else
		s1chk("1.137", "OK", "%ld map/dirty/truncate cycles of %s MB files under memory pressure without a fault (race may not have been hit)",
		    total, argv[4]);
	return 0;
}
