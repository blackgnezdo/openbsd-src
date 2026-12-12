/*
 * warmread: lockless warm reads must be atomic per write (UPC v_ioseq).
 *
 * usage: warmread [-t seconds] [-j threads] [-s seed] [-v] [-T name] DIR
 * subtests: rw rw_mmapread rw_proc trunc
 * build: cc -O2 -Wall -Werror -pthread -o warmread warmread.c
 */
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/wait.h>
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

static const char *prog = "warmread";
static const char *cur_test = "";
static int verbose;

static void
failf(const char *fmt, ...)
{
	char b[2048];
	int n;
	va_list ap;

	n = snprintf(b, sizeof b, "FAIL %s %s: ", prog, cur_test);
	va_start(ap, fmt);
	n += vsnprintf(b + n, sizeof b - n - 2, fmt, ap);
	va_end(ap);
	if (n > (int)sizeof b - 2)
		n = sizeof b - 2;
	b[n++] = '\n';
	if (write(1, b, n) < 0)
		_exit(1);
	_exit(1);
}

static void
onalrm(int sig)
{
	char b[256];
	int n = snprintf(b, sizeof b, "FAIL %s %s: watchdog (hang?)\n",
	    prog, cur_test);
	(void)sig;
	if (write(1, b, n) < 0)
		_exit(1);
	_exit(1);
}

static uint64_t
now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void
msleep(int ms)
{
	struct timespec ts = { 0, ms * 1000000L };
	nanosleep(&ts, NULL);
}

static uint64_t
mix64(uint64_t x)
{
	x += 0x9e3779b97f4a7c15ULL;
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
	x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
	return x ^ (x >> 31);
}

struct rng { uint64_t s; };
static uint64_t
rnd(struct rng *r)
{
	return mix64(r->s++);
}

/* ---- pattern: 8-byte word j of (slot,gen) ---- */
#define MAGIC 0x5eed0000u
static uint64_t
salt(unsigned slot, uint64_t j)
{
	return mix64(j + ((uint64_t)slot << 48) + 0x1234567);
}
static uint64_t
pword(unsigned slot, uint32_t gen, uint64_t j)
{
	return (((uint64_t)gen << 32) | (MAGIC | slot)) ^ salt(slot, j);
}
static void
fillpat(uint8_t *buf, size_t len, unsigned slot, uint32_t gen)
{
	size_t j, n;
	uint64_t w;

	for (j = 0; j * 8 < len; j++) {
		w = pword(slot, gen, j);
		n = len - j * 8 < 8 ? len - j * 8 : 8;
		memcpy(buf + j * 8, &w, n);
	}
}
/* decode word j of buf as (gen, slot) for position-salt of slotsalt */
static uint64_t
getword(const uint8_t *buf, size_t len, size_t j)
{
	uint64_t w = 0;
	size_t n = len - j * 8 < 8 ? len - j * 8 : 8;
	memcpy(&w, buf + j * 8, n);
	return w;
}

static const char *dir;
static char fpath[1024];

static void
sysfail(const char *what)
{
	failf("%s %s: %s", what, fpath, strerror(errno));
}

static void
xpwrite(int fd, const void *b, size_t n, off_t off)
{
	ssize_t r = pwrite(fd, b, n, off);
	if (r < 0)
		sysfail("pwrite");
	if ((size_t)r != n)
		failf("short pwrite %s off %lld len %zu ret %zd", fpath,
		    (long long)off, n, r);
}

