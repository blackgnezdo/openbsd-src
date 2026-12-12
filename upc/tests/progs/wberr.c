/*
 * wberr: writeback error reporting (v_wb_err).  The harness makes the
 * filesystem under test fail writes (FFS on vnd on a full mfs); this program
 * only dirties data and observes what fsync/msync report.
 *
 *   wberr -P [-n files] [-M modeldir] [-w secs] [-v] DIR   prepare
 *   wberr -E [-n files] [-M modeldir] [-w secs] [-v] DIR   expect errors
 *   wberr -F [-n files] [-M modeldir] [-w secs] [-v] DIR   after space freed
 *
 * Files DIR/wberr.0 .. wberr.(n-1) (n >= 6, default 6: one per pattern).
 * -E appends 64KB of new data to a file (new blocks, so the vnd write needs
 * new backing space and fails); regions are recorded in modeldir for -F.
 *
 * What is checked strictly (FAIL):
 *   - the first fsync/msync after dirtying fails with EIO or ENOSPC
 *   - an independent open (d) made before the write sees the error too
 *   - nothing returns any other error, nothing hangs
 *   - -F: fsync succeeds (at the latest on the 2nd call on an open: the 1st
 *     may legitimately report one unseen earlier error), all data intact
 * Reported but not failed (INFO): what the 2nd call on the same description
 * returns.  Failed pages stay dirty and are retried, so with the backing fs
 * still full the retry fails again and a 2nd fsync can legitimately return
 * the error again; 0 means the error was consumed and not re-raised.
 */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/stat.h>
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

static const char *prog = "wberr";
#define BASELEN (256 * 1024)
#define APPLEN (64 * 1024)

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
static unsigned wlimit = 120;
static void
wd_arm(const char *what)
{
	snprintf(wd_msg, sizeof wd_msg, "HANG? %s did not return in %u s\n",
	    what, wlimit);
	signal(SIGALRM, wd_handler);
	alarm(wlimit);
}

static int nfiles = 6, verbose, nfail;
static const char *dirp, *modeldir = "/tmp/wberr.model", *phase = "?";

static unsigned char
byt(int f, uint64_t off, int gen)
{
	uint64_t x = (off * 0x9e3779b97f4a7c15ULL) ^ ((uint64_t)f << 56) ^
	    ((uint64_t)gen << 48);
	x ^= x >> 29;
	x *= 0xbf58476d1ce4e5b9ULL;
	x ^= x >> 32;
	return (unsigned char)x;
}

static void
fillbuf(unsigned char *b, int f, uint64_t off, size_t n, int gen)
{
	size_t i;
	for (i = 0; i < n; i++)
		b[i] = byt(f, off + i, gen);
}

static void
fpath(char *p, size_t l, int f)
{
	snprintf(p, l, "%s/wberr.%d", dirp, f);
}

static int
errok(int e)
{
	return e == EIO || e == ENOSPC;
}

static void
line(const char *pat, const char *step, int rc, int e, const char *expect,
    const char *verdict)
{
	printf("WBERR %s %s rc=%d errno=%d(%s) expect=%s -> %s\n", pat, step, rc,
	    rc == -1 ? e : 0, rc == -1 ? strerror(e) : "-", expect, verdict);
	fflush(stdout);
	if (strcmp(verdict, "FAIL") == 0)
		nfail++;
}

/* the first call after dirtying must fail with EIO/ENOSPC */
static void
strict_err(const char *pat, const char *step, int rc, int e)
{
	line(pat, step, rc, e, "-1/EIO|ENOSPC",
	    rc == -1 && errok(e) ? "OK" : "FAIL");
}

/* a later call on an already-reported description: 0, or a re-failure */
static void
relaxed(const char *pat, const char *step, int rc, int e)
{
	const char *v = "FAIL";
	if (rc == 0)
		v = "OK";
	else if (rc == -1 && errok(e))
		v = "INFO";	/* dirty pages were retried and failed again */
	line(pat, step, rc, e, "0 (once per description; -1 if retry re-failed)", v);
}

static int
do_fsync(const char *what, int fd, int *e)
{
	int rc;
	wd_arm(what);
	rc = fsync(fd);
	*e = errno;
	alarm(0);
	return rc;
}

