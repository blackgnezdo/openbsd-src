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
 * Exercise msync against a file server that writes and fsyncs an FFS file.
 * A writable handle stays open so any VOP_FSYNC on the test vnode reaches
 * the server, including calls made through a read-only mapping.
 */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <fuse/fuse.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static struct counts {
	atomic_uint calls;
	atomic_uint writes;
	atomic_uint syncs;
	atomic_int fail_write;
} *counts;

static pid_t client;
static int backing, readyfd;
static size_t pagesize;

static void *
start(struct fuse_conn_info *ci)
{
	if (write(readyfd, "R", 1) != 1)
		_exit(1);
	close(readyfd);
	return NULL;
}

/* Ignore unrelated writes from the page daemon or the syncer. */
static void
count_call(void)
{
	if (fuse_get_context()->pid == client)
		atomic_fetch_add(&counts->calls, 1);
}

static int
attributes(const char *path, struct stat *st)
{
	memset(st, 0, sizeof(*st));
	if (strcmp(path, "/") == 0) {
		st->st_mode = S_IFDIR | 0755;
		st->st_nlink = 2;
		return 0;
	}
	if (strcmp(path, "/data") != 0)
		return -ENOENT;

	count_call();
	if (fstat(backing, st) == -1)
		return -errno;
	return 0;
}

static int
access_file(const char *path, struct fuse_file_info *fi)
{
	if (strcmp(path, "/data") != 0)
		return -ENOENT;
	count_call();
	return 0;
}

static int
read_file(const char *path, char *data, size_t len, off_t off,
    struct fuse_file_info *fi)
{
	ssize_t n;

	count_call();
	n = pread(backing, data, len, off);
	return n == -1 ? -errno : (int)n;
}

static int
write_file(const char *path, const char *data, size_t len, off_t off,
    struct fuse_file_info *fi)
{
	ssize_t n;

	count_call();
	if (atomic_load(&counts->fail_write))
		return -EIO;

	n = pwrite(backing, data, len, off);
	if (n > 0 && off == 0 && data[0] == 'A')
		atomic_fetch_add(&counts->writes, 1);
	return n == -1 ? -errno : (int)n;
}

static int
sync_file(const char *path, int datasync, struct fuse_file_info *fi)
{
	count_call();
	if (fsync(backing) == -1)
		return -errno;
	if (fuse_get_context()->pid == client)
		atomic_fetch_add(&counts->syncs, 1);
	return 0;
}

static const struct fuse_operations ops = {
	.init = start,
	.getattr = attributes,
	.open = access_file,
	.read = read_file,
	.write = write_file,
	.fsync = sync_file
};

static void
check_skip(char *map, int flags, int expected, const char *which)
{
	unsigned int before = atomic_load(&counts->calls);
	int rv, error;

	rv = msync(map, pagesize, flags);
	error = rv == -1 ? errno : 0;
	if (rv != (expected != 0 ? -1 : 0) || error != expected)
		errx(1, "%s: msync returned %d, errno %d (expected %d)",
		    which, rv, error, expected);
	if (atomic_load(&counts->calls) != before)
		errx(1, "%s: unexpected file operation during msync", which);
}

static char *
mapfile(int fd, int prot, int flags)
{
	char *p = mmap(NULL, pagesize, prot, flags, fd, 0);

	if (p == MAP_FAILED)
		err(1, "mmap");
	return p;
}

/* Also exercise the FFS pager directly, using a different file offset. */
static void
check_ffs(void)
{
	char byte, *p;

	p = mmap(NULL, pagesize, PROT_READ | PROT_WRITE, MAP_SHARED, backing,
	    (off_t)pagesize);
	if (p == MAP_FAILED)
		err(1, "mmap FFS");

	p[0] = 'F';
	if (mprotect(p, pagesize, PROT_READ) == -1 ||
	    msync(p, pagesize, MS_SYNC) == -1 ||
	    munmap(p, pagesize) == -1)
		err(1, "sync FFS after mprotect");

	if (pread(backing, &byte, 1, (off_t)pagesize) != 1 || byte != 'F')
		errx(1, "FFS content after msync");
}

