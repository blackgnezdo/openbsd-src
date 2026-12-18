/*
 * 1.142: encrypted vnd, short read of the backing file.
 *
 * usage: s1_142 BACKING_FILE
 *
 * BACKING_FILE (1M) is configured as vnd0 with a key.  It is then truncated
 * to 512k and a 512k read at offset 256k is made from /dev/rvnd0c into a
 * buffer pre-filled with 0xaa.  The read returns the 256k that exist.  The
 * 64k chunk that was requested beyond the end of the file got no data.
 *   stock: vndstrategy() decrypts the whole bcount of that chunk, so the
 *          untouched part of the caller's buffer is scrambled
 *   patched: only done = bcount - resid bytes are decrypted
 */
#include "s1_common.h"

#define FILL	0xaa

int
main(int argc, char **argv)
{
	unsigned char key[32], *buf;
	size_t want = 512 * 1024, bad = 0, first = 0;
	ssize_t n;
	int fd, e, i, rfd, tail = 0;
	const size_t chunk = 64 * 1024;

	if (argc != 2)
		errx(1, "usage: s1_142 BACKING");
	for (i = 0; i < (int)sizeof key; i++)
		key[i] = i * 7 + 3;
	if ((fd = open(argv[1], O_RDWR)) == -1) {
		s1chk("1.142", "SKIP", "open: %s", strerror(errno));
		return 0;
	}
	if ((e = s1_vnd_set(0, argv[1], key, sizeof key)) != 0) {
		s1chk("1.142", "SKIP", "VNDIOCSET with a key: %s", strerror(e));
		return 0;
	}
	if (ftruncate(fd, 512 * 1024) == -1) {
		s1_vnd_clr(0);
		s1chk("1.142", "SKIP", "ftruncate: %s", strerror(errno));
		return 0;
	}
	if ((rfd = open("/dev/rvnd0c", O_RDONLY)) == -1) {
		s1_vnd_clr(0);
		s1chk("1.142", "SKIP", "open rvnd0c: %s", strerror(errno));
		return 0;
	}
	if ((buf = malloc(want)) == NULL)
		err(1, "malloc");
	memset(buf, FILL, want);
	n = pread(rfd, buf, want, 256 * 1024);
	e = errno;
	/* bytes the read did not return must still be FILL */
	if (n < 0)
		n = 0;
	for (i = n; i < (int)want; i++)
		if (buf[i] != FILL) {
			if (bad++ == 0)
				first = i;
			if ((size_t)i < n + chunk)
				tail++;
		}
	close(rfd);
	s1_vnd_clr(0);
	s1info("pread returned %zd (errno %d), %zu bytes after it were modified (first at %zu, %d in the first 64k)",
	    n, n < (ssize_t)want ? e : 0, bad, first, tail);
	if (n != 256 * 1024)
		s1chk("1.142", "SKIP", "short read returned %zd bytes, expected 262144", n);
	else if (bad > 0)
		s1chk("1.142", "BUG", "%zu bytes past the returned count were scrambled (first at +%zu)",
		    bad, first - n);
	else
		s1chk("1.142", "OK", "bytes past the returned count are untouched");
	return 0;
}
