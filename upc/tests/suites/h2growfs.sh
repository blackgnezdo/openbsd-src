# f99b7e78d: grow a version 1 HAMMER2, then umount and mount again (without
# the fix the remount fails EINVAL, "total size ... must be 0").  Version 2
# as a control.  newfs at 1 GB on the 4 GB partition, write, growfs, verify.
. /root/upc/lib.sh
UPC_FS=hammer2; H2_BULKFREE=0; . $T/fs-hammer2.sh
say "BEGIN h2growfs"
info
d=sd1
printf 'a a\n2048\n\n\nw\nq\n' | disklabel -E $d >/dev/null 2>&1
dd if=/dev/urandom of=/tmp/ref bs=1m count=64 2>/dev/null
for v in 1 2; do
	newfs_hammer2 -V $v -s 1G /dev/r${d}a > /tmp/newfs.out 2>&1 || { fail "newfs -V $v"; cat /tmp/newfs.out; continue; }
	mnt
	say "v$v before growfs: $(df -k $M | tail -1)"
	cp /tmp/ref $M/a || fail "v$v write before growfs"
	hammer2 growfs $M > /tmp/growfs.out 2>&1 || { fail "v$v hammer2 growfs"; cat /tmp/growfs.out; }
	sed 's/^/  growfs /' /tmp/growfs.out | tail -5
	say "v$v after growfs: $(df -k $M | tail -1)"
	cp /tmp/ref $M/b || fail "v$v write after growfs"
	umnt
	fsck_hammer2 -n /dev/r${d}a > /tmp/fsck.out 2>&1 || { fail "v$v fsck_hammer2 after growfs"; tail -20 /tmp/fsck.out; }
	mkdir -p $M
	if mount_hammer2 $DEV $M; then
		say "PASS v$v remount after growfs: $(df -k $M | tail -1)"
		cmp -s /tmp/ref $M/a && cmp -s /tmp/ref $M/b || fail "v$v content after remount"
		dmesg | grep -i 'total size' | tail -2 | sed 's/^/  dmesg /'
		umount $M || fail "v$v umount"
	else
		fail "v$v remount after growfs"
		dmesg | grep -iE 'hammer2|total size' | tail -5 | sed 's/^/  dmesg /'
	fi
done
finish
