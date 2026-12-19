/*
 * 1.86: nfsrv_rename() leaked the source lookup (pathname buffer, vnode
 * references) when the second half of the request failed to decode.
 *
 * usage: s2_86 EXPORTDIR NAME N     (as root on the server; NAME exists in EXPORTDIR)
 *
 * Sends N NFSv3 RENAME calls over one TCP connection to nfsd, from a reserved
 * port: valid source handle and name, then a target "handle" of 16 bytes
 * (NFSX_V3FH is 28), which fails the decode after the source namei() has
 * succeeded.  The caller compares the namei pool before and after.
 */
#include "s2_rpc.h"

int
main(int argc, char **argv)
{
	struct rbuf r;
	fhandle_t fh;
	unsigned char rep[512];
	int s, i, n, sent = 0;
	ssize_t got, total = 0;

	if (argc != 4)
		errx(1, "usage: s2_86 EXPORTDIR NAME N");
	n = atoi(argv[3]);
	if (getfh(argv[1], &fh) == -1)
		err(1, "getfh %s", argv[1]);
	if ((s = sock_to(SOCK_STREAM, 2049, 1, 500)) == -1) {
		s1chk("1.86", "SKIP", "no connection to nfsd: %s", strerror(errno));
		return 0;
	}
	for (i = 0; i < n; i++) {
		rcall(&r, 1, 0x53860000 + i, 3, 14, 1);	/* RENAME */
		rputopq(&r, &fh, sizeof fh);		/* from.dir */
		rputopq(&r, argv[2], strlen(argv[2]));	/* from.name */
		rputopq(&r, "0123456789abcdef", 16);	/* to.dir: wrong size */
		rputopq(&r, "x", 1);			/* to.name */
		rmark(&r, 1);
		if (write(s, r.b, r.n) != (ssize_t)r.n)
			break;
		sent++;
		/* drain replies as they come so that nfsd never blocks */
		while ((got = recv(s, rep, sizeof rep, MSG_DONTWAIT)) > 0)
			total += got;
	}
	/* let nfsd finish, then count what came back */
	while ((got = read(s, rep, sizeof rep)) > 0)
		total += got;
	s1info("sent %d RENAME calls, %zd bytes of replies", sent, total);
	if (sent != n)
		s1chk("1.86", "SKIP", "only %d of %d calls could be sent (%s)",
		    sent, n, strerror(errno));
	close(s);
	return 0;
}
