/*
 * 1.07: a failed ftruncate() extension must not leave the VM size changed.
 *
 * usage: s3_07 FILE    FILE is an empty file on an FFS that has no free blocks
 *
 * ftruncate(fd, 8M) fails with ENOSPC (no block for the last byte).  Stock
 * ffs_truncate() had called uvm_vnp_setsize(vp, 8M) before the allocation, so
 * the vnode object believes the file is 8M while the inode says 0.  A
 * mapping of the file then reads a page at 4M without a signal (uvn_io
 * zero-fills it); patched, uvn_io() sees an offset past the VM size and the
 * access gets a signal.
 *   stock:   the page at 4M reads as zero
 *   patched: the child dies of a signal (SIGBUS/SIGSEGV)
 */
#include "s1_common.h"

int
main(int argc, char **argv)
{
	struct stat sb;
	size_t len = 8 << 20;
	volatile char *m;
	pid_t pid;
	int fd, r, e, st;

	if (argc != 2)
		errx(1, "usage: s3_07 FILE");
	if ((fd = open(argv[1], O_RDWR)) == -1) {
		s1chk("1.07", "SKIP", "open: %s", strerror(errno));
		return 0;
	}
	errno = 0;
	r = ftruncate(fd, len);
	e = errno;
	s1info("ftruncate(fd, 8M) -> %d (%s)", r, r ? strerror(e) : "ok");
	if (r == 0) {
		s1chk("1.07", "SKIP", "ftruncate succeeded: the filesystem was not full");
		return 0;
	}
	if (fstat(fd, &sb) == -1 || sb.st_size != 0) {
		s1chk("1.07", "SKIP", "file size is %lld after the failed ftruncate, expected 0",
		    (long long)sb.st_size);
		return 0;
	}
	m = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) {
		s1chk("1.07", "SKIP", "mmap: %s", strerror(errno));
		return 0;
	}
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		volatile char c = m[4 << 20];

		(void)c;
		_exit(0);
	}
	if (waitpid(pid, &st, 0) == -1)
		err(1, "waitpid");
	if (WIFSIGNALED(st)) {
		s1info("reading the page at 4M of the 0 byte file: signal %d", WTERMSIG(st));
		s1chk("1.07", "OK", "ftruncate failed with %s, the file is 0 bytes and a mapping beyond EOF faults (signal %d)",
		    strerror(e), WTERMSIG(st));
	} else {
		s1info("reading the page at 4M of the 0 byte file: exit %d", WEXITSTATUS(st));
		s1chk("1.07", "BUG", "ftruncate failed with %s but the VM object kept the new size: a page 4M into the 0 byte file reads as zero",
		    strerror(e));
	}
	return 0;
}
