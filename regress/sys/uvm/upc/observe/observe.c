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

/* Verify exported file-page gauges and sample writeback under load. */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <sys/wait.h>

#include <uvm/uvmexp.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void
sample(struct uvmexp *u)
{
	int mib[] = { CTL_VM, VM_UVMEXP };
	size_t len = sizeof(*u);

	memset(u, 0, sizeof(*u));
	if (sysctl(mib, 2, u, &len, NULL, 0) == -1)
		err(1, "VM_UVMEXP");
	if (len != sizeof(*u))
		errx(1, "kernel lacks the expected uvmexp fields");
	if (u->filepages < 0 || u->filedirtypages < 0 || u->filewriteback < 0)
		errx(1, "negative UPC gauge");
}

static void
show(const char *phase, const struct uvmexp *u)
{
	printf("UPC %s resident=%u dirty=%u writeback=%u errors=%u "
	    "waits=%u reclaimed=%u\n", phase, (u_int)u->filepages,
	    (u_int)u->filedirtypages, (u_int)u->filewriteback,
	    (u_int)u->filewberrors, (u_int)u->filebudgetwaits,
	    (u_int)u->filereclaimed);
	fflush(stdout);
}

static void
writefile(int fd, size_t bytes)
{
	char data[16384];
	size_t n;
	ssize_t written;

	memset(data, 0xa5, sizeof(data));
	while (bytes != 0) {
		n = bytes < sizeof(data) ? bytes : sizeof(data);
		written = write(fd, data, n);
		if (written <= 0)
			err(1, "write");
		bytes -= written;
	}

	if (fsync(fd) == -1)
		err(1, "fsync");
}

static void
wired(int fd)
{
	struct uvmexp u;
	volatile char *data;
	size_t len, i, pagesize = getpagesize();

	len = 16 * pagesize;
	writefile(fd, len);
	data = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (data == MAP_FAILED)
		err(1, "mmap");
	if (mlock((void *)data, len) == -1)
		err(1, "mlock");
	for (i = 0; i < len; i += pagesize)
		data[i] ^= 1;

	sample(&u);
	show("wired-dirty", &u);
	if (u.filepages < 16 || u.filedirtypages < 16)
		errx(1, "wired writable file pages were not counted");

	if (fsync(fd) == -1)
		err(1, "wired fsync");
	sample(&u);
	show("wired-synced", &u);
	if (u.filedirtypages < 16)
		errx(1, "writable wired pages lost their dirty charge");

	if (munlock((void *)data, len) == -1 ||
	    munmap((void *)data, len) == -1 || fsync(fd) == -1)
		err(1, "unwire and sync");
	sample(&u);
	show("unwired-synced", &u);
}

static void
load(int fd, unsigned int mib)
{
	struct uvmexp before, u, peak;
	struct timespec pause = { 0, 10000000 };
	pid_t child, done;
	int status;

	sample(&before);
	peak = before;
	if ((child = fork()) == -1)
		err(1, "fork");
	if (child == 0) {
		writefile(fd, (size_t)mib * 1024 * 1024);
		_exit(0);
	}

	do {
		sample(&u);
		if (u.filepages > peak.filepages)
			peak.filepages = u.filepages;
		if (u.filedirtypages > peak.filedirtypages)
			peak.filedirtypages = u.filedirtypages;
		if (u.filewriteback > peak.filewriteback)
			peak.filewriteback = u.filewriteback;
		done = waitpid(child, &status, WNOHANG);
		if (done == -1)
			err(1, "waitpid");
		if (done == 0)
			nanosleep(&pause, NULL);
	} while (done == 0);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
		errx(1, "writer failed");

	sample(&u);
	show("load-finished", &u);
	printf("UPC load-max resident=%u dirty=%u writeback=%u "
	    "error-delta=%u wait-delta=%u\n", (u_int)peak.filepages,
	    (u_int)peak.filedirtypages, (u_int)peak.filewriteback,
	    (u_int)u.filewberrors - (u_int)before.filewberrors,
	    (u_int)u.filebudgetwaits - (u_int)before.filebudgetwaits);
}

/* Explicitly requested only on an otherwise idle, disposable test machine. */
static void
pressure(int fd)
{
	struct rlimit limit;
	struct uvmexp before, after;
	volatile char *data;
	size_t len, pages, i, pagesize = getpagesize();

	writefile(fd, 32 * 1024 * 1024);
	sample(&before);
	show("before-pressure", &before);

	pages = (u_int)before.free + 2048;
	if (pages > (u_int)before.npages * 2 / 3)
		pages = (u_int)before.npages * 2 / 3;
	len = pages * pagesize;
	if (getrlimit(RLIMIT_DATA, &limit) == -1)
		err(1, "getrlimit");
	if (limit.rlim_cur < len + 32 * 1024 * 1024) {
		limit.rlim_cur = len + 32 * 1024 * 1024;
		if (limit.rlim_cur > limit.rlim_max ||
		    setrlimit(RLIMIT_DATA, &limit) == -1)
			errx(1, "data limit too low for pressure test");
	}

	data = mmap(NULL, len, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	if (data == MAP_FAILED)
		err(1, "anonymous mmap");
	for (i = 0; i < len; i += pagesize)
		data[i] = 1;

	sample(&after);
	show("after-pressure", &after);
	if ((u_int)after.filereclaimed == (u_int)before.filereclaimed)
		errx(1, "no clean file page reclaimed; increase test pressure");
	if (munmap((void *)data, len) == -1)
		err(1, "anonymous munmap");
}

int
main(int argc, char **argv)
{
	struct uvmexp u;
	char name[PATH_MAX];
	const char *error;
	int fd;
	unsigned int mib = 64;

	if (argc < 3 || argc > 4)
		errx(1, "usage: observe wired|load|pressure directory [MiB]");
	if (argc == 4) {
		mib = strtonum(argv[3], 1, 256, &error);
		if (error != NULL)
			errx(1, "MiB: %s", error);
	}

	if (snprintf(name, sizeof(name), "%s/upc-observe.XXXXXXXX",
	    argv[2]) >= (int)sizeof(name))
		errx(1, "path too long");
	if ((fd = mkstemp(name)) == -1)
		err(1, "mkstemp");
	if (unlink(name) == -1)
		err(1, "unlink");

	sample(&u);
	show("initial", &u);
	if (strcmp(argv[1], "wired") == 0)
		wired(fd);
	else if (strcmp(argv[1], "load") == 0)
		load(fd, mib);
	else if (strcmp(argv[1], "pressure") == 0)
		pressure(fd);
	else
		errx(1, "unknown test");

	if (close(fd) == -1)
		err(1, "close");
	puts("UPC observation check passed");
	return 0;
}
