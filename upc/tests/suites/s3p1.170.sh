# 1.170: rename whose source vanishes at the final relookup leaked the locked
# parent directory.  progs/s3_170 races rename, create and unlink of the same
# two names in four directories of an FFS mounted -o sync for S3LOOP seconds
# (default 60).  Stuck processes (cannot be killed) after 30 s grace are the
# BUG outcome; the suite then does not unmount.  Probabilistic: OK on S0 means
# the window was not hit.
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
. /root/upc/s3lib.sh
say "BEGIN s3p1.170"
info
buildprogs
: ${S3LOOP:=60}

c1170() {
	s1_clean
	dd if=/dev/zero of=$IMGD/r170.img bs=1m count=16 2>/dev/null &&
	vnconfig vnd0 $IMGD/r170.img && lbl vnd0 "" &&
	newfs -q -O 1 /dev/rvnd0a >/dev/null &&
	mount -o sync /dev/vnd0a $VM || { v 1.170 SKIP "setup failed"; plain_down; return; }
	s3_170 $VM $S3LOOP
}
chk 1.170 c1170
case "$_l" in
*"1.170 BUG"*)	say "1.170: leaving $VM mounted (directory lock leaked)" ;;
*)		plain_down ;;
esac
sync
finish
