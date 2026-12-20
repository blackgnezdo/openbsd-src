# Sourced by the S3 suites after /root/upc/lib.sh, s1lib.sh and s2lib.sh.
# Plain /bin/sh (ksh).  Only new functions; s1lib.sh and s2lib.sh are
# unchanged.  Same conventions as the S1/S2 suites (v, chk, s1_clean ...).

# plain_fs MB NEWFS_OPTS...: filesystem on vnd0 over a file in $IMGD
# (the root filesystem), mounted on $VM.
plain_fs() {
	_mb=$1; shift
	s1_clean
	dd if=/dev/zero of=$IMGD/plain.img bs=1m count=$_mb 2>/dev/null &&
	vnconfig vnd0 $IMGD/plain.img &&
	lbl vnd0 "" &&
	newfs -q "$@" /dev/rvnd0a >/dev/null &&
	mount /dev/vnd0a $VM
}
plain_down() {
	umount $VM >/dev/null 2>&1 || umount -f $VM >/dev/null 2>&1
	vnconfig -u vnd0 >/dev/null 2>&1
}

# werr_setup2 NEWFS_OPTS...: like werr_setup (S1) but with the newfs options
# given (UFS2 for 1.211).  host FFS on sd1a, vnd0 over a sparse file on it,
# lower filesystem on vnd0a, not mounted.
werr_setup2() {
	s1_clean
	host_up && low_up && newfs -q "$@" /dev/rvnd0a >/dev/null
}

# ------------------------------------------------- stalled NFS under a vnd
# The vnd (vnd1) is configured over a file on a loopback NFS mount.  The
# programs s3_24, s3_143, s3_144 block the NFS traffic with pf
#   block drop quick proto { udp tcp } to port 2049
# themselves (so that the window is closed by the same process, on a timer)
# and let the NFS client sleep in nfs_request().  The vnd strategy routine,
# VNDIOCGET and the label ioctls then sleep inside the kernel for seconds,
# which is what the vnd races need.
#   server FS: vnd0 over $IMGD/srv.img, mounted on $T1, exported
#   client:    $N1 (NFS), file $N1/img of 8M, vnd1 over it
# nfsvnd_up [mount_nfs options]: sets _nvwhy on failure.  The transport is the
# mount_nfs default (UDP); S3NFS="-T" in the environment of the suite or here
# switches to TCP (slower to recover after the pf block, retransmit backoff).
: ${S3NFS:=}
nfsvnd_up() {
	pfctl -d >/dev/null 2>&1
	s1_clean
	nfs_server_fs 24 -b 8192 -f 1024 || { _nvwhy="server filesystem"; return 1; }
	nfs_daemons
	nfs_export $T1 || { _nvwhy="export of $T1"; return 1; }
	mount_nfs -3 -t 3 $S3NFS "$@" 127.0.0.1:$T1 $N1 || { _nvwhy="mount_nfs"; return 1; }
	dd if=/dev/zero of=$N1/img bs=1m count=8 2>/dev/null || { _nvwhy="dd to NFS"; return 1; }
	sync
	# drop the client's cached blocks and attributes
	umount $N1 || { _nvwhy="umount of the NFS mount"; return 1; }
	mount_nfs -3 -t 3 $S3NFS "$@" 127.0.0.1:$T1 $N1 || { _nvwhy="second mount_nfs"; return 1; }
	vnconfig vnd1 $N1/img || { _nvwhy="vnconfig vnd1 over the NFS file"; return 1; }
	# the attribute cache of the file must expire (5 s minimum) so that the
	# next read or GETATTR needs an RPC
	sleep 8
	return 0
}
nfsvnd_down() {
	pfctl -d >/dev/null 2>&1
	vnconfig -u vnd1 >/dev/null 2>&1
	umount -f $N1 >/dev/null 2>&1
	umount $T1 >/dev/null 2>&1
	vnconfig -u vnd0 >/dev/null 2>&1
}

# pfoff: leave pf disabled whatever happened
pfoff() { pfctl -d >/dev/null 2>&1; }

# ------------------------------------------------------------------ memory
# physmem_mb: physical memory in MB
physmem_mb() { echo $(( $(sysctl -n hw.physmem) / 1048576 )); }
