/* $OpenBSD$ */
/*
 * Copyright (c) 2026 Chris Cappuccio
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * nsstorm: parallel namespace operations.
 *
 * Each thread loops on one operation for a fixed time and the total rate
 * is reported. In private mode every thread works in its own directory
 * tree. In shared mode all threads use one tree.
 *
 * usage: nsstorm [-l depth] [-n files] [-s seconds] [-t threads]
 *            -m stat|open|miss|create|rename -p private|shared dir
 *
 *	stat	stat(2) an existing file
 *	open	open(2) and close(2) an existing file
 *	miss	stat(2) a name that does not exist (negative lookup)
 *	create	create a new file and unlink it
 *	rename	rename a file back and forth between two names
 */

#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum mode { M_STAT, M_OPEN, M_MISS, M_CREATE, M_RENAME };

struct worker {
	pthread_t	 thr;
	int		 id;
	char		*dir;		/* leaf directory for this thread */
	char		**files;	/* existing files to look up */
	char		**misses;	/* names that do not exist */
	int		 nfiles;
	uint64_t	 rnd;
	uint64_t	 ops;
	uint64_t	 errors;
} __attribute__((aligned(64)));

static enum mode	 mode;
static atomic_int	 go, stop;

/* Marsaglia's xorshift64 generator with shifts 13, 7 and 17. */
static uint64_t
next_rnd(uint64_t *s)
{
	uint64_t x = *s;

	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	return (*s = x);
}

static void
mkdirs(const char *path)
{
	char buf[PATH_MAX], *p;

	if (strlcpy(buf, path, sizeof(buf)) >= sizeof(buf))
		errx(1, "path too long: %s", path);

	for (p = buf + 1; *p != '\0'; p++) {
		if (*p != '/')
			continue;
		*p = '\0';
		if (mkdir(buf, 0755) == -1 && errno != EEXIST)
			err(1, "mkdir %s", buf);
		*p = '/';
	}

	if (mkdir(buf, 0755) == -1 && errno != EEXIST)
		err(1, "mkdir %s", buf);
}

static char *
xasprintf(const char *fmt, const char *a, int b)
{
	char *s;

	if (asprintf(&s, fmt, a, b) == -1)
		err(1, "asprintf");
	return s;
}

/* Build base/<tag>/d0/d1/... and its file names, creating what is missing. */
static void
setup_tree(struct worker *w, const char *base, const char *tag, int depth,
    int nfiles)
{
	char path[PATH_MAX];
	size_t len;
	int fd, i;

	len = snprintf(path, sizeof(path), "%s/%s", base, tag);
	for (i = 0; i < depth && len < sizeof(path); i++)
		len += snprintf(path + len, sizeof(path) - len, "/d%d", i);
	if (len >= sizeof(path))
		errx(1, "path too long");
	mkdirs(path);
	if ((w->dir = strdup(path)) == NULL)
		err(1, NULL);

	w->nfiles = nfiles;
	w->files = calloc(nfiles, sizeof(char *));
	w->misses = calloc(nfiles, sizeof(char *));
	if (w->files == NULL || w->misses == NULL)
		err(1, NULL);
	for (i = 0; i < nfiles; i++) {
		w->files[i] = xasprintf("%s/f%d", w->dir, i);
		w->misses[i] = xasprintf("%s/missing%d", w->dir, i);
		fd = open(w->files[i], O_WRONLY | O_CREAT, 0644);
		if (fd == -1)
			err(1, "create %s", w->files[i]);
		close(fd);
	}
}

