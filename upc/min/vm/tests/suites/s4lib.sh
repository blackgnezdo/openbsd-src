# Sourced by the S4 suites after /root/upc/lib.sh, s1lib.sh and s2lib.sh.
# Plain /bin/sh (ksh).  Only new functions; the S1-S3 libraries are unchanged.
# (s3lib.sh is sourced too: plain_fs, plain_down.)

# short_img MB NEWFS_OPTS...: an empty FFS on vnd0 over $IMGD/short.img (the
# backing file lives on the guest root filesystem), NOT mounted.  The suites
# fill it, unmount it, cut the backing file short with the progs/s4_* helpers
# and mount it read-only (nothing may write to the cut image: a write would
# make the backing file longer again).
short_img() {
	_mb=$1; shift
	s1_clean
	dd if=/dev/zero of=$IMGD/short.img bs=1m count=$_mb 2>/dev/null &&
	vnconfig vnd0 $IMGD/short.img &&
	lbl vnd0 "" &&
	newfs -q "$@" /dev/rvnd0a >/dev/null
}