static int
do_msync(const char *what, void *a, size_t l, int *e)
{
	int rc;
	wd_arm(what);
	rc = msync(a, l, MS_SYNC);
	*e = errno;
	alarm(0);
	return rc;
}

static int
open_f(int f, int flags)
{
	char p[1100];
	int fd;
	fpath(p, sizeof p, f);
	fd = open(p, flags);
	if (fd == -1)
		DIE(phase, p);
	return fd;
}

static off_t
fsize(int fd)
{
	struct stat st;
	if (fstat(fd, &st) == -1)
		DIE(phase, "fstat");
	return st.st_size;
}

static FILE *
model_open(const char *mode)
{
	char p[1100];
	FILE *fp;
	mkdir(modeldir, 0755);
	snprintf(p, sizeof p, "%s/wberr.model", modeldir);
	fp = fopen(p, mode);
	if (fp == NULL)
		DIE(phase, p);
	return fp;
}

/* append 64KB of new data at EOF through the page cache */
static off_t
dirty_append(int fd, int f, FILE *model, int gen, const char *pat)
{
	unsigned char *b = malloc(APPLEN);
	off_t off = fsize(fd);
	ssize_t r;
	if (b == NULL)
		failf(phase, "malloc");
	fillbuf(b, f, off, APPLEN, gen);
	wd_arm("write");
	r = pwrite(fd, b, APPLEN, off);
	alarm(0);
	if (r != APPLEN) {
		line(pat, "write", (int)r, errno, "APPLEN (cached write)", "FAIL");
		failf(phase, "%s: write(2) itself failed: %s", pat,
		    strerror(errno));
	}
	fprintf(model, "APP %d %lld %d %d\n", f, (long long)off, APPLEN, gen);
	fflush(model);
	free(b);
	return off;
}

static void
pat_a(FILE *m)
{
	int e, rc, fd = open_f(0, O_RDWR);
	dirty_append(fd, 0, m, 1, "a");
	rc = do_fsync("fsync a/1", fd, &e);
	strict_err("a", "fsync#1", rc, e);
	rc = do_fsync("fsync a/2", fd, &e);
	relaxed("a", "fsync#2-same-fd", rc, e);
	close(fd);
}

static void
pat_b(FILE *m)
{
	int e, rc, fd = open_f(1, O_RDWR), fd2 = dup(fd);
	if (fd2 == -1)
		DIE(phase, "dup");
	dirty_append(fd, 1, m, 1, "b");
	rc = do_fsync("fsync b/1", fd, &e);
	strict_err("b", "fsync#1-fd", rc, e);
	rc = do_fsync("fsync b/2", fd2, &e);
	relaxed("b", "fsync#2-dup", rc, e);
	close(fd);
	close(fd2);
}

static void
pat_c(FILE *m)
{
	int e, rc, fd = open_f(2, O_RDWR), pp[2], st = 0;
	int res[2] = { 0, 0 };
	pid_t pid;

	dirty_append(fd, 2, m, 1, "c");
	if (pipe(pp) == -1)
		DIE(phase, "pipe");
	fflush(stdout);
	pid = fork();
	if (pid == -1)
		DIE(phase, "fork");
	if (pid == 0) {
		close(pp[0]);
		res[0] = do_fsync("child fsync c", fd, &e);
		res[1] = e;
		if (write(pp[1], res, sizeof res) != sizeof res)
			_exit(2);
		_exit(0);
	}
	close(pp[1]);
	wd_arm("wait for fsync child c");
	if (read(pp[0], res, sizeof res) != sizeof res)
		failf(phase, "c: child died without reporting");
	if (waitpid(pid, &st, 0) == -1)
		DIE(phase, "waitpid");
	alarm(0);
	close(pp[0]);
	strict_err("c", "child-fsync#1", res[0], res[1]);
	rc = do_fsync("fsync c/parent", fd, &e);
	relaxed("c", "parent-fsync#2", rc, e);
	close(fd);
}

