/*
 * partialprobe DIR: write(2) from a 3-page buffer whose third page is
 * unmapped, in several file states; print what the kernel did: return
 * value, errno, size before/after, and the ranges whose bytes changed
 * (and to what).  No verdict: the output is compared across kernels.
 */
#include <sys/mman.h>
#include <sys/stat.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void
ranges(const unsigned char *a, const unsigned char *b, off_t n, off_t woff,
    const unsigned char *src)
{
	off_t i = 0, s;
	int kind, k;

	while (i < n) {
		if (a[i] == b[i]) { i++; continue; }
		s = i;
		/* kind: 1 = source byte, 2 = zero, 3 = other */
		kind = (i >= woff && i - woff < 2 * 4096 && b[i] == src[i - woff]) ? 1 : b[i] == 0 ? 2 : 3;
		while (i < n && a[i] != b[i]) {
			k = (i >= woff && i - woff < 2 * 4096 && b[i] == src[i - woff]) ? 1 : b[i] == 0 ? 2 : 3;
			if (k != kind)
				break;
			i++;
		}
		printf("    changed [%lld, %lld) %s\n", (long long)s, (long long)i,
		    kind == 1 ? "= source" : kind == 2 ? "= zero" : "= OTHER");
	}
}

static void
probe(const char *dir, const char *name, off_t oldsize, off_t woff, int fsync_first)
{
	long pg = sysconf(_SC_PAGESIZE);
	char path[1024];
	unsigned char *buf, *before, *after;
	struct stat st;
	off_t cap = oldsize > woff + 3 * pg ? oldsize : woff + 3 * pg;
	off_t blk = 65536, n;
	ssize_t r;
	int fd, e, i;

	cap += blk;
	snprintf(path, sizeof(path), "%s/probe.%s", dir, name);
	unlink(path);
	if ((fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644)) == -1)
		err(1, "open");
	before = calloc(1, cap);
	after = calloc(1, cap);
	for (i = 0; i < oldsize; i++)
		before[i] = 0x40 + (i % 31);
	if (oldsize && pwrite(fd, before, oldsize, 0) != oldsize)
		err(1, "pwrite old");
	if (fsync_first)
		fsync(fd);
	buf = mmap(NULL, 3 * pg, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (buf == MAP_FAILED)
		err(1, "mmap");
	for (i = 0; i < 2 * pg; i++)
		buf[i] = 0x80 + (i % 29) + 1;
	munmap(buf + 2 * pg, pg);
	errno = 0;
	r = pwrite(fd, buf, 3 * pg, woff);
	e = errno;
	fstat(fd, &st);
	n = pread(fd, after, cap, 0);
	printf("%s: old size %lld, write %ld at %lld -> r=%zd errno=%d (%s); "
	    "size now %lld\n", name, (long long)oldsize, 3 * pg, (long long)woff,
	    r, r < 0 ? e : 0, r < 0 ? strerror(e) : "-", (long long)st.st_size);
	ranges(before, after, n > oldsize ? n : oldsize, woff, buf);
	close(fd);
	/* again after a reopen */
	fd = open(path, O_RDONLY);
	memset(after, 0, cap);
	n = pread(fd, after, cap, 0);
	fstat(fd, &st);
	printf("    reopen: size %lld, read %lld\n", (long long)st.st_size, (long long)n);
	close(fd);
	munmap(buf, 2 * pg);
	free(before);
	free(after);
}

int
main(int argc, char **argv)
{
	if (argc != 2)
		errx(2, "usage: partialprobe DIR");
	probe(argv[1], "fresh0", 0, 0, 0);
	probe(argv[1], "fresh5000", 0, 5000, 0);
	probe(argv[1], "grow", 20000, 12000, 1);
	probe(argv[1], "inside", 117155, 53718, 1);
	probe(argv[1], "insidecached", 117155, 53718, 0);
	return 0;
}