static void
exercise(const char *mountpoint)
{
	char path[PATH_MAX], byte, *rw, *ro, *cow, *maywrite;
	unsigned int writes, syncs;
	int readfd, writefd;

	if (snprintf(path, sizeof(path), "%s/data", mountpoint) >=
	    (int)sizeof(path))
		errx(1, "mount path too long");
	if ((writefd = open(path, O_RDWR)) == -1 ||
	    (readfd = open(path, O_RDONLY)) == -1)
		err(1, "%s", path);
	rw = mapfile(writefd, PROT_READ | PROT_WRITE, MAP_SHARED);
	ro = mapfile(readfd, PROT_READ, MAP_SHARED);
	cow = mapfile(writefd, PROT_READ | PROT_WRITE, MAP_PRIVATE);
	maywrite = mapfile(writefd, PROT_READ, MAP_SHARED);

	/* Fault the pages before measuring the operations made by msync. */
	if (ro[0] != 0 || maywrite[0] != 0)
		errx(1, "initial file contents");
	cow[0] = 'P';
	writes = atomic_load(&counts->writes);
	syncs = atomic_load(&counts->syncs);
	rw[0] = 'A';
	if (mprotect(rw, pagesize, PROT_READ) == -1)
		err(1, "mprotect read-only");

	/* Leave a dirty shared alias at the same offset for both calls. */
	check_skip(cow, MS_SYNC, 0, "private");
	check_skip(ro, MS_SYNC, 0, "read-only file");
	if (msync(rw, pagesize, MS_SYNC) == -1)
		err(1, "msync after mprotect");
	if (atomic_load(&counts->calls) == 0 ||
	    atomic_load(&counts->writes) == writes ||
	    atomic_load(&counts->syncs) == syncs ||
	    pread(backing, &byte, 1, 0) != 1 || byte != 'A' || cow[0] != 'P')
		errx(1, "shared write did not reach the synchronized backing file");
	puts("store, mprotect(PROT_READ), msync: backing write and fsync");

	syncs = atomic_load(&counts->syncs);
	if (msync(maywrite, pagesize, MS_SYNC) == -1 ||
	    atomic_load(&counts->syncs) == syncs)
		errx(1, "clean, writable-capable shared mapping missed fsync");
	check_skip(ro, MS_SYNC | MS_INVALIDATE, 0, "read-only invalidate");

	if (mprotect(rw, pagesize, PROT_READ | PROT_WRITE) == -1)
		err(1, "mprotect writable");
	atomic_store(&counts->fail_write, 1);
	rw[0] = 'B';
	if (msync(rw, pagesize, MS_SYNC) != -1 || errno != EIO)
		errx(1, "injected pager write error was not reported");
	atomic_store(&counts->fail_write, 0);
	check_skip(cow, MS_ASYNC, 0, "private async after write error");
	check_skip(cow, MS_SYNC, EIO, "private pending write error");
	check_skip(cow, MS_SYNC, 0, "private error already observed");
	if (mlock(ro, pagesize) == -1)
		err(1, "mlock read-only mapping");
	check_skip(ro, MS_INVALIDATE, EBUSY, "wired read-only invalidate");
	check_skip(ro, MS_ASYNC | MS_INVALIDATE, EBUSY, "wired async invalidate");
	if (munlock(ro, pagesize) == -1)
		err(1, "munlock read-only mapping");
	check_skip(ro, MS_SYNC, EIO, "read-only pending write error");
	check_skip(ro, MS_SYNC, 0, "read-only error already observed");
	if (msync(rw, pagesize, MS_SYNC) == -1)
		err(1, "retry after injected write error");
	puts("private and read-only file: zero file I/O, pending EIO once each");

	if (munmap(maywrite, pagesize) == -1 || munmap(cow, pagesize) == -1 ||
	    munmap(ro, pagesize) == -1 || munmap(rw, pagesize) == -1 ||
	    close(readfd) == -1 || close(writefd) == -1)
		err(1, "release mappings");
}

int
main(int argc, char **argv)
{
	struct statfs fs;
	struct pollfd pollfd;
	char *fargv[4], ready;
	int pipefd[2], status;
	pid_t child;

	if (argc != 3)
		errx(1, "usage: msync_file mountpoint backing-file");

	pagesize = (size_t)getpagesize();
	if ((backing = open(argv[2], O_CREAT | O_EXCL | O_RDWR, 0600)) == -1)
		err(1, "%s", argv[2]);
	if (fstatfs(backing, &fs) == -1)
		err(1, "fstatfs");
	if (strcmp(fs.f_fstypename, "ffs") != 0)
		errx(1, "set MSYNC_TEST_DIR to a directory on a disk-backed FFS");
	if (ftruncate(backing, 2 * (off_t)pagesize) == -1 || fsync(backing) == -1)
		err(1, "prepare backing file");
	check_ffs();

	counts = mmap(NULL, sizeof(*counts), PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_SHARED, -1, 0);
	if (counts == MAP_FAILED || pipe(pipefd) == -1)
		err(1, "server setup");
	atomic_init(&counts->calls, 0);
	atomic_init(&counts->writes, 0);
	atomic_init(&counts->syncs, 0);
	atomic_init(&counts->fail_write, 0);

	client = getthrid();
	if ((child = fork()) == -1)
		err(1, "fork");
	if (child == 0) {
		close(pipefd[0]);
		readyfd = pipefd[1];
		fargv[0] = argv[0];
		fargv[1] = "-f";
		fargv[2] = argv[1];
		fargv[3] = NULL;
		_exit(fuse_main(3, fargv, &ops, NULL) != 0);
	}
	close(pipefd[1]);
	pollfd.fd = pipefd[0];
	pollfd.events = POLLIN;
	if (poll(&pollfd, 1, 10000) != 1 || read(pipefd[0], &ready, 1) != 1 ||
	    ready != 'R') {
		kill(child, SIGTERM);
		errx(1, "file server did not start");
	}
	close(pipefd[0]);

	exercise(argv[1]);

	if (unmount(argv[1], 0) == -1)
		err(1, "unmount");
	if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
	    WEXITSTATUS(status) != 0)
		errx(1, "file server failed");
	return 0;
}
