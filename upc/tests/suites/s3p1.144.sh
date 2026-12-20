# 1.144: DIOCRLDINFO must return the error of a failed label read (soft NFS mount, read fails).
# The vnd (vnd1) is configured over a file on a loopback NFS mount.  progs/s3_144
# stalls the NFS server with pf for a few seconds, so that the NFS client and
# the vnd code above it sleep in the kernel (see s3lib.sh nfsvnd_up and
# progs/s3_pf.h).  A panic or hang on S0 is the BUG outcome (no S1CHK line).
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
. /root/upc/s3lib.sh
say "BEGIN s3p1.144"
info
buildprogs

c1144() {
	nfsvnd_up -s -x 2 || { v 1.144 SKIP "setup: $_nvwhy"; nfsvnd_down; return; }
	echo "INFO $(mount | grep " on $N1 ")"
	s3_144 1
	nfsvnd_down
}
chk 1.144 c1144
pfoff
sync
finish
