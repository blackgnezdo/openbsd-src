/*
 * truncmap: truncate vs mmap semantics.
 *
 *   truncmap [-t secs] [-j threads] [-s seed] [-v] [-K] [-M modeldir]
 *            [-T sigbus|shrinkgrow|pasteof|racemap]... DIR      (default: all)
 *   truncmap -R [-M modeldir] [-v] DIR      verify files kept by "-K -T pasteof"
 *
 * Page size is sysconf's.  File content is pat(offset), never zero, so a
 * stale byte surviving a truncate is always distinguishable from zero.
 *   sigbus      3.5-page file, 8-page map: pages beyond EOF's page SIGBUS,
 *               shrink to 1 page -> page 1.. SIGBUS, grow to 8 -> all zero.
 *   shrinkgrow  mapped, dirty tail, ftruncate(random) + ftruncate(back):
 *               [newsize, end) reads zero by pread, by the mapping and by a
 *               new mapping.  Second half of the time: a racing variant where
 *               a truncator thread publishes (seqlock) the exact state
 *               (pattern bound) and a pread reader and a mapping reader
 *               verify it whenever the seqlock is stable around the read.
 *   pasteof     stores into the mapping past EOF but in EOF's page must not
 *               become file data after the file grows (ftruncate / pwrite /
 *               grow within the same page / without msync).  -K keeps the
 *               files and a model in modeldir for the -R phase after remount.
 *   racemap     stores through a mapping (SIGBUS caught per thread) race
 *               shrinking/growing ftruncate; end: truncate to 0, extend,
 *               everything must read zero (map, fresh map, pread).
 */
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const char *prog = "truncmap";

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

static int verbose, keep;
static uint64_t seed = 1, ops;
static size_t P;		/* page size */
static unsigned nthreads = 4;
static const char *dirp, *modeldir = "/tmp/truncmap.model";
#define OPS(n) __atomic_add_fetch(&ops, (n), __ATOMIC_RELAXED)

static inline unsigned char
pat(uint64_t off)
{
	return (unsigned char)(((off * 2654435761u) >> 13) | 1);
}

/* ---- SIGBUS / SIGSEGV catching, per thread ---- */
static __thread sigjmp_buf tjb;
static __thread volatile sig_atomic_t tarmed;

static void
sig_handler(int sig)
{
	if (tarmed)
		siglongjmp(tjb, sig);
	{
		const char m[] = "FAIL truncmap signal: unexpected SIGBUS/"
		    "SEGV outside a guarded access\n";
		ssize_t r = write(1, m, sizeof m - 1);
		(void)r;
		_exit(1);
	}
}

static void
install_handlers(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = sig_handler;
	sigemptyset(&sa.sa_mask);
	if (sigaction(SIGBUS, &sa, NULL) == -1 ||
	    sigaction(SIGSEGV, &sa, NULL) == -1)
		DIE("setup", "sigaction");
}

/* guarded accesses: return 0 or the signal number caught */
static int
g_read(volatile unsigned char *p, unsigned char *out)
{
	int r = sigsetjmp(tjb, 1);
	if (r == 0) {
		tarmed = 1;
		*out = *p;
		tarmed = 0;
		return 0;
	}
	tarmed = 0;
	return r;
}

static int
g_write(volatile unsigned char *p, unsigned char v)
{
	int r = sigsetjmp(tjb, 1);
	if (r == 0) {
		tarmed = 1;
		*p = v;
		tarmed = 0;
		return 0;
	}
	tarmed = 0;
	return r;
}

static int
g_copy(void *dst, const volatile void *src, size_t n)
{
	int r = sigsetjmp(tjb, 1);
	if (r == 0) {
		size_t i;
		tarmed = 1;
		for (i = 0; i < n; i++)
			((unsigned char *)dst)[i] = ((const volatile unsigned char *)src)[i];
		tarmed = 0;
		return 0;
	}
	tarmed = 0;
	return r;
}

static int
g_fill(volatile unsigned char *p, size_t n, unsigned char v)
{
	int r = sigsetjmp(tjb, 1);
	if (r == 0) {
		size_t i;
		tarmed = 1;
		for (i = 0; i < n; i++)
			p[i] = v;
		tarmed = 0;
		return 0;
	}
	tarmed = 0;
	return r;
}

