/*
 * redirty: redirty during writeback.  MAP_SHARED stores race fsync, msync,
 * the syncer, pwrite(2) of pages and 8-byte slots, and checking readers.
 *
 *   redirty [-t secs] [-j stores] [-s seed] [-z bytes] [-M model] [-L secs]
 *           [-x] [-v] [-T run|verify] DIR            run phase
 *   -c: never pwrite(2) 8-byte slots in mmapped pages (C slots stay 0)
 *   redirty -R [-M model] [-v] DIR                   verify phase (cold)
 *
 * Layout (8-byte slots, 512 per page):
 *   A slots: stored through the mapping by exactly one store thread
 *            (owner = slot % N, so every page is shared by all threads)
 *   C slots: every 16th slot of an A page, pwrite(2) 8 bytes by the pwrite
 *            thread (so pwrite races mmap stores on the same page)
 *   B slots: last 1/8 of the pages, pwrite(2) a whole page at a time
 * slot value = (slot << 40) | counter, counter only grows.  The model file
 * holds the final counter of every slot.
 */
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const char *prog = "redirty";
#define PG 4096
#define SPP (PG / 8)
#define CTRMASK ((1ULL << 40) - 1)
#define MODEL_MAGIC 0x5244495254594d44ULL

static void
failf(const char *sub, const char *fmt, ...)
{
	char b[1024];
	int n;
	va_list ap;
	ssize_t r;

	n = snprintf(b, sizeof b, "FAIL %s %s: ", prog, sub);
	va_start(ap, fmt);
	n += vsnprintf(b + n, sizeof b - n, fmt, ap);
	va_end(ap);
	if (n > (int)sizeof b - 2)
		n = sizeof b - 2;
	b[n++] = '\n';
	r = write(1, b, n);
	(void)r;
	_exit(1);
}
#define DIE(sub, what) failf(sub, "%s: %s", what, strerror(errno))

static char wd_msg[256];
static void
wd_handler(int s)
{
	ssize_t r;
	(void)s;
	r = write(1, wd_msg, strlen(wd_msg));
	(void)r;
	_exit(1);
}
static void
wd_arm(unsigned sec, const char *what)
{
	snprintf(wd_msg, sizeof wd_msg, "HANG? %s did not return in %u s\n",
	    what, sec);
	signal(SIGALRM, wd_handler);
	alarm(sec);
}

static uint64_t
rnd(uint64_t *s)
{
	uint64_t z = (*s += 0x9e3779b97f4a7c15ULL);
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
	return z ^ (z >> 31);
}

static void
nap(long us)
{
	struct timespec ts = { us / 1000000, (us % 1000000) * 1000 };
	nanosleep(&ts, NULL);
}

static double
now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* globals */
static int fd, verbose, xmode, noc;
static size_t Z = 8 << 20, nslots, npages, bfirst;	/* bfirst: first B page */
static unsigned nstore = 4, hang_limit = 120;
static uint64_t seed = 1;
static volatile uint64_t *map;
static uint64_t *cnt;		/* per-slot published counter */
static volatile int stop;
static pthread_mutex_t tmtx = PTHREAD_MUTEX_INITIALIZER;
static uint64_t ops_total;
#define OPS(n) __atomic_add_fetch(&ops_total, (n), __ATOMIC_RELAXED)

enum { K_FSYNC, K_MSYNC, K_PWRITE, K_READ0, K_READ1, K_DISR, K_NK };
static const char *kname[K_NK] = { "fsync", "msync", "pwrite thread",
    "reader", "reader", "mprotect/madvise thread" };
static uint64_t hb[K_NK];
#define HB(k) __atomic_add_fetch(&hb[k], 1, __ATOMIC_RELAXED)

static int
is_tpage(size_t p)
{
	return xmode && p < bfirst && (p % 8) == 7;
}
/* class: 'A','C','B','T' (T = A slot in toggled page, owner = thread N) */
static int
slot_class(size_t s)
{
	size_t p = s / SPP;
	if (p >= bfirst)
		return 'B';
	if ((s % 16) == 15)
		return 'C';
	return is_tpage(p) ? 'T' : 'A';
}