static void *
run(void *arg)
{
	struct worker *w = arg;
	char a[PATH_MAX], b[PATH_MAX];
	struct stat st;
	int fd, i;

	snprintf(a, sizeof(a), "%s/r%d.a", w->dir, w->id);
	snprintf(b, sizeof(b), "%s/r%d.b", w->dir, w->id);
	if (mode == M_RENAME) {
		unlink(b);
		if ((fd = open(a, O_WRONLY | O_CREAT, 0644)) == -1)
			err(1, "create %s", a);
		close(fd);
	}

	while (atomic_load(&go) == 0)
		;
	while (atomic_load_explicit(&stop, memory_order_relaxed) == 0) {
		i = next_rnd(&w->rnd) % w->nfiles;
		switch (mode) {
		case M_STAT:
			if (stat(w->files[i], &st) == -1)
				w->errors++;
			break;
		case M_OPEN:
			if ((fd = open(w->files[i], O_RDONLY)) == -1)
				w->errors++;
			else
				close(fd);
			break;
		case M_MISS:
			if (stat(w->misses[i], &st) != -1 || errno != ENOENT)
				w->errors++;
			break;
		case M_CREATE:
			snprintf(a, sizeof(a), "%s/c%d.%llu", w->dir, w->id,
			    (unsigned long long)w->ops);
			if ((fd = open(a, O_WRONLY | O_CREAT | O_EXCL,
			    0644)) == -1) {
				w->errors++;
				break;
			}
			close(fd);
			if (unlink(a) == -1)
				w->errors++;
			break;
		case M_RENAME:
			if (rename((w->ops & 1) ? b : a,
			    (w->ops & 1) ? a : b) == -1)
				w->errors++;
			break;
		}
		w->ops++;
	}
	return NULL;
}

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void
usage(void)
{
	fprintf(stderr, "usage: nsstorm [-l depth] [-n files] [-s seconds] "
	    "[-t threads]\n"
	    "           -m stat|open|miss|create|rename -p private|shared "
	    "dir\n");
	exit(1);
}

int
main(int argc, char *argv[])
{
	struct worker *w;
	const char *modestr = NULL, *sharestr = NULL, *errstr;
	char tag[32];
	uint64_t ops = 0, errors = 0;
	double t0, t1;
	int ch, depth = 3, nfiles = 1000, secs = 10, nthreads = 1, shared;
	int i;

	while ((ch = getopt(argc, argv, "l:m:n:p:s:t:")) != -1) {
		switch (ch) {
		case 'l':
			depth = strtonum(optarg, 0, 32, &errstr);
			if (errstr)
				errx(1, "depth %s", errstr);
			break;
		case 'm':
			modestr = optarg;
			break;
		case 'n':
			nfiles = strtonum(optarg, 1, 1000000, &errstr);
			if (errstr)
				errx(1, "files %s", errstr);
			break;
		case 'p':
			sharestr = optarg;
			break;
		case 's':
			secs = strtonum(optarg, 1, 3600, &errstr);
			if (errstr)
				errx(1, "seconds %s", errstr);
			break;
		case 't':
			nthreads = strtonum(optarg, 1, 1024, &errstr);
			if (errstr)
				errx(1, "threads %s", errstr);
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	if (argc != 1 || modestr == NULL || sharestr == NULL)
		usage();

	if (strcmp(modestr, "stat") == 0)
		mode = M_STAT;
	else if (strcmp(modestr, "open") == 0)
		mode = M_OPEN;
	else if (strcmp(modestr, "miss") == 0)
		mode = M_MISS;
	else if (strcmp(modestr, "create") == 0)
		mode = M_CREATE;
	else if (strcmp(modestr, "rename") == 0)
		mode = M_RENAME;
	else
		usage();
	if (strcmp(sharestr, "private") == 0)
		shared = 0;
	else if (strcmp(sharestr, "shared") == 0)
		shared = 1;
	else
		usage();

	if ((w = calloc(nthreads, sizeof(*w))) == NULL)
		err(1, NULL);
	for (i = 0; i < nthreads; i++) {
		w[i].id = i;
		w[i].rnd = 0x9e3779b97f4a7c15ULL * (i + 1);
		if (shared && i > 0) {
			/* One tree for everyone. */
			w[i].dir = w[0].dir;
			w[i].files = w[0].files;
			w[i].misses = w[0].misses;
			w[i].nfiles = w[0].nfiles;
			continue;
		}
		if (shared)
			strlcpy(tag, "shared", sizeof(tag));
		else
			snprintf(tag, sizeof(tag), "t%d", i);
		setup_tree(&w[i], argv[0], tag, depth, nfiles);
	}

	for (i = 0; i < nthreads; i++)
		if ((errno = pthread_create(&w[i].thr, NULL, run, &w[i])) != 0)
			err(1, "pthread_create");
	/* Let the threads reach the start line. */
	sleep(1);
	t0 = now();
	atomic_store(&go, 1);
	sleep(secs);
	atomic_store(&stop, 1);
	t1 = now();
	for (i = 0; i < nthreads; i++) {
		pthread_join(w[i].thr, NULL);
		ops += w[i].ops;
		errors += w[i].errors;
	}

	printf("nsstorm mode=%s sharing=%s threads=%d depth=%d files=%d "
	    "ops=%llu ops_per_sec=%.0f errors=%llu\n", modestr, sharestr,
	    nthreads, depth, nfiles, (unsigned long long)ops,
	    ops / (t1 - t0), (unsigned long long)errors);
	return errors != 0;
}