static void
pat_d(FILE *m)
{
	int e, rc, fdA = open_f(3, O_RDWR), fdB = open_f(3, O_RDWR);
	dirty_append(fdA, 3, m, 1, "d");
	rc = do_fsync("fsync d/A1", fdA, &e);
	strict_err("d", "fsyncA#1", rc, e);
	/* fdB is a separate description opened before the failure: it has
	 * not seen the error, and the data is still not on disk */
	rc = do_fsync("fsync d/B1", fdB, &e);
	strict_err("d", "fsyncB#1-independent-open", rc, e);
	rc = do_fsync("fsync d/A2", fdA, &e);
	relaxed("d", "fsyncA#2", rc, e);
	rc = do_fsync("fsync d/B2", fdB, &e);
	relaxed("d", "fsyncB#2", rc, e);
	close(fdA);
	close(fdB);
}

static void
pat_e(FILE *m)
{
	int e, rc, fd = open_f(4, O_RDWR);
	off_t off = fsize(fd);
	unsigned char *mp;
	size_t i;

	if (ftruncate(fd, off + APPLEN) == -1)
		DIE(phase, "ftruncate");
	mp = mmap(NULL, APPLEN, PROT_READ | PROT_WRITE, MAP_SHARED, fd, off);
	if (mp == MAP_FAILED)
		DIE(phase, "mmap");
	for (i = 0; i < APPLEN; i++)
		mp[i] = byt(4, off + i, 1);
	fprintf(m, "APP 4 %lld %d 1\n", (long long)off, APPLEN);
	fflush(m);
	rc = do_msync("msync e/1", mp, APPLEN, &e);
	strict_err("e", "msync#1", rc, e);
	rc = do_msync("msync e/2", mp, APPLEN, &e);
	relaxed("e", "msync#2", rc, e);
	rc = do_fsync("fsync e/after-msync", fd, &e);
	relaxed("e", "fsync-after-msync", rc, e);
	munmap(mp, APPLEN);
	close(fd);
}

static void
pat_f(FILE *m)
{
	int e, rc, fdC = open_f(5, O_RDWR), fdD;
	dirty_append(fdC, 5, m, 1, "f");
	rc = do_fsync("fsync f/C1", fdC, &e);
	strict_err("f", "fsyncC#1", rc, e);
	fdD = open_f(5, O_RDWR);		/* opened after the error was reported */
	rc = do_fsync("fsync f/D1", fdD, &e);
	/*
	 * Not specified by the intro: whether a new open's cursor starts at
	 * the current v_wb_err (Linux: error already seen -> 0) or at 0.  The
	 * dirty pages are also retried and fail again with the fs full, so
	 * an error here is legitimate either way.
	 */
	line("f", "fsyncD#1-open-after-error", rc, e, "unspecified", "INFO");
	rc = do_fsync("fsync f/D2", fdD, &e);
	relaxed("f", "fsyncD#2", rc, e);
	close(fdC);
	close(fdD);
}

static int
phase_P(void)
{
	FILE *m = model_open("w");
	unsigned char *b = malloc(BASELEN);
	int f;

	if (b == NULL)
		failf("P", "malloc");
	for (f = 0; f < nfiles; f++) {
		char p[1100];
		int fd, e;
		fpath(p, sizeof p, f);
		fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644);
		if (fd == -1)
			DIE("P", p);
		fillbuf(b, f, 0, BASELEN, 0);
		wd_arm("write");
		if (write(fd, b, BASELEN) != BASELEN)
			DIE("P", "write");
		alarm(0);
		if (do_fsync("fsync P", fd, &e) == -1)
			failf("P", "%s fsync before the fs is full failed: %s", p,
			    strerror(e));
		close(fd);
		fprintf(m, "BASE %d %d 0 0\n", f, BASELEN);
	}
	fclose(m);
	printf("OK wberr P %d\n", nfiles);
	fflush(stdout);
	return 0;
}

static int
phase_E(void)
{
	FILE *m = model_open("a");
	if (nfiles < 6)
		failf("E", "need at least 6 files");
	pat_a(m);
	pat_b(m);
	pat_c(m);
	pat_d(m);
	pat_e(m);
	pat_f(m);
	fclose(m);
	if (nfail)
		failf("E", "%d step(s) failed (see WBERR lines)", nfail);
	printf("OK wberr E 6 patterns\n");
	fflush(stdout);
	return 0;
}

struct reg {
	int f, gen;
	long long off, len;
};