static void *
store_thread(void *arg)
{
	size_t k = (size_t)arg, n = 0, i, len = 0;
	uint32_t *own;
	uint64_t rs = seed * 1000 + k;
	int tthr = (k == nstore);

	own = malloc(sizeof(*own) * (nslots / (nstore ? nstore : 1) + SPP + 16));
	if (own == NULL)
		failf("run", "malloc");
	for (i = 0; i < nslots; i++) {
		int c = slot_class(i);
		if (tthr ? c == 'T' : (c == 'A' && (i % nstore) == k))
			own[len++] = i;
	}
	if (len == 0)
		return NULL;
	while (!stop) {
		if (tthr)
			pthread_mutex_lock(&tmtx);
		for (n = 0; n < 32 && !stop; n++) {
			size_t s = own[rnd(&rs) % len];
			uint64_t c = cnt[s] + 1;	/* only we write cnt[s] */
			__atomic_store_n(&cnt[s], c, __ATOMIC_RELAXED);
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
			map[s] = ((uint64_t)s << 40) | c;
		}
		if (tthr)
			pthread_mutex_unlock(&tmtx);
		OPS(n);
	}
	free(own);
	return NULL;
}

static void *
fsync_thread(void *arg)
{
	(void)arg;
	while (!stop) {
		if (fsync(fd) == -1)
			DIE("run", "fsync");
		HB(K_FSYNC);
		OPS(1);
		nap(500);
	}
	return NULL;
}

static void *
msync_thread(void *arg)
{
	uint64_t rs = seed * 1000 + 500;
	int err_shown = 0;
	(void)arg;
	while (!stop) {
		uint64_t r = rnd(&rs);
		size_t off = 0, len = Z;
		int fl, rc;
		if (r & 1) {
			size_t p = (r >> 8) % npages, np = 1 + (r >> 32) % 64;
			if (p + np > npages)
				np = npages - p;
			off = p * PG;
			len = np * PG;
		}
		switch ((r >> 4) % 4) {
		case 0: fl = MS_SYNC; break;
		case 1: fl = MS_ASYNC; break;
		case 2: fl = MS_INVALIDATE; break;
		default: fl = MS_SYNC; off = 0; len = Z; break;
		}
		rc = msync((char *)map + off, len, fl);
		if (rc == -1) {
			if (errno == EIO)
				DIE("run", "msync returned EIO");
			if (verbose && !err_shown++)
				printf("INFO msync flags %d: %s\n", fl,
				    strerror(errno));
		}
		HB(K_MSYNC);
		OPS(1);
		nap(300);
	}
	return NULL;
}

static void *
pwrite_thread(void *arg)
{
	uint64_t rs = seed * 1000 + 600;
	size_t nb = npages - bfirst, ncs = 0, i;
	uint32_t *cs;
	char *buf = malloc(PG);
	(void)arg;
	cs = malloc(sizeof(*cs) * (nslots / 16 + 1));
	if (buf == NULL || cs == NULL)
		failf("run", "malloc");
	for (i = 0; i < nslots && !noc; i++)
		if (slot_class(i) == 'C')
			cs[ncs++] = i;
	while (!stop) {
		uint64_t r = rnd(&rs);
		if ((r & 3) == 0 || ncs == 0) {
			size_t p = bfirst + (r >> 8) % nb, j;
			uint64_t *w = (uint64_t *)buf;
			for (j = 0; j < SPP; j++) {
				size_t s = p * SPP + j;
				uint64_t c = cnt[s] + 1;
				__atomic_store_n(&cnt[s], c, __ATOMIC_RELAXED);
				w[j] = ((uint64_t)s << 40) | c;
			}
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
			if (pwrite(fd, buf, PG, (off_t)p * PG) != PG)
				DIE("run", "pwrite page");
		} else {
			size_t s = cs[(r >> 8) % ncs];
			uint64_t c = cnt[s] + 1, v = ((uint64_t)s << 40) | c;
			__atomic_store_n(&cnt[s], c, __ATOMIC_RELAXED);
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
			if (pwrite(fd, &v, 8, (off_t)s * 8) != 8)
				DIE("run", "pwrite slot");
		}
		HB(K_PWRITE);
		OPS(1);
	}
	free(buf);
	free(cs);
	return NULL;
}

