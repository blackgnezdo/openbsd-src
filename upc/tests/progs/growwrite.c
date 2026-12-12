/*
 * growwrite: writes that grow files must leave exact size and content.
 *
 * usage: growwrite [-t secs] [-j procs] [-s seed] [-v] [-T test] [-K] [-R]
 *                  [-M modeldir] DIR
 * subtests: append holes selfsrc partialsrc
 * -K keep files in DIR (DIR/growwrite.<test>.dat) and model files in the model
 *    dir (-M, default /tmp; must NOT be on the fs under test)
 * -R re-verify only: check DIR files against model files left by a -K run
 * build: cc -O2 -Wall -Werror -pthread -o growwrite growwrite.c
 */
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const char *prog = "growwrite";
static const char *cur_test = "";
static int verbose, keep;
static const char *dir, *mdir = "/tmp";
static char fpath[1024];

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
	int n = snprintf(b, sizeof b, "FAIL %s %s: deadlock? (watchdog "
	    "SIGALRM)\n", prog, cur_test);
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

/* nonzero random bytes, so zero (hole) bytes are distinguishable */
static void
fillrnd(struct rng *r, uint8_t *b, size_t n)
{
	size_t i;
	for (i = 0; i < n; i++)
		b[i] = rnd(r) % 255 + 1;
}

static uint32_t crctab[256];
static void
crcinit(void)
{
	uint32_t i, j, c;
	for (i = 0; i < 256; i++) {
		c = i;
		for (j = 0; j < 8; j++)
			c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
		crctab[i] = c;
	}
}
static uint32_t
crc32(const uint8_t *p, size_t n)
{
	uint32_t c = ~0u;
	while (n--)
		c = crctab[(c ^ *p++) & 0xff] ^ (c >> 8);
	return ~c;
}

static void
sysfail(const char *what)
{
	failf("%s %s: %s", what, fpath, strerror(errno));
}

static void
dpath(const char *t)
{
	snprintf(fpath, sizeof fpath, "%s/growwrite.%s.dat", dir, t);
}

