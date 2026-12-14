/*
 * memhog: memory pressure without swap.
 *
 *   memhog -H [-m MB] [-t secs] [-s seed] [-v]            anonymous memory hog
 *   memhog -W [-j threads] [-z MB] [-t secs] [-L secs] [-s seed] [-v] DIR
 *                                                         dirty-heavy writers
 *
 * -H: holds up to -m MB (default 90% of physical memory) in 4MB mmap chunks.
 *     Every page carries (chunk, page, generation); each pass of the loop
 *     verifies the previous generation and rewrites the next one.  mmap
 *     failure -> free 10% and keep going.  Progress "MEMHOG <MB held>" every
 *     10 s.  -t 0 runs until killed.  A cumulative count of pages touched
 *     (each page written at mmap, and each page verified and rewritten per
 *     pass) is printed as "HOGPAGES <epoch> <count>" once a second by a
 *     separate thread, so it keeps ticking while the hog is stuck in a
 *     fault, and once more at exit.
 * -W: J threads each rewrite DIR/mh.<j> (-z MB, default 256) in passes with
 *     generation-tagged 4KB blocks (sequential 64KB writes on odd passes,
 *     shuffled on even passes), then verify the whole file with pread; fsync
 *     every 3rd pass.  Any single write/pread/fsync running longer than -L
 *     seconds (default 120) -> "FAIL memhog W: <op> stalled N s", exit 1.
 */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/stat.h>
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

static const char *prog = "memhog";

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

static uint64_t
rnd(uint64_t *s)
{
	uint64_t z = (*s += 0x9e3779b97f4a7c15ULL);
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
	return z ^ (z >> 31);
}

static double
now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void
nap(long us)
{
	struct timespec ts = { us / 1000000, (us % 1000000) * 1000 };
	nanosleep(&ts, NULL);
}

static int verbose;
static uint64_t seed = 1;
static unsigned secs = 60, lat_limit = 120, nthreads = 4;
static size_t zmb = 256;

/* ================= -H ================= */
#define CHUNK (4UL << 20)

/* written only by the hog loop; read by hogpages_thread (64-bit, aligned) */
static volatile uint64_t hogpages;

static void
hogpages_print(void)
{
	printf("HOGPAGES %lld %llu\n", (long long)time(NULL),
	    (unsigned long long)hogpages);
	fflush(stdout);
}

static void *
hogpages_thread(void *arg)
{
	(void)arg;
	for (;;) {
		hogpages_print();
		sleep(1);
	}
	return NULL;
}

static int
hog(size_t mb)
{
	size_t maxc = mb / 4 + 16, nc = 0, pagesz = (size_t)sysconf(_SC_PAGESIZE);
	size_t target = mb / 4, i, p, pages = CHUNK / pagesz;
	unsigned char **c = calloc(maxc, sizeof *c);
	uint64_t gen = 0;
	double t0 = now(), end = secs ? t0 + secs : 0, lastp = t0;
	int backoff = 0;

	pthread_t ht;

	if (c == NULL)
		failf("H", "calloc");
	printf("MEMHOG H target %zu MB\n", mb);
	fflush(stdout);
	if (pthread_create(&ht, NULL, hogpages_thread, NULL) != 0)
		failf("H", "pthread_create");
	for (;;) {
		double t = now();
		if (end && t >= end)
			break;
		if (nc < target && !backoff) {
			void *m = mmap(NULL, CHUNK, PROT_READ | PROT_WRITE,
			    MAP_ANON | MAP_PRIVATE, -1, 0);
			if (m == MAP_FAILED) {
				size_t drop = nc / 10 + 1;
				if (verbose)
					printf("INFO mmap failed (%s) at %zu MB, "
					    "freeing %zu chunks\n", strerror(errno),
					    nc * 4, drop);
				while (drop-- && nc > 0) {
					munmap(c[--nc], CHUNK);
					c[nc] = NULL;
				}
				backoff = 1;
				nap(500000);
				continue;
			}
			c[nc] = m;
			for (p = 0; p < pages; p++) {
				uint64_t *w = (uint64_t *)(c[nc] + p * pagesz);
				w[0] = nc; w[1] = p; w[2] = gen;
				hogpages++;
			}
			nc++;
			if (nc == target)
				backoff = 0;
		} else {
			/* verify the old generation, write the next one */
			uint64_t ng = gen + 1;
			backoff = 0;
			for (i = 0; i < nc; i++) {
				for (p = 0; p < pages; p++) {
					uint64_t *w = (uint64_t *)(c[i] + p * pagesz);
					/* chunks added since gen started carry gen */
					if (w[0] != i || w[1] != p || w[2] > gen)
						failf("H", "chunk %zu page %zu: "
						    "expected (%zu,%zu,<=%llu) "
						    "observed (%llu,%llu,%llu)",
						    i, p, i, p,
						    (unsigned long long)gen,
						    (unsigned long long)w[0],
						    (unsigned long long)w[1],
						    (unsigned long long)w[2]);
					w[2] = ng;
					hogpages++;
				}
				if (now() - lastp >= 10) {
					lastp = now();
					printf("MEMHOG %zu\n", nc * 4);
					fflush(stdout);
				}
				if (end && now() >= end)
					break;
			}
			gen = ng;
			if (nc >= target)
				nap(10000);
			else
				backoff = 0;
		}
		if (now() - lastp >= 10) {
			lastp = now();
			printf("MEMHOG %zu\n", nc * 4);
			fflush(stdout);
		}
	}
	hogpages_print();
	printf("OK memhog H held %zu MB gen %llu\n", nc * 4,
	    (unsigned long long)gen);
	fflush(stdout);
	return 0;
}

