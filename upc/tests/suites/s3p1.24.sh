# 1.24: VNDIOCCLR must be refused while a transfer is active (raw read asleep in vndstrategy).
# The vnd (vnd1) is configured over a file on a loopback NFS mount.  progs/s3_24
# stalls the NFS server with pf for a few seconds, so that the NFS client and
# the vnd code above it sleep in the kernel (see s3lib.sh nfsvnd_up and
# progs/s3_pf.h).  A panic or hang on S0 is the BUG outcome (no S1CHK line).
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
. /root/upc/s3lib.sh
say "BEGIN s3p1.24"
info
buildprogs

c124() {
	nfsvnd_up  || { v 1.24 SKIP "setup: $_nvwhy"; nfsvnd_down; return; }
	echo "INFO $(mount | grep " on $N1 ")"
	s3_24 1
	nfsvnd_down
}
chk 1.24 c124
pfoff
sync
finish