static const char *
signame(int s)
{
	return s == SIGBUS ? "SIGBUS" : s == SIGSEGV ? "SIGSEGV" : "none";
}

/* ---- model: content = pat below bound, tailval at tailoff, else zero ---- */
struct model {
	char name[32];
	uint64_t size, bound, tailoff, tailval;
};

static inline unsigned char
expect(const struct model *m, uint64_t off)
{
	if (off < m->bound)
		return pat(off);
	if (off == m->tailoff && m->tailoff != 0)
		return (unsigned char)m->tailval;
	return 0;
}

static void
cmpbuf(const char *sub, const char *name, const char *how,
    const struct model *m, const unsigned char *buf, uint64_t base, size_t n)
{
	size_t i;
	for (i = 0; i < n; i++) {
		unsigned char e = expect(m, base + i);
		if (buf[i] != e)
			failf(sub, "%s/%s offset %llu (page %llu): expected 0x%02x "
			    "observed 0x%02x", name, how,
			    (unsigned long long)(base + i),
			    (unsigned long long)((base + i) / P), e, buf[i]);
	}
}

static void
chk_pread(const char *sub, const char *name, int fd, const struct model *m)
{
	unsigned char *buf = malloc(m->size ? m->size : 1);
	size_t got = 0;
	struct stat st;
	if (buf == NULL)
		failf(sub, "malloc");
	if (fstat(fd, &st) == -1)
		DIE(sub, "fstat");
	if ((uint64_t)st.st_size != m->size)
		failf(sub, "%s size %llu expected %llu", name,
		    (unsigned long long)st.st_size, (unsigned long long)m->size);
	while (got < m->size) {
		ssize_t r = pread(fd, buf + got, m->size - got, got);
		if (r < 0)
			DIE(sub, "pread");
		if (r == 0)
			failf(sub, "%s pread EOF at %zu, size is %llu", name,
			    got, (unsigned long long)m->size);
		got += r;
	}
	cmpbuf(sub, name, "pread", m, buf, 0, m->size);
	free(buf);
}

/* read [0,n) through a mapping at mp, page by page; n <= file size */
static void
chk_mapped(const char *sub, const char *name, const char *how,
    volatile unsigned char *mp, size_t n, const struct model *m)
{
	unsigned char *buf = malloc(P);
	size_t off;
	if (buf == NULL)
		failf(sub, "malloc");
	for (off = 0; off < n; off += P) {
		size_t l = n - off < P ? n - off : P;
		int s = g_copy(buf, mp + off, l);
		if (s)
			failf(sub, "%s/%s offset %zu (page %zu): %s reading "
			    "inside file", name, how, off, off / P, signame(s));
		cmpbuf(sub, name, how, m, buf, off, l);
	}
	free(buf);
}

static void
chk_newmap(const char *sub, const char *name, int fd, const struct model *m)
{
	void *mp;
	if (m->size == 0)
		return;
	mp = mmap(NULL, m->size, PROT_READ, MAP_SHARED, fd, 0);
	if (mp == MAP_FAILED)
		DIE(sub, "mmap");
	chk_mapped(sub, name, "newmap", mp, m->size, m);
	munmap(mp, m->size);
}

static void
pwrite_all(const char *sub, int fd, const void *b, size_t n, off_t off)
{
	if (pwrite(fd, b, n, off) != (ssize_t)n)
		DIE(sub, "pwrite");
}

static void
write_pat(const char *sub, int fd, uint64_t from, uint64_t to)
{
	unsigned char *b = malloc(to - from);
	uint64_t i;
	if (b == NULL)
		failf(sub, "malloc");
	for (i = from; i < to; i++)
		b[i - from] = pat(i);
	pwrite_all(sub, fd, b, to - from, from);
	free(b);
}

static int
open_new(const char *sub, const char *name)
{
	char path[1100];
	int fd;
	snprintf(path, sizeof path, "%s/%s", dirp, name);
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd == -1)
		DIE(sub, path);
	return fd;
}

static void
rm(const char *name)
{
	char path[1100];
	snprintf(path, sizeof path, "%s/%s", dirp, name);
	unlink(path);
}