/* ================= -W ================= */
#define BLK 4096
#define WCH (64 * 1024)
#define NBLK (WCH / BLK)

struct wthr {
	pthread_t th;
	int id;
	volatile uint64_t op_start_ms;	/* 0 = idle */
	const char *volatile op;
	uint64_t passes;
};
static struct wthr wt[64];
static volatile int stopflag;
static const char *dirp;

static void
mkblk(unsigned char *b, unsigned j, uint64_t blk, uint64_t gen)
{
	uint64_t *w = (uint64_t *)b, x = j * 0x100000001b3ULL ^ blk * 31 ^ gen * 1315423911ULL;
	size_t i;
	for (i = 4; i < BLK / 8; i++) {
		x = x * 6364136223846793005ULL + 1442695040888963407ULL;
		w[i] = x;
	}
	w[0] = 0x4d454d484f47ULL;
	w[1] = j;
	w[2] = blk;
	w[3] = gen;
}

static void
opstart(struct wthr *t, const char *op)
{
	t->op = op;
	__atomic_store_n(&t->op_start_ms, (uint64_t)(now() * 1000) + 1,
	    __ATOMIC_SEQ_CST);
}

static void
opend(struct wthr *t)
{
	uint64_t s = t->op_start_ms;
	double el = now() - (s - 1) / 1000.0;
	const char *op = t->op;
	__atomic_store_n(&t->op_start_ms, 0, __ATOMIC_SEQ_CST);
	if (el > lat_limit)
		failf("W", "%s stalled %.0f s", op, el);
}

static void *
wthread(void *arg)
{
	struct wthr *t = arg;
	unsigned j = t->id;
	size_t nchunk = ((size_t)zmb << 20) / WCH, i, k;
	uint64_t rs = seed * 1000 + j, pass = 0;
	size_t *order = malloc(nchunk * sizeof *order);
	unsigned char *buf = malloc(WCH), *rb = malloc(WCH);
	char path[1100];
	int fd;

	if (!order || !buf || !rb)
		failf("W", "malloc");
	snprintf(path, sizeof path, "%s/mh.%u", dirp, j);
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd == -1)
		DIE("W", path);
	while (!stopflag) {
		int incomplete = 0;
		pass++;
		for (i = 0; i < nchunk; i++)
			order[i] = i;
		if ((pass & 1) == 0)
			for (i = nchunk - 1; i > 0; i--) {
				size_t r = rnd(&rs) % (i + 1), tmp = order[i];
				order[i] = order[r];
				order[r] = tmp;
			}
		for (i = 0; i < nchunk; i++) {
			size_t c = order[i];
			if (stopflag) {
				incomplete = 1;
				break;
			}
			for (k = 0; k < NBLK; k++)
				mkblk(buf + k * BLK, j, c * NBLK + k, pass);
			opstart(t, "write()");
			if (pwrite(fd, buf, WCH, (off_t)c * WCH) != WCH)
				DIE("W", "pwrite");
			opend(t);
		}
		if (incomplete)
			break;
		if (pass % 3 == 0) {
			opstart(t, "fsync");
			if (fsync(fd) == -1)
				DIE("W", "fsync");
			opend(t);
		}
		for (i = 0; i < nchunk && !stopflag; i++) {
			size_t got = 0;
			opstart(t, "pread()");
			while (got < WCH) {
				ssize_t r = pread(fd, rb + got, WCH - got,
				    (off_t)i * WCH + got);
				if (r <= 0)
					DIE("W", "pread");
				got += r;
			}
			opend(t);
			for (k = 0; k < NBLK; k++) {
				unsigned char exp[BLK];
				mkblk(exp, j, i * NBLK + k, pass);
				if (memcmp(exp, rb + k * BLK, BLK) != 0) {
					size_t o;
					for (o = 0; o < BLK && exp[o] == rb[k * BLK + o]; o++)
						;
					failf("W", "%s offset %llu (pass %llu): "
					    "expected 0x%02x observed 0x%02x",
					    path, (unsigned long long)
					    ((uint64_t)i * WCH + k * BLK + o),
					    (unsigned long long)pass, exp[o],
					    rb[k * BLK + o]);
				}
			}
		}
		if (stopflag)
			break;
		t->passes = pass;
		printf("MEMHOG W pass %llu ok j=%u\n", (unsigned long long)pass, j);
		fflush(stdout);
	}
	close(fd);
	unlink(path);
	free(order);
	free(buf);
	free(rb);
	return NULL;
}

