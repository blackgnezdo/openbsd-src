/*
 * Shared helpers of the S2 NFS checks: hand-made ONC RPC over a loopback
 * socket to the guest's own nfsd, and a fake NFSv2 server for the client
 * side checks (1.188, 1.203).  Plain OpenBSD C; include only this header.
 */
#include "s1_common.h"
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <rpc/rpc.h>
#include <sys/mount.h>

struct rbuf {
	unsigned char	b[2048];
	size_t		n;
};

static void
rput32(struct rbuf *r, unsigned int v)
{
	r->b[r->n++] = v >> 24;
	r->b[r->n++] = v >> 16;
	r->b[r->n++] = v >> 8;
	r->b[r->n++] = v;
}

static void
rputopq(struct rbuf *r, const void *p, size_t len)
{
	rput32(r, len);
	memcpy(r->b + r->n, p, len);
	r->n += len;
	while (r->n % 4)
		r->b[r->n++] = 0;
}

static unsigned int
rget32(const unsigned char *p)
{
	return (unsigned int)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

/*
 * Start an RPC call to the nfs program.  mark: leave room for a TCP record
 * mark (filled in by rmark).  unixauth: AUTH_UNIX uid 0, else AUTH_NULL.
 */
static void
rcall(struct rbuf *r, int mark, unsigned int xid, unsigned int vers,
    unsigned int proc, int unixauth)
{
	r->n = mark ? 4 : 0;
	rput32(r, xid);
	rput32(r, 0);			/* CALL */
	rput32(r, 2);			/* rpc version */
	rput32(r, 100003);		/* nfs */
	rput32(r, vers);
	rput32(r, proc);
	if (unixauth) {
		rput32(r, 1);		/* AUTH_UNIX */
		rput32(r, 20);		/* body length */
		rput32(r, 1);		/* stamp */
		rput32(r, 0);		/* machine name */
		rput32(r, 0);		/* uid */
		rput32(r, 0);		/* gid */
		rput32(r, 0);		/* gids */
	} else {
		rput32(r, 0);
		rput32(r, 0);
	}
	rput32(r, 0);			/* verifier AUTH_NULL */
	rput32(r, 0);
}

/* fill in the record mark of a TCP message that starts at b[0] */
static void
rmark(struct rbuf *r, int last)
{
	unsigned int len = r->n - 4;

	r->b[0] = (last ? 0x80 : 0) | (len >> 24);
	r->b[1] = len >> 16;
	r->b[2] = len >> 8;
	r->b[3] = len;
}

/*
 * Parse an accepted RPC reply of nfs: 0 and *status (first result word, the
 * nfs status) when it is an accepted reply to xid, else -1.
 */
static int
rparse(const unsigned char *rep, size_t len, unsigned int xid,
    unsigned int *status)
{
	unsigned int vlen;

	if (len < 28 || rget32(rep) != xid || rget32(rep + 4) != 1 ||
	    rget32(rep + 8) != 0)
		return -1;
	vlen = rget32(rep + 16);
	if (len < 28 + ((vlen + 3) & ~3u) ||
	    rget32(rep + 20 + ((vlen + 3) & ~3u)) != 0)
		return -1;
	*status = rget32(rep + 24 + ((vlen + 3) & ~3u));
	return 0;
}

static int
readn(int fd, unsigned char *b, size_t n)
{
	size_t got = 0;
	ssize_t r;

	while (got < n) {
		if ((r = read(fd, b + got, n - got)) <= 0)
			return -1;
		got += r;
	}
	return 0;
}

static void
loopback(struct sockaddr_in *sin, int port)
{
	memset(sin, 0, sizeof *sin);
	sin->sin_len = sizeof *sin;
	sin->sin_family = AF_INET;
	sin->sin_port = htons(port);
	sin->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
}

/* socket to 127.0.0.1:port, resv: from a reserved source port; -1 on error */
static int
sock_to(int type, int port, int resv, int tmo_ms)
{
	struct sockaddr_in sin;
	struct timeval tv;
	int s;

	if ((s = socket(AF_INET, type, 0)) == -1)
		return -1;
	tv.tv_sec = tmo_ms / 1000;
	tv.tv_usec = (tmo_ms % 1000) * 1000;
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	if (resv && bindresvport(s, NULL) == -1) {
		close(s);
		return -1;
	}
	loopback(&sin, port);
	if (connect(s, (struct sockaddr *)&sin, sizeof sin) == -1) {
		close(s);
		return -1;
	}
	return s;
}

/*
 * Fake NFSv2 server on a UDP port of 127.0.0.1, run in a child process.
 * mode 1: every call but NULL is denied (MSG_DENIED, AUTH_ERROR, AUTH_TOOWEAK)
 * mode 2: NULL and GETATTR (of the root) are answered, the rest is denied
 * Returns the port (host order) and the child pid in *pid, or -1.
 */
static int
fake_server(int mode, pid_t *pid)
{
	struct sockaddr_in sin, from;
	socklen_t sl;
	struct rbuf r;
	unsigned char req[1500];
	unsigned int xid, proc;
	ssize_t n;
	int s, port, i;
	static const unsigned int attr[17] = {
		2, 040755, 2, 0, 0, 512, 512, 0, 1, 1, 2,
		1, 0, 1, 0, 1, 0
	};

	if ((s = socket(AF_INET, SOCK_DGRAM, 0)) == -1)
		return -1;
	loopback(&sin, 0);
	if (bind(s, (struct sockaddr *)&sin, sizeof sin) == -1)
		return -1;
	sl = sizeof sin;
	if (getsockname(s, (struct sockaddr *)&sin, &sl) == -1)
		return -1;
	port = ntohs(sin.sin_port);
	if ((*pid = fork()) == -1)
		return -1;
	if (*pid != 0) {
		close(s);
		return port;
	}
	for (;;) {
		sl = sizeof from;
		n = recvfrom(s, req, sizeof req, 0, (struct sockaddr *)&from, &sl);
		if (n < 24)
			continue;
		xid = rget32(req);
		proc = rget32(req + 20);
		r.n = 0;
		rput32(&r, xid);
		rput32(&r, 1);			/* REPLY */
		if (proc == 0 || (mode == 2 && proc == 1)) {
			rput32(&r, 0);		/* MSG_ACCEPTED */
			rput32(&r, 0);		/* verifier */
			rput32(&r, 0);
			rput32(&r, 0);		/* SUCCESS */
			if (proc == 1) {
				rput32(&r, 0);	/* NFS_OK */
				for (i = 0; i < 17; i++)
					rput32(&r, attr[i]);
			}
		} else {
			rput32(&r, 1);		/* MSG_DENIED */
			rput32(&r, 1);		/* AUTH_ERROR */
			rput32(&r, 5);		/* AUTH_TOOWEAK */
		}
		sendto(s, r.b, r.n, 0, (struct sockaddr *)&from, sl);
	}
}

/* mount(2) an NFSv2 UDP file system served by fake_server() on dir */
static int
fake_mount(const char *dir, int port)
{
	struct nfs_args a;
	struct sockaddr_in sin;
	unsigned char fh[32];

	loopback(&sin, port);
	memset(fh, 0x5a, sizeof fh);
	memset(&a, 0, sizeof a);
	a.version = NFS_ARGSVERSION;
	a.addr = (struct sockaddr *)&sin;
	a.addrlen = sizeof sin;
	a.sotype = SOCK_DGRAM;
	a.proto = 0;
	a.fh = fh;
	a.fhsize = sizeof fh;
	a.flags = NFSMNT_SOFT | NFSMNT_TIMEO | NFSMNT_RETRANS;
	a.timeo = 10;
	a.retrans = 2;
	a.hostname = "fake:/x";
	return mount(MOUNT_NFS, dir, 0, &a) == -1 ? errno : 0;
}
