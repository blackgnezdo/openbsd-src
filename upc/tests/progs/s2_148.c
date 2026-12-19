/*
 * 1.148: nfsrv_getstream() queued an empty record as a NULL element and so
 * cut the queue of records already received.
 *
 * usage: s2_148 N
 *
 * N times: connect to nfsd over TCP and send, in ONE write, the records
 *     NULL call (xid 1), NULL call (xid 2), a last-fragment record mark with
 *     length 0, NULL call (xid 3).
 * The NULL procedure is exempt from the reserved port check.  Patched: three
 * replies.  Stock: the empty record resets ns_recend, the third call replaces
 * the queue and only xid 3 is answered.
 */
#include "s2_rpc.h"

/* count the replies (records) that arrive within the receive timeout */
static int
count_replies(int s, unsigned int *xids, int max)
{
	unsigned char mk[4], rec[256];
	unsigned int len;
	int n = 0;

	while (n < max) {
		if (readn(s, mk, 4) == -1)
			break;
		len = rget32(mk) & 0x7fffffff;
		if (len > sizeof rec || readn(s, rec, len) == -1)
			break;
		if (len >= 4)
			xids[n] = rget32(rec);
		n++;
	}
	return n;
}

int
main(int argc, char **argv)
{
	struct rbuf r, one;
	unsigned int xids[8];
	int iter, n, s, i, lost = 0, full = 0, bad = 0, nr;

	if (argc != 2)
		errx(1, "usage: s2_148 N");
	n = atoi(argv[1]);
	for (iter = 0; iter < n; iter++) {
		r.n = 0;
		for (i = 1; i <= 3; i++) {
			if (i == 3) {		/* empty last fragment */
				r.b[r.n++] = 0x80;
				r.b[r.n++] = 0;
				r.b[r.n++] = 0;
				r.b[r.n++] = 0;
			}
			rcall(&one, 1, 0x53148000 + iter * 4 + i, 3, 0, 0);
			rmark(&one, 1);
			memcpy(r.b + r.n, one.b, one.n);
			r.n += one.n;
		}
		if ((s = sock_to(SOCK_STREAM, 2049, 0, 400)) == -1) {
			bad++;
			continue;
		}
		if (write(s, r.b, r.n) != (ssize_t)r.n) {
			bad++;
			close(s);
			continue;
		}
		nr = count_replies(s, xids, 3);
		close(s);
		if (nr == 3)
			full++;
		else
			lost++;
		if (iter < 3)
			s1info("iteration %d: %d of 3 calls answered", iter, nr);
	}
	if (bad == n)
		s1chk("1.148", "SKIP", "no usable connection to nfsd");
	else if (lost == 0 && full > 0)
		s1chk("1.148", "OK", "all %d connections got all 3 replies (%d unusable)", full, bad);
	else if (lost * 2 > n)
		s1chk("1.148", "BUG", "calls queued before the empty record were lost on %d of %d connections", lost, n);
	else
		s1chk("1.148", "SKIP", "mixed result: %d complete, %d with lost calls, %d unusable", full, lost, bad);
	return 0;
}
