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

/* Race stores through an existing shared mapping with a held disk write. */
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/wait.h>

#include <err.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BLOCK	16384
#define START	32768

static void
sendbyte(int fd)
{
	if (write(fd, "x", 1) != 1)
		err(1, "write event");
}

static void
recvbyte(int fd)
{
	char ch;

	if (read(fd, &ch, 1) != 1)
		errx(1, "missing event");
}

static void
reap(pid_t pid)
{
	int status;

	if (waitpid(pid, &status, 0) != pid ||
	    !WIFEXITED(status) || WEXITSTATUS(status) != 0)
		errx(1, "child %d failed", pid);
}

/*
 * The writer has announced its next store. Wait until the store either
 * completed or faulted on the snapshot. Sleeping for a fixed interval
 * could release the target before the writer had been scheduled at all.
 */
static void
waitstore(pid_t pid, int fd)
{
	struct kinfo_proc kp;
	int mib[] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, pid, sizeof(kp), 1 };
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	char last[KI_WMESGLEN] = "";
	size_t len;

	for (;;) {
		len = sizeof(kp);
		if (sysctl(mib, 6, &kp, &len, NULL, 0) == -1)
			err(1, "KERN_PROC_PID");
		if (len == sizeof(kp) && strcmp(kp.p_wmesg, "upcsnap") == 0) {
			puts("mapped store waited on the in-flight snapshot");
			return;
		}
		if (len == sizeof(kp) && (strcmp(kp.p_wmesg, "inode") == 0 ||
		    strncmp(kp.p_wmesg, "upcfault", sizeof(kp.p_wmesg) - 1)
		    == 0)) {
			printf("mapped store waited for vnode: %s\n",
			    kp.p_wmesg);
			return;
		}
		if (len == sizeof(kp) && kp.p_wmesg[0] != '\0' &&
		    strcmp(last, kp.p_wmesg) != 0) {
			strlcpy(last, kp.p_wmesg, sizeof(last));
			printf("observed mapped writer wait: %s\n", last);
			fflush(stdout);
		}

		if (poll(&pfd, 1, 10) == -1)
			err(1, "poll writer");
		if (pfd.revents & POLLIN) {
			puts("mapped store completed during snapshot write");
			return;
		}
		if (pfd.revents & (POLLHUP | POLLERR))
			errx(1, "writer exited before the second store");
	}
}

static void
checkdata(int fd, off_t offset)
{
	unsigned char disk[BLOCK];
	int i;

	if (pread(fd, disk, BLOCK, offset) != BLOCK)
		errx(1, "short read after fsync");
	for (i = 0; i < BLOCK; i++)
		if (disk[i] != 0x71 + i / 4096)
			errx(1, "lost store at file offset %d", START + i);
}

int
main(int argc, char **argv)
{
	const char *why;
	unsigned char *map, disk[BLOCK];
	int fd, raw, notify[2], start[2], i;
	pid_t writer, flusher;
	off_t off;

	if (argc == 3 && strcmp(argv[1], "remounted") == 0) {
		if ((fd = open(argv[2], O_RDONLY)) == -1)
			err(1, "%s", argv[2]);
		checkdata(fd, START);
		puts("remounted file retains all four redirtied pages");
		return 0;
	}
	if (argc != 4 || getpagesize() != 4096)
		errx(1, "usage: snapshot file raw-disk data-sector");

	alarm(150);
	off = strtonum(argv[3], 0, 32767 - BLOCK / 512, &why) * 512;
	if (why != NULL)
		errx(1, "invalid sector: %s", why);
	if ((fd = open(argv[1], O_RDWR)) == -1 ||
	    (raw = open(argv[2], O_RDONLY)) == -1)
		err(1, "open");
	map = mmap(NULL, BLOCK, PROT_READ | PROT_WRITE, MAP_SHARED, fd, START);
	if (map == MAP_FAILED)
		err(1, "mmap");
	if (pread(raw, disk, BLOCK, off) != BLOCK || memcmp(map, disk, BLOCK))
		errx(1, "fixture block is not contiguous");

	/* No fork or VM inheritance can delay release of a held request. */
	if (pipe(notify) == -1 || pipe(start) == -1 || (flusher = fork()) == -1)
		err(1, "start fsync");
	if (flusher == 0) {
		close(notify[0]);
		close(notify[1]);
		close(start[1]);
		recvbyte(start[0]);
		_exit(fsync(fd) == -1);
	}

	close(start[0]);
	if ((writer = fork()) == -1)
		err(1, "start writer");
	if (writer == 0) {
		close(notify[0]);
		close(start[1]);
		for (i = 0; i < BLOCK; i++)
			map[i] = 0x41 + i / 4096;
		sendbyte(notify[1]);
		recvbyte(3);	/* The target holds the first data write. */
		sendbyte(notify[1]);
		for (i = 0; i < BLOCK; i++)
			map[i] = 0x71 + i / 4096;
		sendbyte(notify[1]);
		_exit(0);
	}

	close(notify[1]);
	recvbyte(notify[0]);
	sendbyte(start[1]);
	close(start[1]);
	recvbyte(notify[0]);
	waitstore(writer, notify[0]);
	sendbyte(4);		/* Allow the target to commit the first image. */
	recvbyte(notify[0]);
	reap(writer);
	reap(flusher);

	if (fsync(fd) == -1)
		err(1, "second fsync");
	checkdata(raw, off);
	puts("second fsync persisted all four redirtied pages");
	return 0;
}