static int
slot_ok(uint64_t *last, size_t s, uint64_t v, char *why, size_t wl)
{
	uint64_t ctr, c;
	if (v == 0) {
		if (last[s] != 0) {
			snprintf(wl ? why : why, wl, "read 0, previously saw "
			    "counter %llu", (unsigned long long)last[s]);
			return 0;
		}
		return 1;
	}
	if ((v >> 40) != s) {
		snprintf(why, wl, "slot index %llu in value 0x%llx",
		    (unsigned long long)(v >> 40), (unsigned long long)v);
		return 0;
	}
	ctr = v & CTRMASK;
	if (ctr < last[s]) {
		snprintf(why, wl, "counter went backwards: %llu after %llu",
		    (unsigned long long)ctr, (unsigned long long)last[s]);
		return 0;
	}
	c = __atomic_load_n(&cnt[s], __ATOMIC_ACQUIRE);
	if (ctr > c) {
		snprintf(why, wl, "counter %llu exceeds storer's %llu",
		    (unsigned long long)ctr, (unsigned long long)c);
		return 0;
	}
	last[s] = ctr;
	return 1;
}

static void *
reader_thread(void *arg)
{
	size_t k = (size_t)arg;
	uint64_t rs = seed * 1000 + 700 + k, *last, pg[SPP];
	char why[200];
	last = calloc(nslots, sizeof(*last));
	if (last == NULL)
		failf("run", "malloc");
	while (!stop) {
		uint64_t r = rnd(&rs);
		size_t s, p, j;
		if (k == 1 || (r & 1)) {
			/* through the mapping, never tears */
			s = (r >> 8) % nslots;
			if (!slot_ok(last, s, map[s], why, sizeof why))
				failf("run", "map slot %zu off %zu: %s", s,
				    s * 8, why);
			OPS(1);
		}
		if (k == 1)
			goto done;
		/* pread a whole page and check every slot, retry on tear */
		p = (r >> 16) % npages;
		if (pread(fd, pg, PG, (off_t)p * PG) != PG)
			DIE("run", "pread");
		for (j = 0; j < SPP; j++) {
			int tries;
			uint64_t v = pg[j];
			s = p * SPP + j;
			for (tries = 0; !slot_ok(last, s, v, why, sizeof why);
			    tries++) {
				if (tries == 3)
					failf("run", "pread slot %zu off %zu: %s",
					    s, s * 8, why);
				nap(100);
				if (pread(fd, &v, 8, (off_t)s * 8) != 8)
					DIE("run", "pread slot");
			}
		}
		OPS(SPP);
done:
		HB(K_READ0 + k);
	}
	free(last);
	return NULL;
}

static void *
disrupt_thread(void *arg)
{
	uint64_t rs = seed * 1000 + 800;
	int shown = 0;
	(void)arg;
	while (!stop) {
		uint64_t r = rnd(&rs);
		size_t p = (r >> 8) % npages, np = 1 + (r >> 32) % 32, q;
		if (p + np > npages)
			np = npages - p;
		switch (r % 4) {
		case 0:
			if (ftruncate(fd, Z) == -1)
				DIE("run", "ftruncate same size");
			break;
		case 1:
			if (madvise((char *)map + p * PG, np * PG,
			    MADV_DONTNEED) == -1 && verbose && !shown++)
				printf("INFO madvise: %s\n", strerror(errno));
			break;
		case 2:
			if (msync((char *)map + p * PG, np * PG,
			    MS_INVALIDATE) == -1) {
				if (errno == EIO)
					DIE("run", "msync INVALIDATE EIO");
				if (verbose && !shown++)
					printf("INFO msync INVALIDATE: %s\n",
					    strerror(errno));
			}
			break;
		default:
			pthread_mutex_lock(&tmtx);
			for (q = p; q < p + np; q++)
				if (is_tpage(q) && mprotect((char *)map + q * PG,
				    PG, PROT_READ) == -1)
					DIE("run", "mprotect PROT_READ");
			nap(50);
			for (q = p; q < p + np; q++)
				if (is_tpage(q) && mprotect((char *)map + q * PG,
				    PG, PROT_READ | PROT_WRITE) == -1)
					DIE("run", "mprotect RW");
			pthread_mutex_unlock(&tmtx);
			break;
		}
		HB(K_DISR);
		OPS(1);
		nap(200);
	}
	return NULL;
}

static void
setup_geometry(void)
{
	nslots = Z / 8;
	npages = Z / PG;
	if (npages < 16 || (Z % PG) || nslots >= (1ULL << 24))
		failf("setup", "-z must be a multiple of 4096, 64KB..128MB");
	bfirst = npages - npages / 8;
}

