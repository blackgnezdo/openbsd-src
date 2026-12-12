/*
 * fsynclat: fsync cutoff / bounded latency while writers run, plus
 * crash durability checking across a hard power-off.
 *
 *   fsynclat [-t secs] [-j writers] [-s seed] [-S slots/writer] [-L secs]
 *            [-J journal] [-i ms] [-v] [-T run] DIR            run phase
 *   fsynclat -R [-J journal] [-v] DIR                          verify phase
 *
 * File DIR/fsynclat.dat = W regions of SLOTS 4096-byte records.  A write
 * covers 1..16 consecutive records of one writer's region (sequential or at
 * a random place).  Record = {magic, epoch, version, seq, offset, writer,
 * slot, crc, pattern...}; version counts the writes of that slot.
 * done[slot] (atomic) = highest version whose pwrite has returned.
 * Checkpoint: snapshot done[] -> fsync(fd) (timed) -> write the snapshot to
 * a temp journal, fsync, rename over the journal, fsync its directory ->
 * print "FSYNCLAT CHECKPOINT n time".  Verify: every slot on disk must hold
 * a crc-valid record of the journal's epoch with version >= the snapshot's
 * (newer is fine; older/missing is a FAIL; bad crc is reported as TORN).
 * -t 0 runs until killed.
 */
#include <sys/types.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const char *prog = "fsynclat";
#define RB 4096
#define MAXRUN 16
#define MAGIC 0x46535943524543ULL
#define JMAGIC 0x465359434a4e4cULL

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
wd_arm_msg(unsigned sec, const char *msg)
{
	snprintf(wd_msg, sizeof wd_msg, "%s\n", msg);
	signal(SIGALRM, wd_handler);
	alarm(sec);
}
static void
wd_arm(unsigned sec, const char *what)
{
	char m[200];
	snprintf(m, sizeof m, "HANG? %s did not return in %u s", what, sec);
	wd_arm_msg(sec, m);
}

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

static uint32_t crctab[256];
static void
crcinit(void)
{
	uint32_t i, j, c;
	for (i = 0; i < 256; i++) {
		c = i;
		for (j = 0; j < 8; j++)
			c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1;
		crctab[i] = c;
	}
}
static uint32_t
crc32(uint32_t c, const void *buf, size_t n)
{
	const unsigned char *p = buf;
	c = ~c;
	while (n--)
		c = crctab[(c ^ *p++) & 0xff] ^ (c >> 8);
	return ~c;
}

/* 4096-byte record, as 512 words */
struct rechdr {
	uint64_t magic, epoch, version, seq, offset;
	uint32_t writer, slot, crc, pad;
};

static void
mkrec(void *buf, uint64_t epoch, uint32_t w, uint32_t slot, uint64_t version,
    uint64_t seq, uint64_t off)
{
	struct rechdr h;
	uint64_t *p = buf, x = epoch * 31 + w * 1000003ULL + slot * 7919ULL +
	    version;
	size_t i;

	for (i = sizeof h / 8; i < RB / 8; i++) {
		x = x * 6364136223846793005ULL + 1442695040888963407ULL;
		p[i] = x;
	}
	memset(&h, 0, sizeof h);
	h.magic = MAGIC; h.epoch = epoch; h.version = version; h.seq = seq;
	h.offset = off; h.writer = w; h.slot = slot;
	memcpy(buf, &h, sizeof h);
	h.crc = crc32(0, buf, RB);	/* crc field was 0 while hashing */
	memcpy(buf, &h, sizeof h);
}

/* returns 0 ok, 1 not a record (zeros), 2 torn/corrupt */
static int
chkrec(const void *buf, struct rechdr *h)
{
	unsigned char tmp[RB];
	uint32_t crc;
	size_t i;
	const unsigned char *b = buf;

	for (i = 0; i < RB && b[i] == 0; i++)
		;
	if (i == RB)
		return 1;
	memcpy(h, buf, sizeof *h);
	if (h->magic != MAGIC)
		return 2;
	memcpy(tmp, buf, RB);
	crc = h->crc;
	memset(tmp + offsetof(struct rechdr, crc), 0, 4);
	if (crc32(0, tmp, RB) != crc)
		return 2;
	return 0;
}

