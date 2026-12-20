# S4, checks that cannot panic either kernel (S0 = upstream 409832006bc,
# S1 = S0 + series1): 1.95.  Prints "S1CHK 1.95 OK|BUG|SKIP detail": BUG is
# the stock behaviour the patch fixes, OK the fixed one.  Only harness
# problems call fail.
#
# 1.95: ffs_read() with a short buffer read.  The image is an FFS on vnd0 over
# a file; a file of 5 blocks is written, the filesystem unmounted, and the
# backing file of the vnd truncated after the first 512 bytes of the file's
# block 3.  vndstrategy() passes vn_rdwr()'s residual count on without an
# error, so bread() of that block succeeds with b_resid 7680 and a buffer
# whose tail was never filled.  Mounted read-only, a 100 byte pread() at
# offset 1024 of that block returns 100 bytes of stale buffer on stock and 0
# on the patched kernel.
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
. /root/upc/s3lib.sh
. /root/upc/s4lib.sh
say "BEGIN s4safe"
info
buildprogs

c195() {
	short_img 8 -O 1 -b 8192 -f 1024 || { v 1.95 SKIP "filesystem setup"; plain_down; return; }
	mount /dev/vnd0a $VM || { v 1.95 SKIP "mount"; plain_down; return; }
	s4_95 write $VM/f95
	sync
	umount $VM || { v 1.95 SKIP "umount before cutting"; plain_down; return; }
	s4_95 cut /dev/rvnd0a $IMGD/short.img > /tmp/c95.cut 2>&1
	cat /tmp/c95.cut
	grep -q '^PREP ' /tmp/c95.cut || { plain_down; return; }
	mount -r /dev/vnd0a $VM || { v 1.95 SKIP "read-only mount of the cut image"; plain_down; return; }
	s4_95 read $VM/f95
	plain_down
}
chk 1.95 c195
sync
finish
