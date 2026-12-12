/*
 * nfsrw FILE: a fixed sequence of simple operations on one file, printing
 * the result and errno of each and whether the data read back is right.
 * Meant for an NFS mount: compare vfs.nfs.upcenable=1 and 0.
 */
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SZ	(64 * 1024)

static unsigned char wbuf[4 * SZ], rbuf[4 * SZ];
static int bad;

static void
show(const char *what, ssize_t r, ssize_t want, const unsigned char *expect,
    const unsigned char *got)
{
	int e = errno;
	const char *data = "-";

	if (r == want && expect != NULL)
		data = memcmp(expect, got, want) == 0 ? "data ok" : "DATA WRONG";
	if (r != want || (expect != NULL && memcmp(expect, got, want) != 0))
		bad++;
	printf("  %-36s r=%zd want=%zd errno=%d (%s) %s\n", what, r, want,
	    r == -1 ? e : 0, r == -1 ? strerror(e) : "-", data);
	fflush(stdout);
}

int
main(int argc, char **argv)
{
	static unsigned char zero[4 * SZ];
	struct stat st;
	unsigned char *m;
	ssize_t r;
	pid_t pid;
	int fd, fd2, i, status;

	if (argc != 2)
		errx(2, "usage: nfsrw FILE");
	for (i = 0; i < (int)sizeof(wbuf); i++)
		wbuf[i] = 0x41 + i % 53;
	unlink(argv[1]);
	if ((fd = open(argv[1], O_RDWR | O_CREAT | O_TRUNC, 0644)) == -1)
		err(1, "open");

	errno = 0; r = pread(fd, rbuf, 16, 0);
	show("pread empty file", r, 0, NULL, NULL);
	errno = 0; r = pwrite(fd, wbuf, SZ, 0);
	show("pwrite 64K at 0", r, SZ, NULL, NULL);
	errno = 0; r = pread(fd, rbuf, SZ, 0);
	show("pread 64K at 0 (just written)", r, SZ, wbuf, rbuf);
	errno = 0; r = pread(fd, rbuf, 100, 1000);
	show("pread 100 at 1000", r, 100, wbuf + 1000, rbuf);
	errno = 0; r = fsync(fd);
	show("fsync", r, 0, NULL, NULL);
	errno = 0; r = pread(fd, rbuf, SZ, 0);
	show("pread 64K at 0 after fsync", r, SZ, wbuf, rbuf);
	errno = 0; r = ftruncate(fd, 3 * SZ);
	show("ftruncate up to 192K", r, 0, NULL, NULL);
	errno = 0; r = pread(fd, rbuf, SZ, 2 * SZ);
	show("pread 64K in the hole at 128K", r, SZ, zero, rbuf);
	errno = 0; r = pread(fd, rbuf, 3 * SZ, 0);
	show("pread whole 192K", r, 3 * SZ, NULL, NULL);
	errno = 0; r = ftruncate(fd, SZ / 2);
	show("ftruncate down to 32K", r, 0, NULL, NULL);
	errno = 0; r = pread(fd, rbuf, SZ, 0);
	show("pread 64K at 0 (gets 32K)", r, SZ / 2, wbuf, rbuf);
	errno = 0; r = pwrite(fd, wbuf + SZ, SZ, SZ);
	show("pwrite 64K at 64K (past EOF)", r, SZ, NULL, NULL);
	errno = 0; r = pread(fd, rbuf, SZ, SZ);
	show("pread it back", r, SZ, wbuf + SZ, rbuf);

	if ((fd2 = open(argv[1], O_RDONLY)) == -1)
		err(1, "open 2");
	errno = 0; r = pread(fd2, rbuf, SZ / 2, 0);
	show("second fd: pread 32K at 0", r, SZ / 2, wbuf, rbuf);
	errno = 0; r = fstat(fd2, &st);
	show("second fd: fstat", r, 0, NULL, NULL);
	printf("  size %lld\n", (long long)st.st_size);
	close(fd2);

	fflush(stdout);
	if ((pid = fork()) == 0) {
		errno = 0; r = pread(fd, rbuf, SZ, SZ);
		show("child: pread 64K at 64K", r, SZ, wbuf + SZ, rbuf);
		_exit(bad != 0);
	}
	waitpid(pid, &status, 0);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
		bad++;

	m = mmap(NULL, 2 * SZ, PROT_READ, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED)
		printf("  mmap: %s\n", strerror(errno)), bad++;
	else {
		printf("  mmap read at 64K: %s\n",
		    memcmp(m + SZ, wbuf + SZ, SZ) == 0 ? "data ok" : "DATA WRONG");
		munmap(m, 2 * SZ);
	}
	/* fsx: WRITE past EOF leaving a hole, then READ across old|hole|new */
	{
		static unsigned char exp[0x30000], got[0x30000];
		off_t old = 0x1f000, woff = 0x22437, wlen = 0x643b;
		off_t roff = 0x1ec2f, rend = woff + wlen;

		errno = 0; r = ftruncate(fd, 0);
		show("hole: ftruncate to 0", r, 0, NULL, NULL);
		memset(exp, 0, sizeof(exp));
		memcpy(exp, wbuf, old);
		errno = 0; r = pwrite(fd, wbuf, old, 0);
		show("hole: pwrite 0x1f000 at 0", r, old, NULL, NULL);
		memcpy(exp + woff, wbuf + 7, wlen);
		errno = 0; r = pwrite(fd, wbuf + 7, wlen, woff);
		show("hole: pwrite 0x643b at 0x22437", r, wlen, NULL, NULL);
		errno = 0; r = pread(fd, got, rend - roff, roff);
		show("hole: pread 0x1ec2f..0x28871", r, rend - roff, exp + roff, got);
		errno = 0; r = pread(fd, got, 0x1000, 0x20000);
		show("hole: pread 4K inside the hole", r, 0x1000, exp + 0x20000, got);
		errno = 0; r = pread(fd, got, rend, 0);
		show("hole: pread whole file", r, rend, exp, got);
		/* the same, with fsync between the write and the reads */
		errno = 0; r = ftruncate(fd, 0);
		show("hole+fsync: ftruncate to 0", r, 0, NULL, NULL);
		errno = 0; r = pwrite(fd, wbuf, old, 0);
		show("hole+fsync: pwrite 0x1f000 at 0", r, old, NULL, NULL);
		errno = 0; r = pwrite(fd, wbuf + 7, wlen, woff);
		show("hole+fsync: pwrite 0x643b at 0x22437", r, wlen, NULL, NULL);
		errno = 0; r = fsync(fd);
		show("hole+fsync: fsync", r, 0, NULL, NULL);
		errno = 0; r = pread(fd, got, 0x1000, 0x20000);
		show("hole+fsync: pread 4K inside the hole", r, 0x1000, exp + 0x20000, got);
		errno = 0; r = pread(fd, got, rend, 0);
		show("hole+fsync: pread whole file", r, rend, exp, got);
		/* no hole: write that starts exactly at EOF, then read it */
		errno = 0; r = ftruncate(fd, 0);
		show("noh: ftruncate to 0", r, 0, NULL, NULL);
		errno = 0; r = pwrite(fd, wbuf, old, 0);
		show("noh: pwrite 0x1f000 at 0", r, old, NULL, NULL);
		errno = 0; r = pwrite(fd, wbuf + old, 0x3437, old);
		show("noh: pwrite 0x3437 at EOF", r, 0x3437, NULL, NULL);
		errno = 0; r = pread(fd, got, old + 0x3437, 0);
		show("noh: pread whole file", r, old + 0x3437, wbuf, got);
	}

	close(fd);
	printf("%s nfsrw %d bad\n", bad ? "FAIL" : "OK", bad);
	return bad != 0;
}