/* globals */
static int fd, verbose;
static unsigned W = 4, SLOTS = 4096, lat_limit = 20, interval_ms = 200;
static uint64_t seed = 1;
static uint32_t *done;			/* [W*SLOTS] highest completed version */
static uint64_t *wseq;			/* progress per writer */
static volatile int stop;
static uint64_t nwrites;

static void *
writer(void *arg)
{
	uint32_t w = (uint32_t)(size_t)arg, *ver, cur = 0;
	uint64_t rs = seed * 1000 + w, seq = 0;
	unsigned char *buf = malloc(RB * MAXRUN);
	ver = calloc(SLOTS, sizeof(*ver));
	if (buf == NULL || ver == NULL)
		failf("run", "malloc");
	while (!stop) {
		uint64_t r = rnd(&rs);
		uint32_t n = 1 + (r >> 8) % MAXRUN, i;
		if (r & 1)
			cur = (r >> 16) % SLOTS;	/* random jump */
		if (cur + n > SLOTS)
			cur = 0;
		for (i = 0; i < n; i++) {
			uint64_t off = ((uint64_t)w * SLOTS + cur + i) * RB;
			mkrec(buf + i * RB, seed, w, cur + i, ++ver[cur + i],
			    ++seq, off);
		}
		if (pwrite(fd, buf, (size_t)n * RB,
		    ((off_t)w * SLOTS + cur) * RB) != (ssize_t)n * RB)
			DIE("run", "pwrite");
		for (i = 0; i < n; i++)
			__atomic_store_n(&done[(size_t)w * SLOTS + cur + i],
			    ver[cur + i], __ATOMIC_RELEASE);
		cur += n;
		__atomic_store_n(&wseq[w], seq, __ATOMIC_RELAXED);
		__atomic_add_fetch(&nwrites, 1, __ATOMIC_RELAXED);
	}
	return NULL;
}

static void
fsync_dir_of(const char *path)
{
	char d[1024], *sl;
	int dfd;
	snprintf(d, sizeof d, "%s", path);
	sl = strrchr(d, '/');
	if (sl == NULL)
		strcpy(d, ".");
	else if (sl == d)
		d[1] = 0;
	else
		*sl = 0;
	dfd = open(d, O_RDONLY);
	if (dfd == -1)
		DIE("run", "open journal dir");
	if (fsync(dfd) == -1 && errno != EINVAL)
		DIE("run", "fsync journal dir");
	close(dfd);
}

struct jhdr {
	uint64_t magic, epoch, n, wall, W, SLOTS;
};

static void
write_journal(const char *jpath, uint64_t n, const uint32_t *snap)
{
	char tmp[1100];
	struct jhdr h;
	uint32_t crc;
	size_t len = (size_t)W * SLOTS * 4;
	int jfd;
	ssize_t r;

	snprintf(tmp, sizeof tmp, "%s.tmp", jpath);
	jfd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (jfd == -1)
		DIE("run", "open journal tmp");
	h.magic = JMAGIC; h.epoch = seed; h.n = n; h.wall = time(NULL);
	h.W = W; h.SLOTS = SLOTS;
	crc = crc32(crc32(0, &h, sizeof h), snap, len);
	r = write(jfd, &h, sizeof h);
	if (r != (ssize_t)sizeof h)
		DIE("run", "write journal hdr");
	r = write(jfd, snap, len);
	if (r != (ssize_t)len)
		DIE("run", "write journal");
	r = write(jfd, &crc, 4);
	if (r != 4)
		DIE("run", "write journal crc");
	if (fsync(jfd) == -1)
		DIE("run", "fsync journal");
	close(jfd);
	if (rename(tmp, jpath) == -1)
		DIE("run", "rename journal");
	fsync_dir_of(jpath);
}

