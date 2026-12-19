/*
 * 1.149: nfsrv_zapsock() did not free ns_frag, the fragments of a record
 * still being assembled.
 *
 * usage: s2_149 N
 *
 * N times: connect to nfsd over TCP, send a record mark with the last
 * fragment bit clear (length 100) and 100 bytes, close.  The caller compares
 * the number of mbufs in use before and after.
 */
#include "s2_rpc.h"

int
main(int argc, char **argv)
{
	struct rbuf r;
	int i, n, s, ok = 0;

	if (argc != 2)
		errx(1, "usage: s2_149 N");
	n = atoi(argv[1]);
	memset(&r, 0, sizeof r);
	r.b[3] = 100;			/* not the last fragment, 100 bytes */
	memset(r.b + 4, 0x42, 100);
	r.n = 104;
	for (i = 0; i < n; i++) {
		if ((s = sock_to(SOCK_STREAM, 2049, 0, 200)) == -1)
			continue;
		if (write(s, r.b, r.n) == (ssize_t)r.n)
			ok++;
		usleep(2000);		/* let nfsd build the fragment chain */
		close(s);
	}
	s1info("%d of %d connections sent a non-final fragment", ok, n);
	if (ok < n / 2)
		s1chk("1.149", "SKIP", "only %d of %d connections worked", ok, n);
	return 0;
}