static int
run_phase(const char *dir, const char *model, unsigned secs)
{
	char path[1024];
	pthread_t th[64], fs, ms, pw, rd[2], ds, ts;
	unsigned i;
	double t0, end, last_chk;
	uint64_t seen[K_NK], seen_t[K_NK];
	int k, have_t = 0, have_d = 0;

	setup_geometry();
	if (nstore < 1 || nstore > 60)
		failf("setup", "-j out of range");
	if (strncmp(model, dir, strlen(dir)) == 0 && model[strlen(dir)] == '/')
		failf("setup", "model file must not be under DIR");
	snprintf(path, sizeof path, "%s/redirty.dat", dir);
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd == -1)
		DIE("run", "open");
	if (ftruncate(fd, Z) == -1)
		DIE("run", "ftruncate");
	map = mmap(NULL, Z, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED)
		DIE("run", "mmap");
	cnt = calloc(nslots, sizeof(*cnt));
	if (cnt == NULL)
		failf("run", "malloc");

	t0 = now();
	end = t0 + secs;
	wd_arm(secs + 3 * hang_limit, "run phase");
	for (i = 0; i < nstore; i++)
		if (pthread_create(&th[i], NULL, store_thread, (void *)(size_t)i))
			failf("run", "pthread_create");
	if (xmode) {
		have_t = !pthread_create(&ts, NULL, store_thread,
		    (void *)(size_t)nstore);
		have_d = !pthread_create(&ds, NULL, disrupt_thread, NULL);
	}
	if (pthread_create(&fs, NULL, fsync_thread, NULL) ||
	    pthread_create(&ms, NULL, msync_thread, NULL) ||
	    pthread_create(&pw, NULL, pwrite_thread, NULL) ||
	    pthread_create(&rd[0], NULL, reader_thread, (void *)0) ||
	    pthread_create(&rd[1], NULL, reader_thread, (void *)1))
		failf("run", "pthread_create");

	memset(seen, 0, sizeof seen);
	for (k = 0; k < K_NK; k++)
		seen_t[k] = (uint64_t)(t0 * 1000);
	last_chk = t0;
	while (now() < end) {
		nap(200000);
		if (now() - last_chk < 1)
			continue;
		last_chk = now();
		for (k = 0; k < K_NK; k++) {
			uint64_t h = __atomic_load_n(&hb[k], __ATOMIC_RELAXED);
			if (k == K_DISR && !xmode)
				continue;
			if (h != seen[k]) {
				seen[k] = h;
				seen_t[k] = (uint64_t)(last_chk * 1000);
			} else if (last_chk * 1000 - seen_t[k] >
			    hang_limit * 1000.0)
				failf("run", "HANG? %s did not return in %u s",
				    kname[k], hang_limit);
		}
	}
	stop = 1;
	wd_arm(3 * hang_limit, "stopping threads / final sync");
	for (i = 0; i < nstore; i++)
		pthread_join(th[i], NULL);
	if (have_t)
		pthread_join(ts, NULL);
	if (have_d)
		pthread_join(ds, NULL);
	pthread_join(fs, NULL);
	pthread_join(ms, NULL);
	pthread_join(pw, NULL);
	pthread_join(rd[0], NULL);
	pthread_join(rd[1], NULL);

	if (msync((void *)map, Z, MS_SYNC) == -1)
		DIE("run", "final msync");
	if (fsync(fd) == -1)
		DIE("run", "final fsync");
	{
		int mfd = open(model, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		uint64_t hdr[3] = { MODEL_MAGIC, Z, nslots };
		if (mfd == -1)
			DIE("run", "open model");
		if (write(mfd, hdr, sizeof hdr) != sizeof hdr ||
		    write(mfd, cnt, nslots * 8) != (ssize_t)(nslots * 8))
			DIE("run", "write model");
		if (fsync(mfd) == -1 && verbose)
			printf("INFO fsync model: %s\n", strerror(errno));
		close(mfd);
	}
	munmap((void *)map, Z);
	close(fd);
	alarm(0);
	printf("OK redirty run %llu\n", (unsigned long long)ops_total);
	fflush(stdout);
	return 0;
}