static int
run_phase(const char *dir, const char *jpath, unsigned secs)
{
	char path[1100], m[200];
	pthread_t th[64];
	uint32_t *snap;
	uint64_t ncp = 0, last_seq[64], lastprog[64];
	double t0 = now(), end = t0 + secs, lat, maxlat = 0, tchk;
	unsigned i;
	int dfd;

	if (W < 1 || W > 60 || SLOTS < MAXRUN || SLOTS % MAXRUN)
		failf("setup", "bad -j / -S (slots must be multiple of 16)");
	crcinit();
	snprintf(path, sizeof path, "%s/fsynclat.dat", dir);
	unlink(jpath);
	snprintf(m, sizeof m, "%s.tmp", jpath);
	unlink(m);
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd == -1)
		DIE("run", "open data");
	if (ftruncate(fd, (off_t)W * SLOTS * RB) == -1)
		DIE("run", "ftruncate");
	if (fsync(fd) == -1)
		DIE("run", "fsync");
	dfd = open(dir, O_RDONLY);
	if (dfd == -1)
		DIE("run", "open dir");
	if (fsync(dfd) == -1 && errno != EINVAL)
		DIE("run", "fsync dir");
	close(dfd);
	done = calloc((size_t)W * SLOTS, 4);
	snap = calloc((size_t)W * SLOTS, 4);
	wseq = calloc(W, 8);
	if (done == NULL || snap == NULL || wseq == NULL)
		failf("run", "malloc");
	for (i = 0; i < W; i++) {
		last_seq[i] = 0;
		lastprog[i] = (uint64_t)t0;
		if (pthread_create(&th[i], NULL, writer, (void *)(size_t)i))
			failf("run", "pthread_create");
	}
	tchk = t0;
	for (;;) {
		size_t k;
		double a, b;
		if (secs && now() >= end)
			break;
		/* writer liveness */
		for (i = 0; i < W; i++) {
			uint64_t s = __atomic_load_n(&wseq[i], __ATOMIC_RELAXED);
			if (s != last_seq[i]) {
				last_seq[i] = s;
				lastprog[i] = (uint64_t)now();
			} else if (now() - lastprog[i] > 3.0 * lat_limit + 60)
				failf("run", "HANG? writer %u pwrite did not "
				    "return in %.0f s", i, now() - lastprog[i]);
		}
		for (k = 0; k < (size_t)W * SLOTS; k++)
			snap[k] = __atomic_load_n(&done[k], __ATOMIC_ACQUIRE);
		snprintf(m, sizeof m, "FAIL fsynclat run: fsync took more than "
		    "%u s with writers running (still blocked)", lat_limit);
		wd_arm_msg(lat_limit + 5, m);
		a = now();
		if (fsync(fd) == -1)
			DIE("run", "fsync");
		b = now();
		lat = b - a;
		alarm(0);
		if (lat > maxlat)
			maxlat = lat;
		if (lat > lat_limit)
			failf("run", "fsync took %.1f s with writers running",
			    lat);
		wd_arm(120, "journal write");
		write_journal(jpath, ++ncp, snap);
		alarm(0);
		printf("FSYNCLAT CHECKPOINT %llu %lld lat=%.3f\n",
		    (unsigned long long)ncp, (long long)time(NULL), lat);
		fflush(stdout);
		(void)tchk;
		nap(interval_ms * 1000L);
	}
	stop = 1;
	wd_arm(3 * lat_limit + 60, "writers joining");
	for (i = 0; i < W; i++)
		pthread_join(th[i], NULL);
	alarm(0);
	if (verbose)
		printf("INFO max fsync latency %.3f s\n", maxlat);
	printf("OK fsynclat run %llu\n", (unsigned long long)nwrites);
	fflush(stdout);
	return 0;
}

static int
readj(const char *p, struct jhdr *h, uint32_t **tab)
{
	int jfd = open(p, O_RDONLY);
	struct stat st;
	size_t len;
	unsigned char *b;
	uint32_t crc;
	size_t got = 0;

	if (jfd == -1)
		return -1;
	if (fstat(jfd, &st) == -1 || st.st_size < (off_t)(sizeof *h + 4)) {
		close(jfd);
		return -1;
	}
	b = malloc(st.st_size);
	if (b == NULL)
		failf("verify", "malloc");
	while (got < (size_t)st.st_size) {
		ssize_t r = read(jfd, b + got, st.st_size - got);
		if (r <= 0)
			break;
		got += r;
	}
	close(jfd);
	if (got != (size_t)st.st_size)
		return -1;
	memcpy(h, b, sizeof *h);
	len = st.st_size - sizeof *h - 4;
	memcpy(&crc, b + st.st_size - 4, 4);
	if (h->magic != JMAGIC || len != (size_t)h->W * h->SLOTS * 4 ||
	    crc32(crc32(0, b, sizeof *h), b + sizeof *h, len) != crc)
		return -1;
	*tab = malloc(len);
	if (*tab == NULL)
		failf("verify", "malloc");
	memcpy(*tab, b + sizeof *h, len);
	free(b);
	return 0;
}