static int
xopen(void)
{
	int fd = open(fpath, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		sysfail("open");
	return fd;
}

/* ---- worker spawning ---- */
#define MAXSLOT 64
struct shared {
	int stop;
	uint32_t started[MAXSLOT];
	uint32_t pub[MAXSLOT];
	uint64_t ops;
	/* trunc */
	uint32_t seq;
	uint32_t tgen;
	uint32_t tsize;
};
static struct shared *sh;
static int gfd;
static int g_nw, g_nr, g_nslots;
static int g_mode; /* 0 rw, 1 mmapread */
static uint64_t g_seed;

#define LD(p) __atomic_load_n(&(p), __ATOMIC_SEQ_CST)
#define ST(p, v) __atomic_store_n(&(p), (v), __ATOMIC_SEQ_CST)
#define ADD(p, v) __atomic_add_fetch(&(p), (v), __ATOMIC_SEQ_CST)

typedef void (*workfn)(int idx);
struct targ { workfn fn; int idx; };

static void *
tmain(void *a)
{
	struct targ *t = a;
	t->fn(t->idx);
	return NULL;
}

/* run n workers (threads or forked procs) until deadline; returns after stop */
static void
run_workers(workfn fn, int n, int procs, uint64_t deadline)
{
	pthread_t th[256];
	struct targ ta[256];
	pid_t pid[256];
	int i, st;

	if (n > 256)
		n = 256;
	for (i = 0; i < n; i++) {
		if (procs) {
			fflush(NULL);
			pid[i] = fork();
			if (pid[i] < 0)
				failf("fork: %s", strerror(errno));
			if (pid[i] == 0) {
				fn(i);
				_exit(0);
			}
		} else {
			ta[i].fn = fn;
			ta[i].idx = i;
			if (pthread_create(&th[i], NULL, tmain, &ta[i]))
				failf("pthread_create");
		}
	}
	while (now_ms() < deadline) {
		msleep(20);
		if (procs) {
			for (i = 0; i < n; i++)
				if (pid[i] > 0 &&
				    waitpid(pid[i], &st, WNOHANG) == pid[i]) {
					pid[i] = 0;
					if (!WIFEXITED(st) || WEXITSTATUS(st))
						_exit(1); /* child printed FAIL */
				}
		}
	}
	ST(sh->stop, 1);
	for (i = 0; i < n; i++) {
		if (procs) {
			if (pid[i] > 0) {
				waitpid(pid[i], &st, 0);
				if (!WIFEXITED(st) || WEXITSTATUS(st))
					_exit(1);
			}
		} else
			pthread_join(th[i], NULL);
	}
}

/* ---- rw family ---- */
#define SLOTSTRIDE 80000
#define SLOTOFF 123
#define SLOTLEN 70001

static void
check_slot(const uint8_t *buf, uint8_t *exp, unsigned slot, off_t off,
    uint32_t lo, uint32_t hi)
{
	uint64_t w0 = getword(buf, SLOTLEN, 0) ^ salt(slot, 0);
	uint32_t gen = w0 >> 32;
	size_t i, j;

	if ((uint32_t)w0 != (MAGIC | slot))
		failf("%s off %lld len %d: bad header word slot %u: decoded "
		    "slot/magic 0x%x gen %u (pub %u started %u)", fpath,
		    (long long)off, SLOTLEN, slot, (uint32_t)w0, gen, lo, hi);
	fillpat(exp, SLOTLEN, slot, gen);
	if (memcmp(buf, exp, SLOTLEN) != 0) {
		uint64_t w;
		for (i = 0; buf[i] == exp[i]; i++)
			;
		j = i / 8;
		w = getword(buf, SLOTLEN, j) ^ salt(slot, j);
		failf("%s off %lld len %d slot %u: torn read: first mismatch at "
		    "+%zu (file off %lld) expected 0x%02x observed 0x%02x; "
		    "header gen %u, gen seen at mismatch word %u (magic 0x%x); "
		    "pub %u started %u", fpath, (long long)off, SLOTLEN, slot, i,
		    (long long)(off + i), exp[i], buf[i], gen, (uint32_t)(w >> 32),
		    (uint32_t)w, lo, hi);
	}
	if (gen < lo || gen > hi)
		failf("%s off %lld len %d slot %u: gen %u outside [published "
		    "%u, started %u]", fpath, (long long)off, SLOTLEN, slot,
		    gen, lo, hi);
}

static void
rw_writer(int w)
{
	struct rng r = { g_seed * 1000 + 100 + w };
	uint8_t *buf = malloc(SLOTLEN + 8);
	uint32_t gens[MAXSLOT] = { 0 };
	int k;
	uint64_t ops = 0;

	while (!LD(sh->stop)) {
		do
			k = rnd(&r) % g_nslots;
		while (k % g_nw != w);
		gens[k]++;
		ST(sh->started[k], gens[k]);
		fillpat(buf, SLOTLEN, k, gens[k]);
		xpwrite(gfd, buf, SLOTLEN, (off_t)k * SLOTSTRIDE + SLOTOFF);
		ST(sh->pub[k], gens[k]);
		ops++;
	}
	ADD(sh->ops, ops);
}

static void
rw_reader(int idx)
{
	struct rng r = { g_seed * 1000 + 500 + idx };
	uint8_t *buf = malloc(SLOTLEN + 8), *exp = malloc(SLOTLEN + 8);
	uint8_t *map = MAP_FAILED;
	uint32_t last[MAXSLOT] = { 0 };
	size_t fsz = (size_t)g_nslots * SLOTSTRIDE + 256;
	uint64_t ops = 0;

	if (g_mode == 1) {
		map = mmap(NULL, fsz, PROT_READ, MAP_SHARED, gfd, 0);
		if (map == MAP_FAILED)
			sysfail("mmap");
	}
	while (!LD(sh->stop)) {
		int k = rnd(&r) % g_nslots;
		off_t off = (off_t)k * SLOTSTRIDE + SLOTOFF;
		uint32_t lo = LD(sh->pub[k]), hi;
		int usemap = g_mode == 1 && rnd(&r) % 3 == 0;

		if (!usemap) {
			ssize_t n = pread(gfd, buf, SLOTLEN, off);
			if (n < 0)
				sysfail("pread");
			if (n != SLOTLEN)
				failf("%s off %lld: short pread %zd of %d",
				    fpath, (long long)off, n, SLOTLEN);
			hi = LD(sh->started[k]);
			check_slot(buf, exp, k, off, lo, hi);
			{
				uint32_t g = (getword(buf, SLOTLEN, 0) ^
				    salt(k, 0)) >> 32;
				if (g < last[k])
					failf("%s off %lld slot %u: generation "
					    "went backwards: saw %u after %u",
					    fpath, (long long)off, k, g,
					    last[k]);
				last[k] = g;
			}
		} else {
			size_t j, i, nw = SLOTLEN / 8;
			memcpy(buf, map + off, SLOTLEN);
			hi = LD(sh->started[k]);
			for (j = 0; j < nw; j++) {
				uint64_t w = getword(buf, SLOTLEN, j);
				uint64_t d = w ^ salt(k, j);
				uint32_t g = d >> 32;
				if ((uint32_t)d == (MAGIC | k) && g >= lo &&
				    g <= hi && w == pword(k, g, j))
					continue;
				/* possibly torn at byte level: per-byte check */
				if (hi - lo > 256)
					continue;
				for (i = 0; i < 8; i++) {
					uint32_t gg;
					int ok = 0;
					for (gg = lo; gg <= hi && !ok; gg++) {
						uint64_t e = pword(k, gg, j);
						ok = ((w >> (8 * i)) & 0xff) ==
						    ((e >> (8 * i)) & 0xff);
					}
					if (!ok)
						failf("%s mmap read slot %u off "
						    "%lld: byte +%zu (file off "
						    "%lld) = 0x%02x matches no "
						    "gen in [%u,%u]; word "
						    "decodes slot/magic 0x%x "
						    "gen %u", fpath, k,
						    (long long)off, j * 8 + i,
						    (long long)(off + j * 8 + i),
						    buf[j * 8 + i], lo, hi,
						    (uint32_t)d, g);
				}
			}
		}
		ops++;
	}
	ADD(sh->ops, ops);
}

static void
rw_worker(int i)
{
	if (i < g_nw)
		rw_writer(i);
	else
		rw_reader(i);
}

static uint64_t
test_rw(int mode, int procs, int nthreads, uint64_t ms)
{
	int k;
	size_t fsz;
	uint8_t *buf = malloc(SLOTLEN + 8);

	g_mode = mode;
	g_nw = nthreads / 3 > 1 ? nthreads / 3 : 1;
	g_nr = nthreads - g_nw > 1 ? nthreads - g_nw : 1;
	g_nslots = 2 * g_nw;
	if (g_nslots > MAXSLOT)
		g_nslots = MAXSLOT;
	snprintf(fpath, sizeof fpath, "%s/warmread.rw.%d", dir, (int)getpid());
	gfd = xopen();
	fsz = (size_t)g_nslots * SLOTSTRIDE + 256;
	if (ftruncate(gfd, fsz) < 0)
		sysfail("ftruncate");
	for (k = 0; k < g_nslots; k++) {
		fillpat(buf, SLOTLEN, k, 0);
		xpwrite(gfd, buf, SLOTLEN, (off_t)k * SLOTSTRIDE + SLOTOFF);
	}
	memset(sh, 0, sizeof *sh);
	if (verbose)
		fprintf(stderr, "rw: %d writers %d readers %d slots procs=%d\n",
		    g_nw, g_nr, g_nslots, procs);
	run_workers(rw_worker, g_nw + g_nr, procs, now_ms() + ms);
	close(gfd);
	unlink(fpath);
	free(buf);
	return LD(sh->ops);
}

/* ---- trunc ---- */
static const uint32_t tsizes[] = { 0, 100, 4095, 4096, 4097, 8192, 12345,
    65536, 65537, 100000, 131089, 0, 4096, 8191 };
#define NTS (sizeof tsizes / sizeof tsizes[0])
#define TMAX 131089
#define TBUF 262144

static void
trunc_writer(int idx)
{
	struct rng r = { g_seed * 1000 + 77 + idx };
	uint8_t *buf = malloc(TBUF);
	uint64_t ops = 0;
	uint32_t gen = LD(sh->tgen);

	while (!LD(sh->stop)) {
		uint32_t S = tsizes[rnd(&r) % NTS];
		gen++;
		ADD(sh->seq, 1); /* odd */
		if (ftruncate(gfd, S) < 0)
			sysfail("ftruncate");
		fillpat(buf, S, 0, gen);
		if (S)
			xpwrite(gfd, buf, S, 0);
		ST(sh->tgen, gen);
		ST(sh->tsize, S);
		ADD(sh->seq, 1); /* even */
		ops++;
	}
	ADD(sh->ops, ops);
}

static void
trunc_reader(int idx)
{
	struct rng r = { g_seed * 1000 + 900 + idx };
	uint8_t *buf = malloc(TBUF), *exp = malloc(TBUF);
	uint32_t last = 0;
	uint64_t ops = 0;

	(void)r;
	while (!LD(sh->stop)) {
		uint32_t s1 = LD(sh->seq), s2, g1 = 0, sz1 = 0, lo, hi;
		struct stat sb;
		ssize_t n;
		size_t i, k;

		if ((s1 & 1) == 0) {
			g1 = LD(sh->tgen);
			sz1 = LD(sh->tsize);
		}
		lo = LD(sh->tgen);
		if (fstat(gfd, &sb) < 0)
			sysfail("fstat");
		n = pread(gfd, buf, TBUF, 0);
		if (n < 0)
			sysfail("pread");
		s2 = LD(sh->seq);
		hi = LD(sh->tgen) + 1; /* writer may have started gen+1 */
		if (sb.st_size > TMAX || n > TMAX)
			failf("%s: size beyond max: st_size %lld n %zd (seq "
			    "%u..%u)", fpath, (long long)sb.st_size, n, s1, s2);
		if (n > 0 && n < 8)
			failf("%s: odd short read n=%zd", fpath, n);
		if (n >= 8) {
			uint64_t w0 = getword(buf, n, 0);
			if (w0 == 0) {
				for (i = 0; i < (size_t)n && buf[i] == 0; i++)
					;
				if (i != (size_t)n)
					failf("%s: zero head but nonzero byte "
					    "0x%02x at +%zu of n=%zd (seq "
					    "%u..%u)", fpath, buf[i], i, n,
					    s1, s2);
			} else {
				uint64_t d = w0 ^ salt(0, 0);
				uint32_t g = d >> 32;
				if ((uint32_t)d != MAGIC || g > hi || g < lo)
					failf("%s: bad header: decoded magic 0x%x gen "
					    "%u (known gens [%u..%u], last %u) n=%zd "
					    "seq %u..%u", fpath, (uint32_t)d, g, lo, hi,
					    last, n, s1, s2);
				if (g < last)
					failf("%s: generation went backwards: "
					    "saw %u after %u (n=%zd seq %u..%u)",
					    fpath, g, last, n, s1, s2);
				last = g;
				fillpat(exp, n, 0, g);
				for (k = 0; k < (size_t)n && buf[k] == exp[k]; k++)
					;
				for (i = k; i < (size_t)n; i++)
					if (buf[i] != 0)
						failf("%s: gen %u: pattern ends "
						    "at +%zu then nonzero byte "
						    "0x%02x (expected 0x%02x) at "
						    "+%zu, n=%zd, seq %u..%u",
						    fpath, g, k, buf[i], exp[i],
						    i, n, s1, s2);
			}
		}
		if (s1 == s2 && (s1 & 1) == 0) {
			/* no truncate+write overlapped the read */
			if ((uint32_t)n != sz1 || sb.st_size != sz1)
				failf("%s: stable state gen %u: expected size "
				    "%u, pread returned %zd, fstat %lld (seq "
				    "%u..%u)", fpath, g1, sz1, n,
				    (long long)sb.st_size, s1, s2);
			fillpat(exp, n, 0, g1);
			if (memcmp(buf, exp, n) != 0) {
				for (i = 0; buf[i] == exp[i]; i++)
					;
				failf("%s: stable state gen %u size %u: "
				    "mismatch at +%zu expected 0x%02x observed "
				    "0x%02x (seq %u..%u)", fpath, g1, sz1, i,
				    exp[i], buf[i], s1, s2);
			}
		}
		ops++;
	}
	ADD(sh->ops, ops);
}

static void
trunc_worker(int i)
{
	if (i == 0)
		trunc_writer(i);
	else
		trunc_reader(i);
}

static uint64_t
test_trunc(int nthreads, uint64_t ms)
{
	uint8_t *buf = malloc(TBUF);

	snprintf(fpath, sizeof fpath, "%s/warmread.trunc.%d", dir,
	    (int)getpid());
	gfd = xopen();
	memset(sh, 0, sizeof *sh);
	fillpat(buf, 100000, 0, 0);
	xpwrite(gfd, buf, 100000, 0);
	sh->tsize = 100000;
	run_workers(trunc_worker, nthreads < 2 ? 2 : nthreads, 0,
	    now_ms() + ms);
	close(gfd);
	unlink(fpath);
	free(buf);
	return LD(sh->ops);
}

int
main(int argc, char **argv)
{
	int c, secs = 60, nthreads = 8, i, nrun = 0;
	const char *only = NULL;
	static const char *names[] = { "rw", "rw_mmapread", "rw_proc", "trunc" };
	int sel[4];

	g_seed = 1;
	while ((c = getopt(argc, argv, "t:j:s:T:v")) != -1) {
		switch (c) {
		case 't': secs = atoi(optarg); break;
		case 'j': nthreads = atoi(optarg); break;
		case 's': g_seed = strtoull(optarg, NULL, 0); break;
		case 'T': only = optarg; break;
		case 'v': verbose = 1; break;
		default:
			fprintf(stderr, "usage: %s [-t secs] [-j threads] "
			    "[-s seed] [-v] [-T test] DIR\n", prog);
			return 2;
		}
	}
	if (optind + 1 != argc) {
		fprintf(stderr, "usage: %s [-t secs] [-j threads] [-s seed] "
		    "[-v] [-T test] DIR\n", prog);
		return 2;
	}
	dir = argv[optind];
	if (nthreads < 3)
		nthreads = 3;
	if (nthreads > 128)
		nthreads = 128;
	for (i = 0; i < 4; i++) {
		sel[i] = only == NULL || strcmp(only, names[i]) == 0;
		nrun += sel[i];
	}
	if (nrun == 0) {
		fprintf(stderr, "%s: unknown test %s\n", prog, only);
		return 2;
	}
	sh = mmap(NULL, sizeof *sh, PROT_READ | PROT_WRITE,
	    MAP_SHARED | MAP_ANON, -1, 0);
	if (sh == MAP_FAILED)
		failf("mmap shared: %s", strerror(errno));
	signal(SIGALRM, onalrm);
	alarm(secs + 120);
	setvbuf(stdout, NULL, _IOLBF, 0);

	for (i = 0; i < 4; i++) {
		uint64_t ms = (uint64_t)secs * 1000 / nrun, ops = 0;
		if (!sel[i])
			continue;
		cur_test = names[i];
		switch (i) {
		case 0: ops = test_rw(0, 0, nthreads, ms); break;
		case 1: ops = test_rw(1, 0, nthreads, ms); break;
		case 2: ops = test_rw(0, 1, nthreads, ms); break;
		case 3: ops = test_trunc(nthreads, ms); break;
		}
		printf("OK %s %s %llu\n", prog, names[i], (unsigned long long)ops);
	}
	return 0;
}