static int
phase_F(void)
{
	FILE *m = model_open("r");
	struct reg rg[256];
	int nr = 0, f;
	char kind[16];
	long long a, b2;
	int ff, gen, nbytes = 0;

	for (;;) {
		int n = fscanf(m, "%15s", kind);
		if (n != 1)
			break;
		if (strcmp(kind, "BASE") == 0) {
			if (fscanf(m, "%d %lld %lld %d", &ff, &b2, &a, &gen) != 4)
				failf("F", "bad model");
			/* BASE f len 0 0 */
			rg[nr].f = ff; rg[nr].off = 0; rg[nr].len = b2;
			rg[nr].gen = 0;
			(void)a; (void)gen;
		} else {
			if (fscanf(m, "%d %lld %lld %d", &ff, &a, &b2, &gen) != 4)
				failf("F", "bad model");
			rg[nr].f = ff; rg[nr].off = a; rg[nr].len = b2;
			rg[nr].gen = gen;
		}
		if (++nr == 256)
			failf("F", "model too large");
	}
	fclose(m);
	for (f = 0; f < nfiles; f++) {
		int fd = open_f(f, O_RDWR), e, rc, i;
		long long size = 0, off;
		unsigned char *buf = malloc(65536);
		if (buf == NULL)
			failf("F", "malloc");
		for (i = 0; i < nr; i++)
			if (rg[i].f == f && rg[i].off + rg[i].len > size)
				size = rg[i].off + rg[i].len;
		rc = do_fsync("fsync F/1", fd, &e);
		if (rc == -1) {
			line("F", "fsync#1", rc, e, "0 (may report one earlier unseen error)",
			    errok(e) ? "INFO" : "FAIL");
			rc = do_fsync("fsync F/2", fd, &e);
		}
		line("F", "fsync-ok", rc, e, "0", rc == 0 ? "OK" : "FAIL");
		if (fsize(fd) != size)
			failf("F", "wberr.%d size %lld expected %lld", f,
			    (long long)fsize(fd), size);
		for (off = 0; off < size; off += 65536) {
			size_t n = size - off < 65536 ? size - off : 65536, k;
			ssize_t got = 0;
			while ((size_t)got < n) {
				ssize_t r = pread(fd, buf + got, n - got, off + got);
				if (r <= 0)
					DIE("F", "pread");
				got += r;
			}
			for (k = 0; k < n; k++) {
				long long o = off + k;
				unsigned char exp = 0;
				for (i = 0; i < nr; i++)
					if (rg[i].f == f && o >= rg[i].off &&
					    o < rg[i].off + rg[i].len)
						exp = byt(f, o, rg[i].gen);
				if (buf[k] != exp)
					failf("F", "wberr.%d offset %lld: data "
					    "lost/corrupt: expected 0x%02x "
					    "observed 0x%02x", f, o, exp, buf[k]);
			}
		}
		nbytes += (int)(size / 1024);
		free(buf);
		close(fd);
	}
	if (nfail)
		failf("F", "%d fsync(s) failed after space was freed", nfail);
	printf("OK wberr F %d KB verified\n", nbytes);
	fflush(stdout);
	return 0;
}

static void
usage(void)
{
	fprintf(stderr, "usage: wberr -P|-E|-F [-v] [-n files] [-M modeldir] "
	    "[-w secs] DIR\n");
	exit(2);
}

int
main(int argc, char **argv)
{
	int ch;
	char mode = 0;

	while ((ch = getopt(argc, argv, "PEFvn:M:w:t:j:s:L:T:")) != -1) {
		switch (ch) {
		case 'P': case 'E': case 'F': mode = ch; break;
		case 'v': verbose = 1; break;
		case 'n': nfiles = atoi(optarg); break;
		case 'M': modeldir = optarg; break;
		case 'w': wlimit = strtoul(optarg, NULL, 0); break;
		case 't': case 'j': case 's': case 'L': case 'T': break; /* common */
		default: usage();
		}
	}
	if (argc - optind != 1 || mode == 0 || nfiles < 6)
		usage();
	dirp = argv[optind];
	phase = mode == 'P' ? "P" : mode == 'E' ? "E" : "F";
	(void)verbose;
	return mode == 'P' ? phase_P() : mode == 'E' ? phase_E() : phase_F();
}