/* ================= sigbus ================= */
static void
t_sigbus(void)
{
	const char *sub = "sigbus", *nm = "sigbus.dat";
	struct model m;
	int fd = open_new(sub, nm);
	volatile unsigned char *mp;
	unsigned char b;
	size_t pg;
	int s;

	memset(&m, 0, sizeof m);
	snprintf(m.name, sizeof m.name, "%s", nm);
	m.size = 3 * P + P / 2;
	m.bound = m.size;
	write_pat(sub, fd, 0, m.size);
	mp = mmap(NULL, 8 * P, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (mp == MAP_FAILED)
		DIE(sub, "mmap 8 pages");
	/* within EOF's page: fine, zero past EOF */
	chk_mapped(sub, nm, "map", mp, 4 * P, &m);
	for (pg = 0; pg < 4; pg++) {
		unsigned char v = pat(pg * P);
		if ((s = g_write(mp + pg * P, v)) != 0)
			failf(sub, "%s store page %zu: %s inside EOF's page",
			    nm, pg, signame(s));
	}
	for (pg = 4; pg < 8; pg++) {
		if ((s = g_read(mp + pg * P, &b)) != SIGBUS)
			failf(sub, "%s read page %zu offset %zu beyond EOF page "
			    "(size %llu): expected SIGBUS got %s", nm, pg,
			    pg * P, (unsigned long long)m.size, signame(s));
		if ((s = g_write(mp + pg * P + 5, 1)) != SIGBUS)
			failf(sub, "%s store page %zu beyond EOF page: expected "
			    "SIGBUS got %s", nm, pg, signame(s));
	}
	if (ftruncate(fd, P) == -1)
		DIE(sub, "ftruncate 1 page");
	m.size = m.bound = P;
	chk_mapped(sub, nm, "map-after-shrink", mp, P, &m);
	for (pg = 1; pg < 8; pg++) {
		if ((s = g_read(mp + pg * P, &b)) != SIGBUS)
			failf(sub, "%s read page %zu offset %zu after "
			    "ftruncate(1 page): expected SIGBUS got %s", nm, pg,
			    pg * P, signame(s));
		if ((s = g_write(mp + pg * P + 5, 1)) != SIGBUS)
			failf(sub, "%s store page %zu after ftruncate(1 page): "
			    "expected SIGBUS got %s", nm, pg, signame(s));
	}
	if (ftruncate(fd, 8 * P) == -1)
		DIE(sub, "ftruncate 8 pages");
	m.size = 8 * P;
	chk_mapped(sub, nm, "map-after-grow", mp, 8 * P, &m);
	chk_pread(sub, nm, fd, &m);
	chk_newmap(sub, nm, fd, &m);
	/* previously SIGBUSing pages are storable now */
	if ((s = g_write(mp + 5 * P + 17, 0x77)) != 0)
		failf(sub, "%s store page 5 after grow: %s", nm, signame(s));
	m.tailoff = 5 * P + 17;
	m.tailval = 0x77;
	if (msync((void *)mp, 8 * P, MS_SYNC) == -1)	/* not testing coherence here */
		DIE(sub, "msync");
	chk_pread(sub, nm, fd, &m);
	munmap((void *)mp, 8 * P);
	close(fd);
	rm(nm);
	OPS(1);
	printf("OK truncmap sigbus 1\n");
	fflush(stdout);
}

/* ================= shrinkgrow ================= */
static void
refill(const char *sub, int fd, volatile unsigned char *mp, size_t sz,
    uint64_t *rs)
{
	uint64_t r = rnd(rs);
	if (r & 1) {
		write_pat(sub, fd, 0, sz);
	} else {
		unsigned char *b = malloc(sz);
		size_t i;
		int s;
		if (b == NULL)
			failf(sub, "malloc");
		for (i = 0; i < sz; i++)
			b[i] = pat(i);
		/* dirty it through the map, page by page */
		for (i = 0; i < sz; i += P) {
			size_t l = sz - i < P ? sz - i : P;
			if ((s = g_fill(mp + i, 0, 0)) != 0)
				failf(sub, "map %s", signame(s));
			{
				size_t j;
				for (j = 0; j < l; j++)
					if ((s = g_write(mp + i + j, b[i + j])))
						failf(sub, "store off %zu: %s",
						    i + j, signame(s));
			}
		}
		free(b);
	}
	if (((r >> 8) & 7) == 0 && msync((void *)mp, sz, MS_SYNC) == -1)
		DIE(sub, "msync");
	if (((r >> 12) & 7) == 0 && fsync(fd) == -1)
		DIE(sub, "fsync");
}

#define NPG 5
static void
shrinkgrow_single(double secs, uint64_t *rs)
{
	const char *sub = "shrinkgrow", *nm = "shrinkgrow.dat";
	int fd = open_new(sub, nm);
	size_t full = NPG * P;
	struct model m;
	volatile unsigned char *mp;
	double end = now() + secs;
	unsigned long it = 0;

	memset(&m, 0, sizeof m);
	snprintf(m.name, sizeof m.name, "%s", nm);
	m.size = full;
	if (ftruncate(fd, full) == -1)
		DIE(sub, "ftruncate");
	mp = mmap(NULL, full, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (mp == MAP_FAILED)
		DIE(sub, "mmap");
	refill(sub, fd, mp, full, rs);
	m.bound = full;
	while (now() < end || it < 5) {
		uint64_t r = rnd(rs);
		size_t K = (r & 7) == 0 ? ((r >> 8) % (NPG + 1)) * P :
		    (r >> 8) % (full + 1);
		unsigned char b;
		struct stat st;
		int s;

		if (m.bound < full || (r >> 40) % 4 == 0) {
			refill(sub, fd, mp, full, rs);
			m.bound = full;
		}
		if ((r >> 44) & 1)
			(void)g_read(mp + (K < full ? K : full - 1), &b);
		if (ftruncate(fd, K) == -1)
			DIE(sub, "ftruncate shrink");
		if (fstat(fd, &st) == -1 || (size_t)st.st_size != K)
			failf(sub, "%s size after shrink %lld expected %zu", nm,
			    (long long)st.st_size, K);
		if (K < m.bound)
			m.bound = K;
		/* rest of EOF's page reads zero through the map */
		if (K % P) {
			size_t e = (K / P + 1) * P - K, i;
			for (i = 0; i < e; i++)
				if ((s = g_read(mp + K + i, &b)) != 0 || b != 0)
					failf(sub, "%s map offset %zu (page %zu) "
					    "after ftruncate(%zu): expected 0 "
					    "observed %s 0x%02x", nm, K + i,
					    (K + i) / P, K, signame(s), b);
		}
		if (ftruncate(fd, full) == -1)
			DIE(sub, "ftruncate grow");
		m.size = full;
		chk_pread(sub, nm, fd, &m);
		chk_mapped(sub, nm, "map", mp, full, &m);
		chk_newmap(sub, nm, fd, &m);
		it++;
		OPS(1);
	}
	munmap((void *)mp, full);
	close(fd);
	rm(nm);
}

struct sg {
	int fd;
	volatile unsigned char *mp;
	size_t full;
	uint32_t seq;		/* odd while the truncator is changing things */
	uint64_t pk;		/* pattern valid below pk, zero from pk to end */
	volatile int stop;
	uint64_t checks[2], skipped[2];
};
static struct sg sg;

static void *
sg_trunc(void *arg)
{
	uint64_t rs = seed * 77 + 1;
	(void)arg;
	while (!sg.stop) {
		uint64_t r = rnd(&rs);
		__atomic_add_fetch(&sg.seq, 1, __ATOMIC_SEQ_CST);	/* odd */
		if (sg.pk < sg.full && (r & 3) != 0) {
			/* re-establish the pattern */
			if (r & 4) {
				write_pat("shrinkgrow", sg.fd, 0, sg.full);
			} else {
				size_t i;
				int s;
				for (i = 0; i < sg.full; i++)
					if ((s = g_write(sg.mp + i, pat(i))))
						failf("shrinkgrow", "race: store "
						    "off %zu: %s", i, signame(s));
			}
			__atomic_store_n(&sg.pk, sg.full, __ATOMIC_SEQ_CST);
		} else {
			size_t K = (r & 8) ? ((r >> 8) % (NPG + 1)) * P :
			    (r >> 8) % (sg.full + 1);
			if (K < sg.pk)
				__atomic_store_n(&sg.pk, K, __ATOMIC_SEQ_CST);
			if (ftruncate(sg.fd, K) == -1)
				DIE("shrinkgrow", "race ftruncate shrink");
			if ((r >> 30) & 1)
				nap(rnd(&rs) % 100);
			if (ftruncate(sg.fd, sg.full) == -1)
				DIE("shrinkgrow", "race ftruncate grow");
		}
		__atomic_add_fetch(&sg.seq, 1, __ATOMIC_SEQ_CST);	/* even */
		nap(rnd(&rs) % 400);
		OPS(1);
	}
	return NULL;
}

static void *
sg_reader(void *arg)
{
	size_t k = (size_t)arg, off;
	unsigned char *buf = malloc(sg.full);
	if (buf == NULL)
		failf("shrinkgrow", "malloc");
	while (!sg.stop) {
		uint32_t s1 = __atomic_load_n(&sg.seq, __ATOMIC_SEQ_CST), s2;
		uint64_t pk;
		int sig = 0;
		size_t got = 0;
		if (s1 & 1) {
			nap(20);
			continue;
		}
		pk = __atomic_load_n(&sg.pk, __ATOMIC_SEQ_CST);
		if (k == 0) {
			while (got < sg.full) {
				ssize_t r = pread(sg.fd, buf + got, sg.full - got, got);
				if (r < 0)
					DIE("shrinkgrow", "race pread");
				if (r == 0)
					break;
				got += r;
			}
		} else {
			for (off = 0; off < sg.full && !sig; off += P)
				sig = g_copy(buf + off, sg.mp + off, P);
		}
		s2 = __atomic_load_n(&sg.seq, __ATOMIC_SEQ_CST);
		if (s1 != s2) {
			sg.skipped[k]++;
			continue;
		}
		if (sig)
			failf("shrinkgrow", "race map read: %s with file at "
			    "full size and no truncate in flight (seq %u)",
			    signame(sig), s1);
		if (k == 0 && got != sg.full)
			failf("shrinkgrow", "race pread got %zu of %zu bytes "
			    "with stable seq %u", got, sg.full, s1);
		for (off = 0; off < sg.full; off++) {
			unsigned char e = off < pk ? pat(off) : 0;
			if (buf[off] != e)
				failf("shrinkgrow", "race %s offset %zu (page "
				    "%zu): expected 0x%02x observed 0x%02x "
				    "(stable seq %u, pattern bound %llu)",
				    k ? "map" : "pread", off, off / P, e,
				    buf[off], s1, (unsigned long long)pk);
		}
		sg.checks[k]++;
		OPS(1);
	}
	free(buf);
	return NULL;
}

static void
shrinkgrow_race(double secs)
{
	const char *nm = "shrinkgrow-race.dat";
	pthread_t t = 0, r0 = 0, r1 = 0;

	memset(&sg, 0, sizeof sg);
	sg.fd = open_new("shrinkgrow", nm);
	sg.full = NPG * P;
	if (ftruncate(sg.fd, sg.full) == -1)
		DIE("shrinkgrow", "ftruncate");
	sg.mp = mmap(NULL, sg.full, PROT_READ | PROT_WRITE, MAP_SHARED, sg.fd, 0);
	if (sg.mp == MAP_FAILED)
		DIE("shrinkgrow", "mmap");
	write_pat("shrinkgrow", sg.fd, 0, sg.full);
	sg.pk = sg.full;
	if (pthread_create(&t, NULL, sg_trunc, NULL) ||
	    pthread_create(&r0, NULL, sg_reader, (void *)0) ||
	    pthread_create(&r1, NULL, sg_reader, (void *)1))
		failf("shrinkgrow", "pthread_create");
	nap((long)(secs * 1e6));
	sg.stop = 1;
	pthread_join(t, NULL);
	pthread_join(r0, NULL);
	pthread_join(r1, NULL);
	if (verbose)
		printf("INFO shrinkgrow race: pread checks %llu (skipped %llu), "
		    "map checks %llu (skipped %llu)\n",
		    (unsigned long long)sg.checks[0],
		    (unsigned long long)sg.skipped[0],
		    (unsigned long long)sg.checks[1],
		    (unsigned long long)sg.skipped[1]);
	munmap((void *)sg.mp, sg.full);
	close(sg.fd);
	rm(nm);
}

static void
t_shrinkgrow(double secs)
{
	uint64_t rs = seed;
	wd_arm((unsigned)secs + 120, "shrinkgrow");
	shrinkgrow_single(secs / 2, &rs);
	shrinkgrow_race(secs / 2);
	alarm(0);
	printf("OK truncmap shrinkgrow %llu\n", (unsigned long long)ops);
	fflush(stdout);
}

/* ================= pasteof ================= */
static struct model pmodels[8];
static int npm;

static void
pasteof_one(char v)
{
	const char *sub = "pasteof";
	char nm[32];
	struct model m;
	int fd, s;
	volatile unsigned char *mp;
	size_t eof = P + P / 2, i;
	unsigned char b, tail = 0x5a;
	struct stat st;
	unsigned char tmp[16];

	snprintf(nm, sizeof nm, "pasteof.%c", v);
	memset(&m, 0, sizeof m);
	snprintf(m.name, sizeof m.name, "%s", nm);
	fd = open_new(sub, nm);
	write_pat(sub, fd, 0, eof);
	mp = mmap(NULL, 2 * P, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (mp == MAP_FAILED)
		DIE(sub, "mmap");
	/* store between EOF and the end of its page */
	if ((s = g_fill(mp + eof, 2 * P - eof, 0xee)) != 0)
		failf(sub, "%s store at offsets [%zu,%zu) past EOF in EOF's "
		    "page: %s", nm, eof, 2 * P, signame(s));
	if (v != 'd' && msync((void *)mp, 2 * P, MS_SYNC) == -1)
		DIE(sub, "msync");
	if (fstat(fd, &st) == -1)
		DIE(sub, "fstat");
	if ((size_t)st.st_size != eof)
		failf(sub, "%s size changed to %lld by a store past EOF "
		    "(expected %zu)", nm, (long long)st.st_size, eof);
	if (pread(fd, tmp, sizeof tmp, eof) != 0)
		failf(sub, "%s pread at EOF %zu returned data", nm, eof);

	switch (v) {
	case 'a':
	case 'd':
		if (v == 'd') {
			munmap((void *)mp, 2 * P);
			mp = NULL;
		}
		if (ftruncate(fd, 3 * P) == -1)
			DIE(sub, "ftruncate 3 pages");
		m.size = 3 * P;
		break;
	case 'b':
		pwrite_all(sub, fd, &tail, 1, 2 * P + P / 2);
		m.size = 2 * P + P / 2 + 1;
		m.tailoff = 2 * P + P / 2;
		m.tailval = tail;
		break;
	case 'c':
		/* grow within the same page first */
		if (ftruncate(fd, eof + P / 4) == -1)
			DIE(sub, "ftruncate +1/4 page");
		m.size = eof + P / 4;
		m.bound = eof;
		chk_pread(sub, nm, fd, &m);
		chk_mapped(sub, nm, "origmap-1.75", mp, m.size, &m);
		if (ftruncate(fd, 3 * P) == -1)
			DIE(sub, "ftruncate 3 pages");
		m.size = 3 * P;
		break;
	}
	m.bound = eof;
	for (i = 0; i < 1; i++) {
		chk_pread(sub, nm, fd, &m);
		chk_newmap(sub, nm, fd, &m);
		if (mp != NULL)
			chk_mapped(sub, nm, "origmap", mp,
			    m.size < 2 * P ? m.size : 2 * P, &m);
	}
	(void)b;
	if (mp != NULL)
		munmap((void *)mp, 2 * P);
	if (fsync(fd) == -1)
		DIE(sub, "fsync");
	close(fd);
	{
		char path[1100];
		snprintf(path, sizeof path, "%s/%s", dirp, nm);
		fd = open(path, O_RDWR);
		if (fd == -1)
			DIE(sub, "reopen");
		chk_pread(sub, nm, fd, &m);
		chk_newmap(sub, nm, fd, &m);
		close(fd);
	}
	if (keep)
		pmodels[npm++] = m;
	else
		rm(nm);
	OPS(1);
}

static void
t_pasteof(void)
{
	char path[1100];
	int i;
	wd_arm(300, "pasteof");
	for (i = 0; i < 4; i++)
		pasteof_one("abcd"[i]);
	if (keep) {
		int mfd;
		mkdir(modeldir, 0755);
		snprintf(path, sizeof path, "%s/pasteof.model", modeldir);
		mfd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (mfd == -1)
			DIE("pasteof", path);
		if (write(mfd, pmodels, sizeof pmodels[0] * npm) !=
		    (ssize_t)(sizeof pmodels[0] * npm))
			DIE("pasteof", "write model");
		fsync(mfd);
		close(mfd);
	}
	alarm(0);
	printf("OK truncmap pasteof %d\n", i);
	fflush(stdout);
}

static void
t_verify(void)
{
	char path[1100];
	struct model ms[8];
	ssize_t n;
	int mfd, i, cnt;
	wd_arm(300, "pasteof verify");
	snprintf(path, sizeof path, "%s/pasteof.model", modeldir);
	mfd = open(path, O_RDONLY);
	if (mfd == -1)
		DIE("verify", path);
	n = read(mfd, ms, sizeof ms);
	if (n <= 0 || n % sizeof ms[0])
		failf("verify", "bad model file %s", path);
	cnt = n / sizeof ms[0];
	for (i = 0; i < cnt; i++) {
		int fd;
		snprintf(path, sizeof path, "%s/%s", dirp, ms[i].name);
		fd = open(path, O_RDONLY);
		if (fd == -1)
			DIE("verify", path);
		chk_pread("verify", ms[i].name, fd, &ms[i]);
		chk_newmap("verify", ms[i].name, fd, &ms[i]);
		close(fd);
	}
	alarm(0);
	printf("OK truncmap verify %d\n", cnt);
	fflush(stdout);
}

/* ================= racemap ================= */
#define RPG 16
static struct {
	int fd;
	volatile unsigned char *mp;
	volatile int stop;
	uint64_t stores, bus, truncs;
} rm_;

static void *
rm_store(void *arg)
{
	uint64_t rs = seed * 131 + (size_t)arg;
	while (!rm_.stop) {
		uint64_t r = rnd(&rs);
		size_t off = (r >> 8) % (RPG * P);
		int s = g_write(rm_.mp + off, (unsigned char)r);
		if (s == SIGBUS)
			__atomic_add_fetch(&rm_.bus, 1, __ATOMIC_RELAXED);
		else if (s)
			failf("racemap", "store offset %zu: %s", off, signame(s));
		else
			__atomic_add_fetch(&rm_.stores, 1, __ATOMIC_RELAXED);
	}
	return NULL;
}

static void *
rm_trunc(void *arg)
{
	uint64_t rs = seed * 17;
	(void)arg;
	while (!rm_.stop) {
		uint64_t r = rnd(&rs);
		off_t sz = (r & 3) == 0 ? ((r >> 8) % (RPG + 1)) * P :
		    (off_t)((r >> 8) % (RPG * P + 1));
		if (ftruncate(rm_.fd, sz) == -1)
			DIE("racemap", "ftruncate");
		__atomic_add_fetch(&rm_.truncs, 1, __ATOMIC_RELAXED);
		if (r & 0x10000)
			nap(rnd(&rs) % 300);
		if ((r >> 20) % 16 == 0 && fsync(rm_.fd) == -1)
			DIE("racemap", "fsync");
	}
	return NULL;
}

static void *
rm_read(void *arg)
{
	uint64_t rs = seed * 19;
	unsigned char buf[8192];
	(void)arg;
	while (!rm_.stop) {
		uint64_t r = rnd(&rs);
		if (pread(rm_.fd, buf, sizeof buf, (r >> 8) % (RPG * P)) < 0)
			DIE("racemap", "pread");
	}
	return NULL;
}

static void
t_racemap(double secs)
{
	const char *sub = "racemap", *nm = "racemap.dat";
	pthread_t th[64];
	unsigned i, ns = nthreads > 2 ? nthreads - 2 : 1;
	struct model m;
	unsigned char *buf;
	size_t full = RPG * P;

	wd_arm((unsigned)secs + 120, "racemap");
	memset(&rm_, 0, sizeof rm_);
	rm_.fd = open_new(sub, nm);
	if (ftruncate(rm_.fd, full) == -1)
		DIE(sub, "ftruncate");
	rm_.mp = mmap(NULL, full, PROT_READ | PROT_WRITE, MAP_SHARED, rm_.fd, 0);
	if (rm_.mp == MAP_FAILED)
		DIE(sub, "mmap");
	if (ns > 60)
		ns = 60;
	for (i = 0; i < ns; i++)
		if (pthread_create(&th[i], NULL, rm_store, (void *)(size_t)i))
			failf(sub, "pthread_create");
	if (pthread_create(&th[ns], NULL, rm_trunc, NULL) ||
	    pthread_create(&th[ns + 1], NULL, rm_read, NULL))
		failf(sub, "pthread_create");
	nap((long)(secs * 1e6));
	rm_.stop = 1;
	for (i = 0; i < ns + 2; i++)
		pthread_join(th[i], NULL);
	if (verbose)
		printf("INFO racemap: %llu stores, %llu SIGBUS, %llu truncates\n",
		    (unsigned long long)rm_.stores, (unsigned long long)rm_.bus,
		    (unsigned long long)rm_.truncs);
	if (ftruncate(rm_.fd, 0) == -1 || ftruncate(rm_.fd, full) == -1)
		DIE(sub, "final ftruncate");
	memset(&m, 0, sizeof m);
	snprintf(m.name, sizeof m.name, "%s", nm);
	m.size = full;
	chk_pread(sub, nm, rm_.fd, &m);
	chk_mapped(sub, nm, "map", rm_.mp, full, &m);
	chk_newmap(sub, nm, rm_.fd, &m);
	buf = NULL;
	(void)buf;
	munmap((void *)rm_.mp, full);
	close(rm_.fd);
	rm(nm);
	alarm(0);
	OPS(rm_.stores + rm_.bus + rm_.truncs);
	printf("OK truncmap racemap %llu\n",
	    (unsigned long long)(rm_.stores + rm_.bus + rm_.truncs));
	fflush(stdout);
}

static void
usage(void)
{
	fprintf(stderr, "usage: truncmap [-Rvk] [-t secs] [-j threads] [-s seed] "
	    "[-M modeldir] [-T sigbus|shrinkgrow|pasteof|racemap]... DIR\n");
	exit(2);
}

int
main(int argc, char **argv)
{
	unsigned secs = 60;
	int ch, verify = 0, i;
	const char *sel[8];
	int nsel = 0;
	static const char *all[] = { "sigbus", "shrinkgrow", "pasteof", "racemap" };
	double per;
	int ntimed = 0;

	while ((ch = getopt(argc, argv, "t:j:s:M:T:RKv")) != -1) {
		switch (ch) {
		case 't': secs = strtoul(optarg, NULL, 0); break;
		case 'j': nthreads = strtoul(optarg, NULL, 0); break;
		case 's': seed = strtoull(optarg, NULL, 0); break;
		case 'M': modeldir = optarg; break;
		case 'T':
			if (nsel == 8)
				usage();
			sel[nsel++] = optarg;
			break;
		case 'R': verify = 1; break;
		case 'K': keep = 1; break;
		case 'v': verbose = 1; break;
		default: usage();
		}
	}
	if (argc - optind != 1)
		usage();
	dirp = argv[optind];
	P = (size_t)sysconf(_SC_PAGESIZE);
	install_handlers();
	if (verify) {
		t_verify();
		return 0;
	}
	if (nsel == 0)
		for (i = 0; i < 4; i++)
			sel[nsel++] = all[i];
	for (i = 0; i < nsel; i++)
		if (strcmp(sel[i], "shrinkgrow") == 0 ||
		    strcmp(sel[i], "racemap") == 0)
			ntimed++;
	per = ntimed ? (double)secs / ntimed : 0;
	if (per < 1)
		per = 1;
	for (i = 0; i < nsel; i++) {
		if (strcmp(sel[i], "sigbus") == 0)
			t_sigbus();
		else if (strcmp(sel[i], "shrinkgrow") == 0)
			t_shrinkgrow(per < 2 ? 2 : per);
		else if (strcmp(sel[i], "pasteof") == 0)
			t_pasteof();
		else if (strcmp(sel[i], "racemap") == 0)
			t_racemap(per);
		else
			usage();
	}
	return 0;
}
