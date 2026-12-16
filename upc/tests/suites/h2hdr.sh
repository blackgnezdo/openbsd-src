# Hypothesis test for K2-AH2-growfs: a "newfs_hammer2 -s 1G" over a
# partition that held a grown (4 GB) HAMMER2 leaves the old volume header
# copies at 2 GB, 4 GB, ... in place.  Mount picks the copy with the newest
# transaction id, i.e. a stale one, and follows it into overwritten blocks:
# hammer2_chain_testcheck and EDOM (AH2), or "specified device does not
# match mounted device" (AH1e).
#
# Cases, each from the same grown v1 filesystem:
#   stale:  newfs -V 2 -s 1G over it, then fsck_hammer2 (which zone is
#           "best"?) and mount.  Expected to fail if the hypothesis holds.
#   zeroed: the same, after zeroing the first 64 KB of every 2 GB zone.
#           Expected to mount and verify.
#   full:   newfs -V 2 without -s (rewrites every header).  Expected to
#           mount and verify.
. /root/upc/lib.sh
UPC_FS=hammer2; H2_BULKFREE=0; H2_SAMPLE=0; . $T/fs-hammer2.sh
say "BEGIN h2hdr"
info
d=sd1
R=/dev/r${d}a
printf 'a a\n2048\n\n\nw\nq\n' | disklabel -E $d >/dev/null 2>&1
dd if=/dev/urandom of=/tmp/ref bs=1m count=16 2>/dev/null
zones() {	# the zone lines of fsck_hammer2's volume header list
	fsck_hammer2 -n $R > /tmp/hdr.out 2>&1
	echo "fsck rc=$?"
	sed -n '1,/^freemap/p' /tmp/hdr.out | grep -E 'zone|header' | sed 's/^/  /'
}
zero_zones() {	# the first 64 KB of every 2 GB zone past zone 0
	sz=$(disklabel $d | awk '$1 == "a:" {print $2}')	# sectors
	z=1
	while [ $((z * 4194304)) -lt $sz ]; do	# 2 GB = 4194304 sectors
		dd if=/dev/zero of=$R bs=64k count=1 seek=$((z * 32768)) 2>/dev/null
		z=$((z + 1))
	done
	echo $((z - 1))
}
grown_v1() {	# from a disk with no old headers past zone 0
	zero_zones > /dev/null
	newfs_hammer2 -V 1 -s 1G $R > /tmp/newfs.out 2>&1 || { fail "newfs -V 1"; cat /tmp/newfs.out; return 1; }
	mkdir -p $M; mount_hammer2 $DEV $M || { fail "mount v1"; return 1; }
	cp /tmp/ref $M/a; hammer2 growfs $M > /dev/null 2>&1 || fail "growfs v1"
	sync; umount $M || fail "umount v1"
	say "grown v1 headers: $(zones | tr '\n' ' ' | tr -s ' ')"
}
v2() {	# $1 = case name, $2 = extra newfs args
	newfs_hammer2 -V 2 $2 $R > /tmp/newfs.out 2>&1 || { fail "$1 newfs -V 2 $2"; cat /tmp/newfs.out; return; }
	say "$1 headers after newfs: $(zones | tr '\n' ' ' | tr -s ' ')"
	mkdir -p $M
	if mount_hammer2 $DEV $M 2> /tmp/mount.err; then
		cp /tmp/ref $M/b && cmp -s /tmp/ref $M/b || fail "$1 write/verify"
		umount $M || fail "$1 umount"
		say "PASS $1 mount"
	else
		say "$1 mount failed: $(cat /tmp/mount.err)"
		dmesg | grep -E 'testcheck|verify_volumes|volume_header' | tail -3 | sed 's/^/  dmesg /'
		echo "$1" >> /tmp/mountfail
	fi
}
rm -f /tmp/mountfail
grown_v1 && v2 stale "-s 1G"
if grown_v1; then
	say "zeroed headers in zones 1..$(zero_zones)"
	v2 zeroed "-s 1G"
fi
grown_v1 && v2 full ""
say "mount failures: $(cat /tmp/mountfail 2>/dev/null | tr '\n' ' ')"
finish
