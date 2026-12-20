/*
 * 1.144: DIOCRLDINFO / DIOCGPDINFO must return the error of a failed label
 * read (stock ignored it, returned 0 and copied a half-filled label).
 *
 * usage: s3_144 UNIT   (vnd UNIT over a file on a SOFT loopback NFS mount
 *                       -s -x 2 -t 3, attribute cache expired)
 *
 * NFS is blocked with pf for 12 s.  Control: a raw 512 byte read of
 * /dev/rvndUNITc must fail (the soft mount gives up with a timeout), else the
 * label read would not fail either and the line is SKIP.  Then DIOCRLDINFO
 * (and DIOCGPDINFO) on the same descriptor.
 *   stock:   returns 0
 *   patched: returns the I/O error (and the label is left alone)
 */
#include "s3_pf.h"

int
main(int argc, char **argv)
{
	struct disklabel dl;
	char dev[64], buf[512];
	int unit, fd, rc1, e1, rc2, e2;
	ssize_t n;

	if (argc != 2)
		errx(1, "usage: s3_144 UNIT");
	unit = atoi(argv[1]);
	snprintf(dev, sizeof dev, "/dev/rvnd%dc", unit);
	if ((fd = open(dev, O_RDONLY)) == -1) {
		s1chk("1.144", "SKIP", "open %s: %s", dev, strerror(errno));
		return 0;
	}
	s3_block();
	s3_timer(12);
	n = pread(fd, buf, sizeof buf, 0);
	s1info("control read of sector 0 with NFS stalled: %zd (%s)", n,
	    n == -1 ? strerror(errno) : "ok");
	if (n != -1) {
		s3_unblock();
		s1chk("1.144", "SKIP", "the control read succeeded: the soft NFS mount did not fail it");
		return 0;
	}
	memset(&dl, 0, sizeof dl);
	rc1 = ioctl(fd, DIOCRLDINFO, &dl);
	e1 = errno;
	rc2 = ioctl(fd, DIOCGPDINFO, &dl);
	e2 = errno;
	s3_unblock();
	s1info("DIOCRLDINFO -> %d (%s), DIOCGPDINFO -> %d (%s)",
	    rc1, rc1 ? strerror(e1) : "ok", rc2, rc2 ? strerror(e2) : "ok");
	if (rc1 == 0)
		s1chk("1.144", "BUG", "DIOCRLDINFO reported success although reading the label failed (DIOCGPDINFO %s)",
		    rc2 ? strerror(e2) : "also succeeded");
	else
		s1chk("1.144", "OK", "DIOCRLDINFO returned %s for the failed label read (DIOCGPDINFO %s)",
		    strerror(e1), rc2 ? strerror(e2) : "succeeded");
	return 0;
}
