/*
 * 1.83: nfsrv_create() leaked the locked leaf vnode of a GUARDED create of
 * an existing name.
 *
 * usage: s1_nfs83 EXPORTDIR NAME      (run as root on the server)
 *
 * The OpenBSD client looks the name up first and never sends CREATE for an
 * existing file, so the request is made by hand: an NFSv3 CREATE (how =
 * GUARDED) over TCP to nfsd on 127.0.0.1:2049, AUTH_UNIX uid 0, directory
 * file handle from getfh(2) of EXPORTDIR.  The server must answer
 * NFS3ERR_EXIST (17) on both kernels.  The check is made by the caller:
 * after this, unmounting the exported filesystem must work.
 *   stock: the leaf is left locked and referenced, umount says EBUSY
 *   patched: umount succeeds
 * Prints "INFO nfs3 create status N" and, on a usable reply, exits 0.
 */
#include "s1_common.h"
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <rpc/rpc.h>
#include <sys/mount.h>

static unsigned char msg[1024];
static size_t mlen;

static void
put32(unsigned int v)
{
	msg[mlen++] = v >> 24;
	msg[mlen++] = v >> 16;
	msg[mlen++] = v >> 8;
	msg[mlen++] = v;
}

static void
putopaque(const void *p, size_t len)
{
	put32(len);
	memcpy(msg + mlen, p, len);
	mlen += len;
	while (mlen % 4)
		msg[mlen++] = 0;
}

static unsigned int
get32(const unsigned char *p)
{
	return p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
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

int
main(int argc, char **argv)
{
	struct sockaddr_in sin;
	struct timeval tv = { 10, 0 };
	fhandle_t fh;
	unsigned char rep[512];
	unsigned int xid = 0x53310083, len, stat, vlen;
	int s;

	if (argc != 3)
		errx(1, "usage: s1_nfs83 EXPORTDIR NAME");
	if (getfh(argv[1], &fh) == -1)
		err(1, "getfh %s", argv[1]);
	mlen = 4;			/* record mark, filled in below */
	put32(xid);
	put32(0);			/* CALL */
	put32(2);			/* rpc version */
	put32(100003);			/* nfs */
	put32(3);			/* v3 */
	put32(8);			/* CREATE */
	put32(1);			/* AUTH_UNIX */
	put32(20);			/* body length */
	put32(1);			/* stamp */
	put32(0);			/* machine name */
	put32(0);			/* uid */
	put32(0);			/* gid */
	put32(0);			/* gids */
	put32(0);			/* verifier AUTH_NULL */
	put32(0);
	putopaque(&fh, sizeof fh);	/* where.dir */
	putopaque(argv[2], strlen(argv[2]));	/* where.name */
	put32(1);			/* GUARDED */
	put32(0); put32(0); put32(0); put32(0); put32(0); put32(0); /* sattr3 */
	len = mlen - 4;
	msg[0] = 0x80 | (len >> 24);
	msg[1] = len >> 16;
	msg[2] = len >> 8;
	msg[3] = len;

	if ((s = socket(AF_INET, SOCK_STREAM, 0)) == -1)
		err(1, "socket");
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	/*
	 * nfsd drops every request but NULL from an unprivileged source port
	 * without a reply (nfssvc_checknam); S1 got "no reply from nfsd".
	 */
	if (bindresvport(s, NULL) == -1)
		err(1, "bindresvport");
	memset(&sin, 0, sizeof sin);
	sin.sin_len = sizeof sin;
	sin.sin_family = AF_INET;
	sin.sin_port = htons(2049);
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (connect(s, (struct sockaddr *)&sin, sizeof sin) == -1)
		err(1, "connect nfsd");
	if (write(s, msg, mlen) != (ssize_t)mlen)
		err(1, "write");
	if (readn(s, rep, 4) == -1)
		errx(1, "no reply from nfsd");
	len = get32(rep) & 0x7fffffff;
	if (len < 28 || len > sizeof rep || readn(s, rep, len) == -1)
		errx(1, "bad reply length %u", len);
	if (get32(rep) != xid || get32(rep + 4) != 1 || get32(rep + 8) != 0)
		errx(1, "rpc reply not accepted (xid %x type %u stat %u)",
		    get32(rep), get32(rep + 4), get32(rep + 8));
	vlen = get32(rep + 16);
	if (get32(rep + 20 + ((vlen + 3) & ~3u)) != 0)
		errx(1, "rpc accept status %u",
		    get32(rep + 20 + ((vlen + 3) & ~3u)));
	stat = get32(rep + 24 + ((vlen + 3) & ~3u));
	printf("INFO nfs3 create status %u\n", stat);
	close(s);
	return 0;
}
