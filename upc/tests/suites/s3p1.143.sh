# 1.143: VNDIOCGET must retain the vnode and the configured name across its sleeping VOP_GETATTR.
# The vnd (vnd1) is configured over a file on a loopback NFS mount.  progs/s3_143
# stalls the NFS server with pf for a few seconds, so that the NFS client and
# the vnd code above it sleep in the kernel (see s3lib.sh nfsvnd_up and
# progs/s3_pf.h).  A panic or hang on S0 is the BUG outcome (no S1CHK line).
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
. /root/upc/s3lib.sh
say "BEGIN s3p1.143"
info
buildprogs

c1143() {
	nfsvnd_up  || { v 1.143 SKIP "setup: $_nvwhy"; nfsvnd_down; return; }
	echo "INFO $(mount | grep " on $N1 ")"
	s3_143 1 $N1/img
	nfsvnd_down
}
chk 1.143 c1143
pfoff
sync
finish
