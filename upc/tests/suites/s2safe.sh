# S2, checks that must not panic either kernel (S0 = upstream 409832006bc,
# S1 = S0 + series1): 1.174 1.93 1.186 1.06 1.183.  Each prints one
# "S1CHK <id> OK|BUG|SKIP detail" line: BUG is the stock behaviour the patch
# fixes, OK the fixed one.  Only harness problems call fail.
# The two write-error checks (1.06, 1.183) are last: they use the same
# nearly-failing FFS-on-vnd-on-sd1a setup as the S1 write-error group.
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
say "BEGIN s2safe"
info
buildprogs

# 1.174: failed pageout must keep the pages dirty (EFBIG from RLIMIT_FSIZE 0)
chk 1.174 s2_174 $IMGD/f174

# 1.93: exec holds off writers (script with a writer; failed exec of a mapped file)
c93() {
	cp /bin/echo $IMGD/x93a && cp /bin/echo $IMGD/x93b || { v 1.93 SKIP "cp /bin/echo failed"; return; }
	printf '#!/bin/sh\nexit 0\n' > $IMGD/s93 && chmod 755 $IMGD/s93 || { v 1.93 SKIP "script"; return; }
	s2_93 $IMGD/x93a $IMGD/x93b $IMGD/s93
}
chk 1.93 c93

# 1.186: partial quota record (FFS on a vnd, user quota file cut in a record)
c186() {
	s1_clean
	dd if=/dev/zero of=$IMGD/q.img bs=1m count=8 2>/dev/null &&
	vnconfig vnd0 $IMGD/q.img && lbl vnd0 "" &&
	newfs -q -O 1 /dev/rvnd0a >/dev/null &&
	mount /dev/vnd0a $VM || { v 1.186 SKIP "setup failed"; return; }
	s2_186 $VM 100
	umount $VM >/dev/null 2>&1 || umount -f $VM >/dev/null 2>&1
	vnconfig -u vnd0 >/dev/null 2>&1
}
chk 1.186 c186

# 1.06: ftruncate must report the failed inode update (writes fail: uappnd)
c106() {
	werr_setup && mount /dev/vnd0a $VM || { v 1.06 SKIP "setup failed"; werr_teardown; return; }
	dd if=/dev/zero of=$VM/f106 bs=1k count=20 2>/dev/null
	sync; sleep 1
	werr_on all
	werr_probe all || { v 1.06 SKIP "vnd does not fail writes as expected (probe rc $?)"; werr_teardown; return; }
	s2_106 $VM/f106
	werr_teardown
}
chk 1.06 c106

# 1.183: a failed inode write must leave the inode marked modified
c183() {
	werr_setup && mount /dev/vnd0a $VM || { v 1.183 SKIP "setup failed"; werr_teardown; return; }
	touch $VM/f183
	chmod 644 $VM/f183
	sync; sleep 1
	werr_on all
	werr_probe all || { v 1.183 SKIP "vnd does not fail writes as expected (probe rc $?)"; werr_teardown; return; }
	s2_183 $VM/f183 > /tmp/c183.out 2>&1; _rc=$?
	cat /tmp/c183.out
	if [ $_rc != 0 ]; then
		v 1.183 SKIP "fsync did not fail or the program failed (rc $_rc): $(tr '\n' ' ' < /tmp/c183.out)"
		werr_teardown; return
	fi
	werr_off
	sync; sleep 2
	umount $VM >/dev/null 2>&1 || umount -f $VM >/dev/null 2>&1
	mount /dev/vnd0a $VM || { v 1.183 SKIP "remount failed"; werr_teardown; return; }
	_m=$(stat -f %Lp $VM/f183)
	echo "INFO mode after failed fsync of fchmod 0600, sync, remount: $_m"
	case $_m in
	600)	v 1.183 OK "mode 0600 reached the disk: the failed inode update was retried" ;;
	644)	v 1.183 BUG "mode change lost: IN_MODIFIED was cleared by the failed inode write" ;;
	*)	v 1.183 SKIP "unexpected mode $_m" ;;
	esac
	werr_teardown
}
chk 1.183 c183
sync
finish
