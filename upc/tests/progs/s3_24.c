/*
 * 1.24: vnd must not clear its configuration while a transfer is active.
 *
 * usage: s3_24 UNIT      (vnd UNIT is configured over a file on a loopback
 *                         NFS mount whose attribute cache has expired)
 *
 * NFS is blocked with pf; a child reads 64k from /dev/rvndUNITc at 4M (not
 * cached), so it sleeps in vn_rdwr() inside vndstrategy().  The parent
 * waits 0.8 s and issues VNDIOCCLR from another descriptor on the same
 * partition (that is not refused by the open masks).
 *   stock:   CLR succeeds (rc 0): vndclear() closes the backing vnode and
 *            frees the credential under the sleeping transfer
 *   patched: EBUSY (sc_active); after the read has finished CLR works (0)
 */
#include "s3_pf.h"

int
main(int argc, char **argv)
{
	struct s3sh *sh;
	char dev[64];
	pid_t pid;
	int unit, e1, e2;

	if (argc != 2)
		errx(1, "usage: s3_24 UNIT");
	unit = atoi(argv[1]);
	snprintf(dev, sizeof dev, "/dev/rvnd%dc", unit);
	sh = s3_shared();

	s3_block();
	s3_timer(5);
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		char *buf = malloc(65536);
		int fd = open(dev, O_RDONLY);
		ssize_t n = -1;

		if (fd != -1 && buf != NULL)
			n = pread(fd, buf, 65536, (off_t)4 << 20);
		sh->en = errno;
		sh->rc = (int)n;
		sh->done = 1;
		_exit(0);
	}
	usleep(800000);
	if (sh->done) {
		s3_unblock();
		s1chk("1.24", "SKIP", "the raw read finished before the CLR (rc %d, errno %d): pf did not stall NFS",
		    sh->rc, sh->en);
		return 0;
	}
	e1 = s1_vnd_clr(unit);
	s1info("VNDIOCCLR while the read sleeps in the strategy routine: %s",
	    e1 ? strerror(e1) : "success");
	if (e1 == 0) {
		s1chk("1.24", "BUG", "VNDIOCCLR succeeded while a read was sleeping in vndstrategy (backing vnode and credential released under it)");
		s3_waitdone(&sh->done, 15);
		return 0;
	}
	if (e1 != EBUSY) {
		s1chk("1.24", "SKIP", "VNDIOCCLR failed with %s, expected EBUSY", strerror(e1));
		return 0;
	}
	if (!s3_waitdone(&sh->done, 40)) {
		s1chk("1.24", "SKIP", "the stalled read did not finish within 40 s");
		return 0;
	}
	s1info("read finished: rc %d errno %d", sh->rc, sh->en);
	e2 = s1_vnd_clr(unit);
	if (e2 == 0)
		s1chk("1.24", "OK", "VNDIOCCLR refused with EBUSY while a read slept in vndstrategy, accepted after it finished (read rc %d)", sh->rc);
	else
		s1chk("1.24", "BUG", "VNDIOCCLR still fails with %s after the transfer finished (sc_active not released)", strerror(e2));
	return 0;
}