static int
xopen(int flags)
{
	int fd = open(fpath, flags, 0644);
	if (fd < 0)
		sysfail("open");
	return fd;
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

/* read exactly [0,n) (n bytes), fail on short/err */
static uint8_t *
slurp(int fd, size_t n)
{
	uint8_t *b = malloc(n + 1);
	size_t got = 0;
	ssize_t r;

	if (b == NULL)
		failf("malloc %zu", n);
	while (got < n) {
		r = pread(fd, b + got, n - got, got);
		if (r < 0)
			sysfail("pread");
		if (r == 0)
			failf("%s: unexpected EOF at %zu of %zu", fpath, got, n);
		got += r;
	}
	return b;
}

static void
cmpbuf(const char *what, const uint8_t *obs, const uint8_t *exp, size_t n,
    off_t base)
{
	size_t i;
	if (n == 0 || memcmp(obs, exp, n) == 0)
		return;
	for (i = 0; obs[i] == exp[i]; i++)
		;
	failf("%s: %s: file %s off %lld len %zu: first mismatch at file off "
	    "%lld expected 0x%02x observed 0x%02x", what, "content", fpath,
	    (long long)base, n, (long long)(base + i), exp[i], obs[i]);
}

/* size + content check by pread, and by fresh mmap */
static void
verify_fd(int fd, const uint8_t *exp, size_t esz, const char *what)
{
	struct stat sb;
	uint8_t *b, *m;
	char extra;

	if (fstat(fd, &sb) < 0)
		sysfail("fstat");
	if ((uint64_t)sb.st_size != esz)
		failf("%s: file %s: size %lld expected %zu", what, fpath,
		    (long long)sb.st_size, esz);
	b = slurp(fd, esz);
	cmpbuf(what, b, exp, esz, 0);
	free(b);
	if (pread(fd, &extra, 1, esz) != 0)
		failf("%s: file %s: readable byte at EOF %zu", what, fpath, esz);
	if (esz) {
		m = mmap(NULL, esz, PROT_READ, MAP_SHARED, fd, 0);
		if (m == MAP_FAILED)
			sysfail("mmap");
		cmpbuf(what, m, exp, esz, 0);
		munmap(m, esz);
	}
}

static void
verify_path(const uint8_t *exp, size_t esz, const char *what)
{
	int fd = xopen(O_RDONLY);
	verify_fd(fd, exp, esz, what);
	close(fd);
}

/* ---- model files (in -M dir, never on the fs under test) ---- */
struct mhdr { char magic[8]; uint64_t size; uint64_t aux[16]; };

static void
save_model(const char *t, uint64_t size, const uint64_t *aux, int naux,
    const uint8_t *content)
{
	char p[1024];
	struct mhdr h;
	FILE *f;

	snprintf(p, sizeof p, "%s/growwrite.%s.model", mdir, t);
	memset(&h, 0, sizeof h);
	memcpy(h.magic, "GWMODEL1", 8);
	h.size = size;
	if (naux > 0)
		memcpy(h.aux, aux, naux * sizeof *aux);
	f = fopen(p, "wb");
	if (f == NULL || fwrite(&h, sizeof h, 1, f) != 1 ||
	    (content && size && fwrite(content, size, 1, f) != 1) ||
	    fclose(f) != 0)
		failf("cannot write model %s: %s", p, strerror(errno));
}

static uint8_t *
load_model(const char *t, struct mhdr *h, int withcontent)
{
	char p[1024];
	FILE *f;
	uint8_t *c = NULL;

	snprintf(p, sizeof p, "%s/growwrite.%s.model", mdir, t);
	f = fopen(p, "rb");
	if (f == NULL || fread(h, sizeof *h, 1, f) != 1 ||
	    memcmp(h->magic, "GWMODEL1", 8) != 0)
		failf("cannot read model %s: %s", p, strerror(errno));
	if (withcontent) {
		c = malloc(h->size + 1);
		if (c == NULL || (h->size && fread(c, h->size, 1, f) != 1))
			failf("short model %s", p);
	}
	fclose(f);
	return c;
}

static void
finish(const char *t)
{
	char p[1024];
	if (keep)
		return;
	dpath(t);
	unlink(fpath);
	snprintf(p, sizeof p, "%s/growwrite.%s.model", mdir, t);
	unlink(p);
}

/* ================= append ================= */
#define REC_MAGIC 0x41505044u
#define NPROC_MAX 32
struct rechdr { uint32_t magic, proc, seq, len, crc; };
#define HDR sizeof(struct rechdr)

struct appsh {
	uint64_t count[NPROC_MAX];
	uint64_t bytes;
};
static struct appsh *ash;

static void
genpay(uint8_t *p, size_t n, unsigned proc, unsigned seq)
{
	size_t i;
	uint64_t w = 0;
	for (i = 0; i < n; i++) {
		if ((i & 7) == 0)
			w = mix64(((uint64_t)proc << 40) ^ ((uint64_t)seq << 8) ^
			    (i >> 3));
		p[i] = w >> ((i & 7) * 8);
	}
}

static const unsigned asizes[] = { 20, 21, 511, 512, 513, 2047, 2048, 2049,
    4095, 4096, 4097, 8191, 8192, 16384, 16385, 65535, 65536, 65537 };

#define APPCAP (192ULL << 20)

static void
append_child(int p, uint64_t seed, uint64_t deadline)
{
	struct rng r = { seed * 7919 + p + 1 };
	uint8_t *buf = malloc(70000 + HDR);
	int fd = xopen(O_WRONLY | O_APPEND);
	uint32_t seq = 0;

	while (now_ms() < deadline && ash->bytes < APPCAP) {
		struct rechdr h;
		size_t L, pl;
		ssize_t w;
		uint64_t k = rnd(&r) % 4;

		if (k == 0)
			L = HDR + rnd(&r) % 70000;
		else if (k == 1)
			L = 20 + rnd(&r) % 20000;
		else
			L = asizes[rnd(&r) % (sizeof asizes / sizeof *asizes)];
		pl = L - HDR;
		genpay(buf + HDR, pl, p, seq);
		h.magic = REC_MAGIC; h.proc = p; h.seq = seq; h.len = L;
		h.crc = crc32(buf + HDR, pl);
		memcpy(buf, &h, HDR);
		w = write(fd, buf, L);
		if (w < 0)
			failf("write %s proc %d seq %u len %zu: %s", fpath, p,
			    seq, L, strerror(errno));
		if ((size_t)w != L)
			failf("short write %s proc %d seq %u: %zd of %zu",
			    fpath, p, seq, w, L);
		seq++;
		__atomic_add_fetch(&ash->count[p], 1, __ATOMIC_SEQ_CST);
		__atomic_add_fetch(&ash->bytes, L, __ATOMIC_SEQ_CST);
	}
	if (fsync(fd) < 0)
		sysfail("fsync");
	close(fd);
}

/* parse the file; counts[] == NULL means don't compare counts */
static uint64_t
append_verify(int nproc, const uint64_t *counts, uint64_t expsize)
{
	int fd = xopen(O_RDONLY);
	struct stat sb;
	uint8_t *b;
	size_t pos = 0, sz;
	uint64_t next[NPROC_MAX] = { 0 }, total = 0;
	int i;

	if (fstat(fd, &sb) < 0)
		sysfail("fstat");
	sz = sb.st_size;
	if ((uint64_t)sb.st_size != expsize)
		failf("size %lld != sum of record lengths %llu", (long long)
		    sb.st_size, (unsigned long long)expsize);
	b = slurp(fd, sz);
	while (pos < sz) {
		struct rechdr h;
		uint8_t *exp;
		if (sz - pos < HDR)
			failf("%s: trailing %zu bytes at off %zu (gap/overlap)",
			    fpath, sz - pos, pos);
		memcpy(&h, b + pos, HDR);
		if (h.magic != REC_MAGIC || h.proc >= (unsigned)nproc ||
		    h.len < HDR || h.len > sz - pos)
			failf("%s: bad record header at off %zu: magic 0x%x "
			    "proc %u seq %u len %u (file size %zu): gap or "
			    "overlap", fpath, pos, h.magic, h.proc, h.seq,
			    h.len, sz);
		if (h.seq != next[h.proc])
			failf("%s: off %zu proc %u: seq %u, expected %llu "
			    "(duplicate/missing/out of order)", fpath, pos,
			    h.proc, h.seq, (unsigned long long)next[h.proc]);
		next[h.proc]++;
		if (crc32(b + pos + HDR, h.len - HDR) != h.crc)
			failf("%s: off %zu proc %u seq %u len %u: payload crc "
			    "mismatch", fpath, pos, h.proc, h.seq, h.len);
		exp = malloc(h.len);
		genpay(exp, h.len - HDR, h.proc, h.seq);
		cmpbuf("append payload", b + pos + HDR, exp, h.len - HDR,
		    pos + HDR);
		free(exp);
		pos += h.len;
		total += h.len;
	}
	for (i = 0; counts && i < nproc; i++)
		if (next[i] != counts[i])
			failf("proc %d: %llu records in file, %llu written", i,
			    (unsigned long long)next[i],
			    (unsigned long long)counts[i]);
	free(b);
	close(fd);
	return total;
}

static uint64_t
test_append(int nproc, uint64_t seed, uint64_t ms)
{
	int i, st;
	uint64_t sum = 0, cnt[NPROC_MAX], recs = 0;
	pid_t pid[NPROC_MAX];
	uint64_t deadline = now_ms() + ms;
	int fd;

	if (nproc > NPROC_MAX)
		nproc = NPROC_MAX;
	dpath("append");
	fd = xopen(O_RDWR | O_CREAT | O_TRUNC);
	close(fd);
	ash = mmap(NULL, sizeof *ash, PROT_READ | PROT_WRITE,
	    MAP_SHARED | MAP_ANON, -1, 0);
	if (ash == MAP_FAILED)
		sysfail("mmap");
	memset(ash, 0, sizeof *ash);
	fflush(NULL);
	for (i = 0; i < nproc; i++) {
		pid[i] = fork();
		if (pid[i] < 0)
			failf("fork: %s", strerror(errno));
		if (pid[i] == 0) {
			append_child(i, seed, deadline);
			_exit(0);
		}
	}
	for (i = 0; i < nproc; i++) {
		if (waitpid(pid[i], &st, 0) < 0)
			failf("waitpid: %s", strerror(errno));
		if (!WIFEXITED(st) || WEXITSTATUS(st))
			_exit(1);
	}
	for (i = 0; i < nproc; i++) {
		cnt[i] = ash->count[i];
		recs += cnt[i];
	}
	sum = ash->bytes;
	append_verify(nproc, cnt, sum);
	save_model("append", sum, cnt, nproc < 16 ? nproc : 16, NULL);
	/* re-verify through a fresh open after fsync */
	fd = xopen(O_RDONLY);
	if (fsync(fd) < 0 && errno != EBADF)
		sysfail("fsync");
	close(fd);
	append_verify(nproc, cnt, sum);
	if (verbose)
		fprintf(stderr, "append: %d procs %llu records %llu bytes\n",
		    nproc, (unsigned long long)recs, (unsigned long long)sum);
	return recs;
}

static void
reverify_append(void)
{
	struct mhdr h;
	int n;
	load_model("append", &h, 0);
	/* nproc recorded implicitly: trailing zero aux count entries */
	for (n = 16; n > 0 && h.aux[n - 1] == 0; n--)
		;
	dpath("append");
	append_verify(n ? n : 1, h.aux, h.size);
}

/* ================= holes ================= */
#define HMAX (32u << 20)
static const unsigned hsizes[] = { 1, 511, 512, 513, 2047, 2048, 2049, 4095,
    4096, 4097, 8191, 8192, 8193, 16383, 16384, 16385, 65535, 65536, 65537 };
static const unsigned oddm[] = { 3, 5, 7, 9, 127, 255, 509, 1021, 4093, 8189 };

static uint64_t
test_holes(uint64_t seed, uint64_t ms)
{
	struct rng r = { seed * 31 + 5 };
	uint8_t *model = calloc(1, HMAX), *wb = malloc(70000);
	size_t msize = 0;
	uint64_t deadline = now_ms() + ms, ops = 0, batch = 0;
	int fd;

	if (model == NULL || wb == NULL)
		failf("malloc");
	dpath("holes");
	fd = xopen(O_RDWR | O_CREAT | O_TRUNC);
	while (now_ms() < deadline) {
		int i, nw = 8 + rnd(&r) % 16;
		if (batch++ % 40 == 39) { /* start over */
			if (ftruncate(fd, 0) < 0)
				sysfail("ftruncate");
			memset(model, 0, msize);
			msize = 0;
		}
		for (i = 0; i < nw; i++) {
			uint64_t kind = rnd(&r) % 12, off;
			size_t len;

			if (kind == 0) { /* resize */
				size_t ns = rnd(&r) % (HMAX / 2);
				if (ftruncate(fd, ns) < 0)
					sysfail("ftruncate");
				if (ns < msize)
					memset(model + ns, 0, msize - ns);
				msize = ns;
				ops++;
				continue;
			}
			len = rnd(&r) % 4 == 0 ? 1 + rnd(&r) % 70000 :
			    hsizes[rnd(&r) % (sizeof hsizes / sizeof *hsizes)];
			switch (rnd(&r) % 5) {
			case 0: {
				unsigned m = oddm[rnd(&r) % (sizeof oddm /
				    sizeof *oddm)];
				off = (uint64_t)m * (rnd(&r) % (HMAX / m));
				break;
			}
			case 1:
				off = 65536 * (rnd(&r) % (HMAX / 65536));
				if (rnd(&r) & 1)
					len = 65536;
				break;
			case 2:
				off = rnd(&r) % HMAX;
				break;
			default: /* near/inside existing data, fills holes */
				off = rnd(&r) % (msize + 1);
				break;
			}
			if (off >= HMAX)
				off = HMAX - 1;
			if (len > HMAX - off)
				len = HMAX - off;
			fillrnd(&r, wb, len);
			xpwrite(fd, wb, len, off);
			memcpy(model + off, wb, len);
			if (off + len > msize)
				msize = off + len;
			ops++;
		}
		verify_fd(fd, model, msize, "holes batch");
		if (verbose)
			fprintf(stderr, "holes: batch %llu size %zu\n",
			    (unsigned long long)batch, msize);
	}
	if (fsync(fd) < 0)
		sysfail("fsync");
	verify_fd(fd, model, msize, "holes after fsync");
	close(fd);
	verify_path(model, msize, "holes after reopen");
	save_model("holes", msize, NULL, 0, model);
	return ops;
}

/* ================= generic content re-verify ================= */
static void
reverify_content(const char *t)
{
	struct mhdr h;
	uint8_t *c = load_model(t, &h, 1);
	dpath(t);
	verify_path(c, h.size, "re-verify");
	free(c);
}

/* ================= selfsrc ================= */
#define SBASE 300000
#define SCAP (1500000)

static uint64_t
test_selfsrc(uint64_t seed, uint64_t ms)
{
	struct rng r = { seed * 131 + 9 };
	uint64_t deadline = now_ms() + ms, ops = 0;
	size_t sz = SBASE;
	uint8_t *before, *after, *init = malloc(SBASE);
	int fd;

	dpath("selfsrc");
	fd = xopen(O_RDWR | O_CREAT | O_TRUNC);
	fillrnd(&r, init, SBASE);
	xpwrite(fd, init, SBASE, 0);
	free(init);
	while (now_ms() < deadline) {
		size_t len, a, b, newsz, i;
		uint8_t *map;
		ssize_t w;
		int overlap;

		if (sz > SCAP) {
			if (ftruncate(fd, SBASE) < 0)
				sysfail("ftruncate");
			sz = SBASE;
		}
		len = 1 + rnd(&r) % 70000;
		if (len > sz)
			len = sz;
		a = rnd(&r) % (sz - len + 1);
		switch (rnd(&r) % 4) {
		case 0: /* overlapping */
			b = a + rnd(&r) % (len + 1);
			if (rnd(&r) & 1 && a > len / 2)
				b = a - rnd(&r) % (len / 2 + 1);
			break;
		case 1: /* extend */
			b = sz - rnd(&r) % (len / 2 + 1);
			break;
		case 2: /* sparse extend */
			b = sz + rnd(&r) % 20000;
			break;
		default:
			b = rnd(&r) % (sz + 1);
			break;
		}
		overlap = b < a + len && a < b + len;
		newsz = b + len > sz ? b + len : sz;

		before = slurp(fd, sz);
		map = mmap(NULL, sz, PROT_READ, MAP_SHARED, fd, 0);
		if (map == MAP_FAILED)
			sysfail("mmap");
		alarm(30);
		w = pwrite(fd, map + a, len, b);
		alarm(0);
		if (w < 0 && errno == EFAULT)
			failf("EFAULT from write sourced from same-file mapping"
			    ": %s src off %zu len %zu dst off %zu size %zu",
			    fpath, a, len, b, sz);
		if (w < 0)
			failf("pwrite %s src %zu len %zu dst %zu: %s", fpath, a,
			    len, b, strerror(errno));
		if ((size_t)w != len)
			failf("short pwrite %s src %zu len %zu dst %zu: %zd",
			    fpath, a, len, b, w);
		munmap(map, sz);

		after = slurp(fd, newsz); /* slurp fails if size < newsz */
		{
			struct stat sb;
			if (fstat(fd, &sb) < 0)
				sysfail("fstat");
			if ((size_t)sb.st_size != newsz)
				failf("%s: size %lld expected %zu (src %zu len "
				    "%zu dst %zu oldsz %zu)", fpath,
				    (long long)sb.st_size, newsz, a, len, b, sz);
		}
		/* outside the destination: unchanged (or zero in new gap) */
		for (i = 0; i < newsz; i++) {
			uint8_t e;
			if (i >= b && i < b + len)
				continue;
			e = i < sz ? before[i] : 0;
			if (after[i] != e)
				failf("%s: byte outside dst [%zu,%zu) changed: "
				    "off %zu expected 0x%02x observed 0x%02x "
				    "(src %zu len %zu oldsz %zu)", fpath, b,
				    b + len, i, e, after[i], a, len, sz);
		}
		if (!overlap)
			cmpbuf("selfsrc dst", after + b, before + a, len, b);
		free(before);
		free(after);
		sz = newsz;
		ops++;
	}
	if (fsync(fd) < 0)
		sysfail("fsync");
	after = slurp(fd, sz);
	verify_fd(fd, after, sz, "selfsrc after fsync");
	close(fd);
	verify_path(after, sz, "selfsrc after reopen");
	save_model("selfsrc", sz, NULL, 0, after);
	return ops;
}

/* ================= partialsrc ================= */
static uint64_t
test_partialsrc(uint64_t seed, uint64_t ms)
{
	struct rng r = { seed * 977 + 3 };
	uint64_t deadline = now_ms() + ms, ops = 0;
	size_t pg = sysconf(_SC_PAGESIZE), msz = 0;
	static const size_t fresh[] = { 0, 5000, 4095, 4096, 8191, 65536 + 123,
	    32768 + 1, 16384 - 7 };
	uint8_t *model = malloc(1 << 20), *src = malloc(2 * pg);
	int fd, iter = 0;

	while (now_ms() < deadline || iter < 4) {
		size_t old, off, extra;
		uint8_t *buf, *obs;
		ssize_t w, rr;
		int k = iter++ % 3, nf = sizeof fresh / sizeof *fresh;

		if (k == 0) {
			old = 0;
			off = fresh[(iter / 3) % nf];
		} else if (k == 1) {
			old = 1 + rnd(&r) % 200000;
			off = rnd(&r) % (old + 1);
		} else { /* partly inside, grows */
			old = 1 + rnd(&r) % 200000;
			off = old > 3000 ? old - 1 - rnd(&r) % 3000 : old;
		}
		if (iter % 7 == 0)
			off = (rnd(&r) % 3) * 65536 + 123;
		if (off > old && old > 0)
			off = old;
		dpath("partialsrc");
		fd = xopen(O_RDWR | O_CREAT | O_TRUNC);
		memset(model, 0, 1 << 20);
		fillrnd(&r, model, old);
		if (old)
			xpwrite(fd, model, old, 0);
		buf = mmap(NULL, 3 * pg, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANON, -1, 0);
		if (buf == MAP_FAILED)
			sysfail("mmap anon");
		fillrnd(&r, buf, 2 * pg);
		memcpy(src, buf, 2 * pg);
		memset(buf + 2 * pg, 0xAA, pg);
		if (munmap(buf + 2 * pg, pg) < 0)
			sysfail("munmap");
		if (lseek(fd, off, SEEK_SET) < 0)
			sysfail("lseek");
		w = write(fd, buf, 3 * pg);
		if (w < 0 && errno != EFAULT)
			failf("write %s off %zu: unexpected %s", fpath, off,
			    strerror(errno));
		rr = w < 0 ? 0 : w;
		if (w == (ssize_t)(3 * pg) || (w > 0 && (size_t)w > 2 * pg))
			failf("write %s off %zu returned %zd, more than the "
			    "mapped %zu", fpath, off, w, 2 * pg);
		if (verbose || w != (ssize_t)(2 * pg))
			fprintf(stderr, "partialsrc: old %zu off %zu write "
			    "returned r=%zd (errno %d)\n", old, off, w,
			    w < 0 ? errno : 0);
		if (rr) {
			memcpy(model + off, src, rr);
			if (off + rr > old)
				msz = off + rr;
			else
				msz = old;
		} else
			msz = old;
		/* an unaligned old EOF with off beyond is excluded above */
		verify_fd(fd, model, msz, "partialsrc");
		/* extend: everything past the copied bytes must read zero */
		extra = 3 * 65536 + 17;
		if (ftruncate(fd, msz + extra) < 0)
			sysfail("ftruncate extend");
		memset(model + msz, 0, extra);
		if (msz + extra > (1 << 20))
			failf("internal model overflow");
		verify_fd(fd, model, msz + extra, "partialsrc after extend");
		if (fsync(fd) < 0)
			sysfail("fsync");
		close(fd);
		verify_path(model, msz + extra, "partialsrc after reopen");
		obs = NULL;
		munmap(buf, 2 * pg);
		msz += extra;
		ops++;
		(void)obs;
		if (now_ms() >= deadline && iter >= 4)
			break;
		if (!(now_ms() < deadline))
			continue;
		if (unlink(fpath) < 0)
			sysfail("unlink");
	}
	save_model("partialsrc", msz, NULL, 0, model);
	return ops;
}

int
main(int argc, char **argv)
{
	int c, secs = 60, nproc = 4, i, nrun = 0, reverify = 0;
	uint64_t seed = 1;
	const char *only = NULL;
	static const char *names[] = { "append", "holes", "selfsrc",
	    "partialsrc" };
	int sel[4];

	while ((c = getopt(argc, argv, "t:j:s:T:vKRM:")) != -1) {
		switch (c) {
		case 't': secs = atoi(optarg); break;
		case 'j': nproc = atoi(optarg); break;
		case 's': seed = strtoull(optarg, NULL, 0); break;
		case 'T': only = optarg; break;
		case 'v': verbose = 1; break;
		case 'K': keep = 1; break;
		case 'R': reverify = 1; break;
		case 'M': mdir = optarg; break;
		default: goto usage;
		}
	}
	if (optind + 1 != argc) {
usage:
		fprintf(stderr, "usage: %s [-t secs] [-j procs] [-s seed] [-v] "
		    "[-T test] [-K] [-R] [-M modeldir] DIR\n", prog);
		return 2;
	}
	dir = argv[optind];
	if (nproc < 1)
		nproc = 1;
	for (i = 0; i < 4; i++) {
		sel[i] = only == NULL || strcmp(only, names[i]) == 0;
		nrun += sel[i];
	}
	if (nrun == 0) {
		fprintf(stderr, "%s: unknown test %s\n", prog, only);
		return 2;
	}
	if (reverify)
		keep = 1;
	crcinit();
	signal(SIGALRM, onalrm);
	alarm(secs + 300);
	setvbuf(stdout, NULL, _IOLBF, 0);

	for (i = 0; i < 4; i++) {
		uint64_t ms = (uint64_t)secs * 1000 / nrun, ops = 0;
		if (!sel[i])
			continue;
		cur_test = names[i];
		if (reverify) {
			if (i == 0)
				reverify_append();
			else
				reverify_content(names[i]);
			printf("OK %s %s reverify\n", prog, names[i]);
			continue;
		}
		switch (i) {
		case 0: ops = test_append(nproc, seed, ms); break;
		case 1: ops = test_holes(seed, ms); break;
		case 2: ops = test_selfsrc(seed, ms); break;
		case 3: ops = test_partialsrc(seed, ms); break;
		}
		finish(names[i]);
		printf("OK %s %s %llu\n", prog, names[i], (unsigned long long)ops);
	}
	return 0;
}
