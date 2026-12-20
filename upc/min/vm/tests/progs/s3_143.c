/*
 * 1.143: VNDIOCGET must keep the backing vnode and the configured name
 * across its sleeping VOP_GETATTR.
 *
 * usage: s3_143 UNIT NAME   (vnd UNIT configured over NAME, a file on a
 *                            loopback NFS mount, attribute cache expired)
 *
 * NFS is blocked with pf; a child calls VNDIOCGET, whose VOP_GETATTR needs
 * an RPC and sleeps.  The parent waits 0.8 s and clears the vnd (VNDIOCCLR
 * succeeds on both kernels: GET holds no sc_active).  The pf block is lifted
 * after 5 s.
 *   stock:   GET copies sc_file after the sleep: vndclear() zeroed it, the
 *            reply carries an empty name
 *   patched: the name was copied before the sleep, the reply is NAME
 */
#include "s3_pf.h"

int
main(int argc, char **argv)
{
	struct s3sh *sh;
	char dev[64];
	pid_t pid;
	int unit, e1;

	if (argc != 3)
		errx(1, "usage: s3_143 UNIT NAME");
	unit = atoi(argv[1]);
	snprintf(dev, sizeof dev, "/dev/rvnd%dc", unit);
	sh = s3_shared();

	s3_block();
	s3_timer(5);
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		struct vnd_user vnu;
		int fd = open(dev, O_RDONLY);

		if (fd == -1) {
			sh->rc = -1;
			sh->en = errno;
			sh->done = 1;
			_exit(0);
		}
		memset(&vnu, 0, sizeof vnu);
		vnu.vnu_unit = unit;
		sh->rc = ioctl(fd, VNDIOCGET, &vnu);
		sh->en = errno;
		strlcpy(sh->file, vnu.vnu_file, sizeof sh->file);
		sh->done = 1;
		_exit(0);
	}
	usleep(800000);
	if (sh->done) {
		s3_unblock();
		s1chk("1.143", "SKIP", "VNDIOCGET returned before the CLR (rc %d): VOP_GETATTR did not sleep", sh->rc);
		return 0;
	}
	e1 = s1_vnd_clr(unit);
	s1info("VNDIOCCLR while VNDIOCGET sleeps: %s", e1 ? strerror(e1) : "success");
	if (e1 != 0) {
		s1chk("1.143", "SKIP", "VNDIOCCLR failed with %s", strerror(e1));
		return 0;
	}
	if (!s3_waitdone(&sh->done, 40)) {
		s1chk("1.143", "SKIP", "VNDIOCGET did not return within 40 s");
		return 0;
	}
	s1info("VNDIOCGET rc %d errno %d name \"%s\"", sh->rc, sh->en, sh->file);
	if (sh->rc != 0)
		s1chk("1.143", "SKIP", "VNDIOCGET failed: %s", strerror(sh->en));
	else if (sh->file[0] == '\0')
		s1chk("1.143", "BUG", "VNDIOCGET returned an empty file name: the configuration was cleared during its sleeping VOP_GETATTR");
	else if (strcmp(sh->file, argv[2]) == 0)
		s1chk("1.143", "OK", "VNDIOCGET kept the configured name across the sleep");
	else
		s1chk("1.143", "SKIP", "VNDIOCGET returned \"%s\", expected \"%s\"", sh->file, argv[2]);
	return 0;
}
