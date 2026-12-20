/*
 * 1.172: uvn_get() slept in uvm_wait() with the vnode object lock held when
 * page allocation failed; the pagedaemon only trylocks owners, so it could
 * not reclaim pages of that object while the waiter waited for it.
 *
 * usage: s3_172 FILE SECS NWORK FILEMB
 *
 * FILE becomes a sparse file of FILEMB (several times the RAM of the guest:
 * run with --mem 128M).  NWORK processes read it through one shared mapping,
 * each at its own stride, so the object's pages are almost all the memory
 * there is to reclaim.  The parent watches a per-process page counter.
 *   stock:   no worker advances for 60 s: the BUG outcome (or an upcrun HANG)
 *   patched: progress to the end
 * Probabilistic: OK on stock means that no stall happened.
 */
#include "s1_common.h"
#include <time.h>

static void
reader(const char *file, int k, size_t mb, time_t end, volatile long *cnt)
{
	size_t len = mb << 20, ps = getpagesize(), npg = len / ps, i, p;
	volatile char *m;
	int fd;
	char c = 0;

	if ((fd = open(file, O_RDONLY)) == -1)
		_exit(2);
	m = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED)
		_exit(3);
	for (i = (size_t)k * 977; time(NULL) < end; i += 13) {
		p = i % npg;
		c += m[p * ps];
		(*cnt)++;
	}
	(void)c;
	_exit(0);
}

int
main(int argc, char **argv)
{
	volatile long *cnt;
	long last[16], lastprog;
	pid_t pids[16];
	time_t end, now, stall;
	int i, nw, fd, alive, st, stalled = 0;

	if (argc != 5)
		errx(1, "usage: s3_172 FILE SECS NWORK FILEMB");
	nw = atoi(argv[3]);
	if (nw < 1 || nw > 15)
		errx(1, "NWORK");
	if ((fd = open(argv[1], O_RDWR | O_CREAT | O_TRUNC, 0600)) == -1 ||
	    ftruncate(fd, (off_t)atoi(argv[4]) << 20) == -1) {
		s1chk("1.172", "SKIP", "create %s: %s", argv[1], strerror(errno));
		return 0;
	}
	close(fd);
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
			reader(argv[1], i, atoi(argv[4]), end, &cnt[i]);
	}
	stall = time(NULL);
	lastprog = 0;
	memset(last, 0, sizeof last);
	alive = nw;
	while (alive > 0) {
		sleep(1);
		now = time(NULL);
		for (i = 0; i < nw; i++)
			if (pids[i] > 0 && waitpid(pids[i], &st, WNOHANG) == pids[i]) {
				pids[i] = 0;
				alive--;
			}
		{
			long tot = 0;

			for (i = 0; i < nw; i++)
				tot += cnt[i];
			if (tot != lastprog) {
				lastprog = tot;
				stall = now;
			}
			if ((now - stall) % 20 == 0 && now != stall)
				s1info("no page read for %lld s (total %ld)",
				    (long long)(now - stall), tot);
		}
		if (now - stall >= 60) {
			stalled = 1;
			break;
		}
	}
	if (stalled)
		s1chk("1.172", "BUG", "no worker read a page for 60 s: faults on the one mapped file are stalled in uvm_wait (total %ld page reads)", lastprog);
	else
		s1chk("1.172", "OK", "%ld page reads through a %s MB mapping in a small guest, never stalled (race may not have been hit)",
		    lastprog, argv[4]);
	if (!stalled)
		unlink(argv[1]);
	return 0;
}
