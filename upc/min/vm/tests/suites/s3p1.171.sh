# 1.171: link(2) of a source vnode reclaimed while link waited for its lock.
# progs/s3_171 mounts an FFS (sync) and starts four processes that link() and
# unlink() the same four files, forced-unmounts at a random 0.5-4.5 ms, and
# repeats for S3LOOP seconds (default 90).  A panic on S0 (NULL inode in
# ufs_link) is the BUG outcome (no S1CHK line).  Probabilistic: OK on S0
# means the window was not hit.
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
. /root/upc/s3lib.sh
say "BEGIN s3p1.171"
info
buildprogs
: ${S3LOOP:=90}

c1171() {
	s1_clean
	dd if=/dev/zero of=$IMGD/l171.img bs=1m count=16 2>/dev/null &&
	vnconfig vnd0 $IMGD/l171.img && lbl vnd0 "" &&
	newfs -q -O 1 /dev/rvnd0a >/dev/null || { v 1.171 SKIP "setup failed"; plain_down; return; }
	s3_171 /dev/vnd0a $VM $S3LOOP
	plain_down
}
chk 1.171 c1171
sync
finish
