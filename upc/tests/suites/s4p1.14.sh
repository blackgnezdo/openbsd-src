# 1.14: a mount whose VFS_ROOT fails must be undone and reported.
# VFS_ROOT of an FFS fails only if ffs_vget(ROOTINO) does: with the short-read
# check of 1.164 (in S1, not in S0) when the root inode block was read short.
# So this check is meaningful on S1 only: S1 OK, S0 prints SKIP ("mount
# succeeded").  Not a BUG/OK pair; the stock 1.14 behaviour (mount published
# before VFS_ROOT, checkdirs panic "mount: lost mount" with a process cwd on
# the covered directory) cannot be reached without a kernel that has 1.164 but
# not 1.14.  May panic either kernel (that is a finding: send the log).
# Image: empty FFS on vnd0 over a file.
#   control: backing file cut in the middle of inode block 1 (the root inode,
#            number 2, is in block 0, complete): read-only mount must work
#   test:    cut in the middle of inode block 0: the root inode is in the
#            first half, the block read is short; progs/s4_14 mounts with a
#            child process whose cwd is on the mount point.
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
. /root/upc/s3lib.sh
. /root/upc/s4lib.sh
say "BEGIN s4p1.14"
info
buildprogs

c114() {
	short_img 8 -O 1 -b 8192 -f 1024 || { v 1.14 SKIP "filesystem setup"; plain_down; return; }
	s4_164 cut /dev/rvnd0a $IMGD/short.img 1 1.14 > /tmp/c14.cut1 2>&1
	cat /tmp/c14.cut1
	grep -q '^PREP ' /tmp/c14.cut1 || { plain_down; return; }
	mount -r /dev/vnd0a $VM || { v 1.14 SKIP "control: read-only mount with the cut after the root inode block failed"; plain_down; return; }
	umount $VM || { v 1.14 SKIP "control: umount"; plain_down; return; }
	s4_164 cut /dev/rvnd0a $IMGD/short.img 0 1.14 > /tmp/c14.cut0 2>&1
	cat /tmp/c14.cut0
	grep -q '^PREP ' /tmp/c14.cut0 || { plain_down; return; }
	s4_14 $VM /dev/vnd0a
	plain_down
}
chk 1.14 c114
sync
finish
