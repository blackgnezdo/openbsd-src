/*
 * 1.149: nfsrv_zapsock() did not free ns_frag, the fragments of a record
 * still being assembled.
 *
 * usage: s2_149 N [frag|full]
 *
 * frag (default): N times connect to nfsd over TCP, send a record mark with
 * the last fragment bit clear (length 100) and 100 bytes, close.
 * full (control): the same, but the data is one complete NULL call (last
 * fragment bit set), so nothing is left in ns_frag; the caller subtracts the
 * mbufs this leaves (sockets nfsd has not zapped yet, reply chains) from the
 * count of the frag run.  The caller compares the number of mbufs in use
 * before and after.
 */
#include "s2_rpc.h"

int
main(int argc, char **argv)
{
	struct rbuf r;
	int i, n, s, ok = 0, full = 0;

	if (argc < 2 || argc > 3 || (argc == 3 && strcmp(argv[2], "frag") != 0 &&
	    strcmp(argv[2], "full") != 0))
		errx(1, "usage: s2_149 N [frag|full]");
	n = atoi(argv[1]);
	full = argc == 3 && strcmp(argv[2], "full") == 0;
	memset(&r, 0, sizeof r);
	if (full) {
		rcall(&r, 1, 0x53149000, 3, 0, 0);	/* NULL: no port check */
		rmark(&r, 1);
	} else {
		r.b[3] = 100;		/* not the last fragment, 100 bytes */
		memset(r.b + 4, 0x42, 100);
		r.n = 104;
	}
	for (i = 0; i < n; i++) {
		if ((s = sock_to(SOCK_STREAM, 2049, 0, 200)) == -1)
			continue;
		if (write(s, r.b, r.n) == (ssize_t)r.n)
			ok++;
		usleep(2000);		/* let nfsd build the fragment chain */
		close(s);
	}
	s1info("%d of %d connections sent a %s", ok, n,
	    full ? "complete NULL call" : "non-final fragment");
	if (ok < n / 2)
		s1chk("1.149", "SKIP", "only %d of %d connections worked", ok, n);
	return 0;
}