static int
verify_phase(const char *dir, const char *jpath)
{
	char path[1100], tmp[1100];
	struct jhdr h;
	uint32_t *tab = NULL;
	unsigned char *buf;
	uint64_t newer = 0, equal = 0, older = 0, torn = 0, untouched = 0;
	uint32_t w, s;
	int dfd;

	crcinit();
	wd_arm(300, "verify");
	snprintf(tmp, sizeof tmp, "%s.tmp", jpath);
	if (readj(jpath, &h, &tab) == -1 && readj(tmp, &h, &tab) == -1)
		failf("verify", "no valid journal at %s (or .tmp)", jpath);
	snprintf(path, sizeof path, "%s/fsynclat.dat", dir);
	dfd = open(path, O_RDONLY);
	if (dfd == -1)
		DIE("verify", path);
	buf = malloc(RB);
	if (buf == NULL)
		failf("verify", "malloc");
	for (w = 0; w < h.W; w++)
		for (s = 0; s < h.SLOTS; s++) {
			uint64_t off = ((uint64_t)w * h.SLOTS + s) * RB;
			uint32_t need = tab[(size_t)w * h.SLOTS + s];
			struct rechdr r;
			ssize_t n = pread(dfd, buf, RB, off);
			int rc;
			if (n == -1)
				DIE("verify", "pread");
			if (n < RB)
				memset(buf + (n > 0 ? n : 0), 0, RB - (n > 0 ? n : 0));
			rc = chkrec(buf, &r);
			if (rc == 1) {
				if (need)
					failf("verify", "%s offset %llu (writer %u "
					    "slot %u) OLDER: block is zero, "
					    "journal needs version >= %u", path,
					    (unsigned long long)off, w, s, need);
				untouched++;
				continue;
			}
			if (rc == 2) {
				torn++;
				failf("verify", "%s offset %llu (writer %u slot "
				    "%u) TORN: bad magic/crc (journal needs "
				    "version >= %u)", path,
				    (unsigned long long)off, w, s, need);
			}
			if (r.epoch != h.epoch || r.writer != w || r.slot != s ||
			    r.offset != off)
				failf("verify", "%s offset %llu: record belongs "
				    "elsewhere (epoch %llu writer %u slot %u "
				    "off %llu)", path, (unsigned long long)off,
				    (unsigned long long)r.epoch, r.writer,
				    r.slot, (unsigned long long)r.offset);
			if (r.version < need) {
				older++;
				failf("verify", "%s offset %llu (writer %u slot "
				    "%u) OLDER: on disk version %llu, journal "
				    "needs >= %u", path, (unsigned long long)off,
				    w, s, (unsigned long long)r.version, need);
			} else if (r.version == need)
				equal++;
			else
				newer++;
		}
	alarm(0);
	printf("OK fsynclat verify checkpoint=%llu newer=%llu equal=%llu "
	    "older=%llu torn=%llu untouched=%llu\n", (unsigned long long)h.n,
	    (unsigned long long)newer, (unsigned long long)equal,
	    (unsigned long long)older, (unsigned long long)torn,
	    (unsigned long long)untouched);
	fflush(stdout);
	return 0;
}

static void
usage(void)
{
	fprintf(stderr, "usage: fsynclat [-Rv] [-t secs] [-j writers] [-s seed] "
	    "[-S slots] [-L secs] [-J journal] [-i ms] [-T run|verify] DIR\n");
	exit(2);
}

int
main(int argc, char **argv)
{
	unsigned secs = 60;
	const char *jpath = "/var/tmp/fsynclat.journal", *sub = NULL;
	int ch, verify = 0;

	while ((ch = getopt(argc, argv, "t:j:s:S:L:J:i:T:Rv")) != -1) {
		switch (ch) {
		case 't': secs = strtoul(optarg, NULL, 0); break;
		case 'j': W = strtoul(optarg, NULL, 0); break;
		case 's': seed = strtoull(optarg, NULL, 0); break;
		case 'S': SLOTS = strtoul(optarg, NULL, 0); break;
		case 'L': lat_limit = strtoul(optarg, NULL, 0); break;
		case 'J': jpath = optarg; break;
		case 'i': interval_ms = strtoul(optarg, NULL, 0); break;
		case 'T': sub = optarg; break;
		case 'R': verify = 1; break;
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
	return verify ? verify_phase(argv[optind], jpath) :
	    run_phase(argv[optind], jpath, secs);
}
