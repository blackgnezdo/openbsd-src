/*
 * 1.31: mprotect() charged RLIMIT_DATA for file mappings.
 *
 * usage: s1_131 FILE        (any writable path; sparse files are created)
 *
 * A: RLIMIT_DATA 64M.  A 96M private file mapping starts PROT_NONE.  Making
 *    it read/write must not be charged (only anonymous memory counts).
 *      stock: mprotect fails ENOMEM        patched: succeeds
 * B: RLIMIT_DATA 52M.  32M anonymous rw is charged.  A 16M private rw file
 *    mapping is not.  mprotect(PROT_NONE) on the file mapping must not
 *    release a charge that was never taken.  Then a 24M anonymous mapping:
 *      stock: the uncharge made room, mmap succeeds (BUG)
 *      patched: the 32M are still charged, mmap fails ENOMEM
 * Each part runs in its own child so the accounting starts clean.
 */
#include "s1_common.h"

#define MB	(1024UL * 1024UL)

static int
mkfile(const char *path, size_t len)
{
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);

	if (fd == -1 || ftruncate(fd, len) == -1)
		return -1;
	return fd;
}

static int
setdata(size_t cur)
{
	struct rlimit rl;

	if (getrlimit(RLIMIT_DATA, &rl) == -1)
		return -1;
	if (rl.rlim_max < cur)
		return -1;
	rl.rlim_cur = cur;
	return setrlimit(RLIMIT_DATA, &rl);
}

/* exit code: 0 fixed, 1 stock behaviour, 2 cannot tell; message on fd 1 */
static int
parta(const char *path)
{
	void *p;
	int fd;

	if ((fd = mkfile(path, 96 * MB)) == -1) {
		printf("file: %s", strerror(errno));
		return 2;
	}
	if (setdata(64 * MB) == -1) {
		printf("setrlimit: %s", strerror(errno));
		return 2;
	}
	p = mmap(NULL, 96 * MB, PROT_NONE, MAP_PRIVATE, fd, 0);
	if (p == MAP_FAILED) {
		printf("mmap file PROT_NONE: %s", strerror(errno));
		return 2;
	}
	if (mprotect(p, 96 * MB, PROT_READ | PROT_WRITE) == 0) {
		printf("a: mprotect of a 96M file mapping under a 64M data limit succeeded");
		return 0;
	}
	if (errno == ENOMEM) {
		printf("a: mprotect of a file mapping charged the data limit (ENOMEM)");
		return 1;
	}
	printf("a: mprotect: %s", strerror(errno));
	return 2;
}

static int
partb(const char *path)
{
	void *a, *f, *g;
	int fd;

	if ((fd = mkfile(path, 16 * MB)) == -1) {
		printf("file: %s", strerror(errno));
		return 2;
	}
	if (setdata(52 * MB) == -1) {
		printf("setrlimit: %s", strerror(errno));
		return 2;
	}
	a = mmap(NULL, 32 * MB, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	if (a == MAP_FAILED) {
		printf("b: anon 32M: %s", strerror(errno));
		return 2;
	}
	f = mmap(NULL, 16 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	if (f == MAP_FAILED) {
		printf("b: file 16M rw: %s", strerror(errno));
		return 2;
	}
	if (mprotect(f, 16 * MB, PROT_NONE) == -1) {
		printf("b: mprotect NONE: %s", strerror(errno));
		return 2;
	}
	g = mmap(NULL, 24 * MB, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	if (g != MAP_FAILED) {
		printf("b: 24M anon mmap succeeded after 32M anon + a file mprotect NONE (a charge was released twice)");
		return 1;
	}
	if (errno == ENOMEM) {
		printf("b: 24M anon mmap refused (ENOMEM), the 32M charge is intact");
		return 0;
	}
	printf("b: mmap: %s", strerror(errno));
	return 2;
}

static int
sub(int (*fn)(const char *), const char *path, char *msg, size_t msglen)
{
	int pfd[2], st = 2;
	ssize_t n;
	pid_t pid;

	if (pipe(pfd) == -1)
		err(1, "pipe");
	fflush(stdout);
	switch ((pid = fork())) {
	case -1:
		err(1, "fork");
	case 0:
		close(pfd[0]);
		dup2(pfd[1], 1);
		st = fn(path);
		fflush(stdout);
		_exit(st);
	}
	close(pfd[1]);
	n = read(pfd[0], msg, msglen - 1);
	msg[n > 0 ? n : 0] = '\0';
	close(pfd[0]);
	waitpid(pid, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 2;
}

int
main(int argc, char **argv)
{
	char ma[256], mb[256], pa[PATH_MAX], pb[PATH_MAX];
	int ra, rb;

	if (argc != 2)
		errx(1, "usage: s1_131 FILE");
	snprintf(pa, sizeof pa, "%s.a", argv[1]);
	snprintf(pb, sizeof pb, "%s.b", argv[1]);
	ra = sub(parta, pa, ma, sizeof ma);
	rb = sub(partb, pb, mb, sizeof mb);
	unlink(pa);
	unlink(pb);
	s1info("%s", ma);
	s1info("%s", mb);
	if (ra == 1 || rb == 1)
		s1chk("1.31", "BUG", "%s; %s", ma, mb);
	else if (ra == 0 && rb == 0)
		s1chk("1.31", "OK", "%s; %s", ma, mb);
	else
		s1chk("1.31", "SKIP", "%s; %s", ma, mb);
	return 0;
}
