# 1.164: ffs_vget() must fail with EIO when the inode block was read short
# without an error.  May panic S0 (inode built from stale buffer contents:
# that panic is the BUG outcome, no S1CHK line).
# The image is an empty FFS on vnd0 over a file; the backing file is cut in the
# middle of inode block 1 of group 0 (progs/s4_164 cut), the filesystem is
# mounted read-only, and fhstat() with a hand-made handle for an inode of the
# lost half goes straight to ffs_vget() (no directory lookup needed).
#   stock:   the handle is stale (ESTALE) after the inode was built from stale data
#   patched: EIO
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
. /root/upc/s3lib.sh
. /root/upc/s4lib.sh
say "BEGIN s4p1.164"
info
buildprogs

c1164() {
	short_img 8 -O 1 -b 8192 -f 1024 || { v 1.164 SKIP "filesystem setup"; plain_down; return; }
	s4_164 cut /dev/rvnd0a $IMGD/short.img 1 > /tmp/c164.cut 2>&1
	cat /tmp/c164.cut
	_ino=$(sed -n 's/^PREP ino=\([0-9][0-9]*\).*/\1/p' /tmp/c164.cut | head -1)
	[ -n "$_ino" ] || { plain_down; return; }
	mount -r /dev/vnd0a $VM || { v 1.164 SKIP "read-only mount of the cut image"; plain_down; return; }
	s4_164 test $VM $_ino
	plain_down
}
chk 1.164 c1164
sync
finish
