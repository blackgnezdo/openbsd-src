/*
 * 1.147 (with the fixup 4ade3af6541): requests that nfsd drops must not stay
 * in progress in the duplicate request cache.
 *
 * usage: s2_147 EXPORTDIR N
 *
 * nfsd drops every call but NULL that comes from an unprivileged source port
 * (nfssvc_checknam).  The duplicate cache holds 2048 entries and the patched
 * recycler only takes finished ones, so without the fixup N > 2048 dropped
 * calls with distinct xids use up the cache and nfsd stops answering over UDP.
 *   1. control: a v3 GETATTR of the export root from a reserved port over
 *      UDP is answered (else SKIP)
 *   2. N GETATTR calls from an unprivileged UDP port, distinct xids
 *   3. the same GETATTR from a reserved port again: answered = OK,
 *      silence (two tries) = BUG
 * Stock recycles the leftover entries (it never held them), so S0 is OK as
 * well; the check guards the fixup, it does not separate S0 from S1.
 */
#include "s2_rpc.h"

static int
probe(const void *fh, size_t fhlen, unsigned int xid)
{
	struct rbuf r;
	unsigned char rep[512];
	unsigned int st;
	int s, tries;
	ssize_t n;

	for (tries = 0; tries < 2; tries++) {
		if ((s = sock_to(SOCK_DGRAM, 2049, 1, 1500)) == -1)
			return -1;
		rcall(&r, 0, xid + tries, 3, 1, 1);	/* GETATTR */
		rputopq(&r, fh, fhlen);
		if (write(s, r.b, r.n) != (ssize_t)r.n) {
			close(s);
			return -1;
		}
		n = read(s, rep, sizeof rep);
		close(s);
		if (n > 0 && rparse(rep, n, xid + tries, &st) == 0 && st == 0)
			return 1;
	}
	return 0;
}

int
main(int argc, char **argv)
{
	struct rbuf r;
	fhandle_t fh;
	int s, i, n, c;

	if (argc != 3)
		errx(1, "usage: s2_147 EXPORTDIR N");
	n = atoi(argv[2]);
	if (getfh(argv[1], &fh) == -1)
		err(1, "getfh %s", argv[1]);
	c = probe(&fh, sizeof fh, 0x53147000);
	if (c != 1) {
		s1chk("1.147", "SKIP", "control GETATTR over UDP from a reserved port failed (%d)", c);
		return 0;
	}
	if ((s = sock_to(SOCK_DGRAM, 2049, 0, 100)) == -1) {
		s1chk("1.147", "SKIP", "no UDP socket: %s", strerror(errno));
		return 0;
	}
	for (i = 0; i < n; i++) {
		rcall(&r, 0, 0x53147100 + i, 3, 1, 1);
		rputopq(&r, &fh, sizeof fh);
		(void)write(s, r.b, r.n);
		if (i % 50 == 49)
			usleep(10000);	/* keep the socket buffer from overflowing */
	}
	close(s);
	sleep(2);
	c = probe(&fh, sizeof fh, 0x53147800);
	s1info("probe after %d dropped calls: %d", n, c);
	if (c == 1)
		s1chk("1.147", "OK", "nfsd still answers after %d calls dropped for their source port", n);
	else if (c == 0)
		s1chk("1.147", "BUG", "nfsd stopped answering over UDP after %d calls dropped for their source port (cache full of in-progress entries)", n);
	else
		s1chk("1.147", "SKIP", "probe failed");
	return 0;
}