static int
verify_phase(const char *dir, const char *model)
{
	char path[1024];
	uint64_t hdr[3], *m;
	int mfd;
	struct stat st;
	size_t off, s;
	char *buf;
	const uint64_t *w;
	volatile uint64_t *mp;

	wd_arm(3 * hang_limit, "verify phase");
	mfd = open(model, O_RDONLY);
	if (mfd == -1)
		DIE("verify", "open model");
	if (read(mfd, hdr, sizeof hdr) != sizeof hdr || hdr[0] != MODEL_MAGIC)
		failf("verify", "bad model header");
	Z = hdr[1];
	setup_geometry();
	if (hdr[2] != nslots)
		failf("verify", "model slot count mismatch");
	m = malloc(nslots * 8);
	if (m == NULL)
		failf("verify", "malloc");
	for (off = 0; off < nslots * 8;) {
		ssize_t r = read(mfd, (char *)m + off, nslots * 8 - off);
		if (r <= 0)
			failf("verify", "short model file");
		off += r;
	}
	close(mfd);
	snprintf(path, sizeof path, "%s/redirty.dat", dir);
	fd = open(path, O_RDONLY);
	if (fd == -1)
		DIE("verify", "open data");
	if (fstat(fd, &st) == -1)
		DIE("verify", "fstat");
	if ((size_t)st.st_size != Z)
		failf("verify", "%s size %lld expected %zu", path,
		    (long long)st.st_size, Z);
	buf = malloc(1 << 20);
	if (buf == NULL)
		failf("verify", "malloc");
	for (off = 0; off < Z; off += 1 << 20) {
		size_t got = 0, n = Z - off < (1 << 20) ? Z - off : 1 << 20;
		while (got < n) {
			ssize_t r = pread(fd, buf + got, n - got, off + got);
			if (r <= 0)
				DIE("verify", "pread");
			got += r;
		}
		w = (const uint64_t *)buf;
		for (s = 0; s < n / 8; s++) {
			size_t sl = off / 8 + s;
			uint64_t exp = m[sl] ? (((uint64_t)sl << 40) | m[sl]) : 0;
			if (w[s] != exp)
				failf("verify", "%s offset %zu (slot %zu, read): "
				    "expected 0x%llx observed 0x%llx", path,
				    sl * 8, sl, (unsigned long long)exp,
				    (unsigned long long)w[s]);
		}
	}
	mp = mmap(NULL, Z, PROT_READ, MAP_SHARED, fd, 0);
	if (mp == MAP_FAILED)
		DIE("verify", "mmap");
	for (s = 0; s < nslots; s++) {
		uint64_t exp = m[s] ? (((uint64_t)s << 40) | m[s]) : 0;
		if (mp[s] != exp)
			failf("verify", "%s offset %zu (slot %zu, mmap): "
			    "expected 0x%llx observed 0x%llx", path, s * 8, s,
			    (unsigned long long)exp, (unsigned long long)mp[s]);
	}
	alarm(0);
	printf("OK redirty verify %zu\n", nslots);
	fflush(stdout);
	return 0;
}

static void
usage(void)
{
	fprintf(stderr, "usage: redirty [-Rcxv] [-t secs] [-j stores] [-s seed] "
	    "[-z bytes] [-M model] [-L secs] [-T run|verify] DIR\n");
	exit(2);
}

int
main(int argc, char **argv)
{
	unsigned secs = 60;
	const char *model = "/tmp/redirty.model", *sub = NULL;
	int ch, verify = 0;

	while ((ch = getopt(argc, argv, "t:j:s:z:M:L:T:Rcxv")) != -1) {
		switch (ch) {
		case 't': secs = strtoul(optarg, NULL, 0); break;
		case 'j': nstore = strtoul(optarg, NULL, 0); break;
		case 's': seed = strtoull(optarg, NULL, 0); break;
		case 'z': Z = strtoull(optarg, NULL, 0); break;
		case 'M': model = optarg; break;
		case 'L': hang_limit = strtoul(optarg, NULL, 0); break;
		case 'T': sub = optarg; break;
		case 'R': verify = 1; break;
		case 'x': xmode = 1; break;
		case 'c': noc = 1; break;
		case 'v': verbose = 1; break;
		default: usage();
		}
	}
	if (argc - optind != 1)
		usage();
	if (sub != NULL && strcmp(sub, "verify") == 0)
		verify = 1;
	else if (sub != NULL && strcmp(sub, "run") != 0)
		usage();
	return verify ? verify_phase(argv[optind], model) :
	    run_phase(argv[optind], model, secs);
}
