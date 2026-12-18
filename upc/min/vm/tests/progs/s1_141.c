/*
 * 1.141: vnd recursion check.
 *
 * usage: s1_141 NESTED_FILE VNDBLK CONTROL_FILE
 *   NESTED_FILE  a file on a filesystem that lives on /dev/vnd0
 *   VNDBLK       /dev/vnd0c (the block device of the vnd under that fs)
 *   CONTROL_FILE a plain file on a non-vnd filesystem
 *
 * vnd1 on NESTED_FILE and vnd2 on VNDBLK must fail with EINVAL; the control
 * (vnd3 on CONTROL_FILE) must work.
 *   stock: the va_fsid/major comparison never fires: both succeed
 */
#include "s1_common.h"

int
main(int argc, char **argv)
{
	int en, eb, ec;

	if (argc != 4)
		errx(1, "usage: s1_141 NESTED VNDBLK CONTROL");
	en = s1_vnd_set(1, argv[1], NULL, 0);
	if (en == 0)
		s1_vnd_clr(1);
	eb = s1_vnd_set(2, argv[2], NULL, 0);
	if (eb == 0)
		s1_vnd_clr(2);
	ec = s1_vnd_set(3, argv[3], NULL, 0);
	if (ec == 0)
		s1_vnd_clr(3);
	s1info("vnd on a file in a vnd-backed fs: %s; vnd on the vnd block device: %s; control: %s",
	    en ? strerror(en) : "configured", eb ? strerror(eb) : "configured",
	    ec ? strerror(ec) : "configured");
	if (ec != 0)
		s1chk("1.141", "BUG", "control vnd on a plain file failed: %s (false positive)",
		    strerror(ec));
	else if (en == 0 || eb == 0)
		s1chk("1.141", "BUG", "vnd on a vnd was accepted (file in vnd fs: %s, vnd block device: %s)",
		    en ? "refused" : "accepted", eb ? "refused" : "accepted");
	else if (en == EINVAL && eb == EINVAL)
		s1chk("1.141", "OK", "vnd on a vnd refused with EINVAL, plain file accepted");
	else
		s1chk("1.141", "SKIP", "unexpected errors: nested %s, block device %s",
		    strerror(en), strerror(eb));
	return 0;
}