static int
writers(void)
{
	double t0 = now(), end = secs ? t0 + secs : 0;
	unsigned j;
	uint64_t total = 0;

	if (nthreads < 1 || nthreads > 60)
		failf("W", "bad -j");
	for (j = 0; j < nthreads; j++) {
		wt[j].id = j;
		if (pthread_create(&wt[j].th, NULL, wthread, &wt[j]))
			failf("W", "pthread_create");
	}
	while (!end || now() < end) {
		nap(500000);
		for (j = 0; j < nthreads; j++) {
			uint64_t s = __atomic_load_n(&wt[j].op_start_ms,
			    __ATOMIC_SEQ_CST);
			if (s && now() - (s - 1) / 1000.0 > lat_limit)
				failf("W", "%s stalled %.0f s (thread %u)",
				    wt[j].op, now() - (s - 1) / 1000.0, j);
		}
	}
	stopflag = 1;
	/* threads in the middle of an op are still watched */
	{
		int alive = 1;
		while (alive) {
			alive = 0;
			for (j = 0; j < nthreads; j++) {
				uint64_t s = __atomic_load_n(&wt[j].op_start_ms,
				    __ATOMIC_SEQ_CST);
				if (s) {
					alive = 1;
					if (now() - (s - 1) / 1000.0 > lat_limit)
						failf("W", "%s stalled %.0f s "
						    "(thread %u)", wt[j].op,
						    now() - (s - 1) / 1000.0, j);
				}
			}
			if (alive)
				nap(200000);
		}
	}
	for (j = 0; j < nthreads; j++) {
		pthread_join(wt[j].th, NULL);
		total += wt[j].passes;
	}
	printf("OK memhog W %llu passes\n", (unsigned long long)total);
	fflush(stdout);
	return 0;
}

static void
usage(void)
{
	fprintf(stderr, "usage: memhog -H [-m MB] [-t secs] [-v]\n"
	    "       memhog -W [-j threads] [-z MB] [-t secs] [-L secs] [-s seed] DIR\n");
	exit(2);
}

int
main(int argc, char **argv)
{
	int ch, mode = 0;
	size_t mb = 0;

	while ((ch = getopt(argc, argv, "HWm:z:j:t:L:s:T:v")) != -1) {
		switch (ch) {
		case 'H': case 'W': mode = ch; break;
		case 'm': mb = strtoull(optarg, NULL, 0); break;
		case 'z': zmb = strtoull(optarg, NULL, 0); break;
		case 'j': nthreads = strtoul(optarg, NULL, 0); break;
		case 't': secs = strtoul(optarg, NULL, 0); break;
		case 'L': lat_limit = strtoul(optarg, NULL, 0); break;
		case 's': seed = strtoull(optarg, NULL, 0); break;
		case 'T': break;
		case 'v': verbose = 1; break;
		default: usage();
		}
	}
	if (mode == 'H') {
		if (mb == 0) {
			double ph = (double)sysconf(_SC_PHYS_PAGES) *
			    (double)sysconf(_SC_PAGESIZE);
			mb = (size_t)(ph / (1 << 20) * 0.9);
		}
		return hog(mb);
	}
	if (mode == 'W' && argc - optind == 1 && zmb >= 1) {
		dirp = argv[optind];
		return writers();
	}
	usage();
	return 2;
}
