# 1.230: concurrent cross-parent directory renames (mv a/x b/y/ against
# mv b/y a/x/) must not create a directory loop.  Two pairs of processes
# (progs/s2_230) rename directories into each other in tight loops for S2SECS
# seconds (default 90) on a FFS on vnd0; then the filesystem is unmounted and
# checked with fsck_ffs -fn: a loop detached from the root shows as
# unreferenced directories.  Probabilistic: stock needs both renames to sit
# inside each other's ancestry check.  A hang (umount or fsck not returning
# in 120 s) is also BUG.  OK on S0 means the race was not hit.
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
say "BEGIN s2p1.230"
info
buildprogs
: ${S2SECS:=90}

c230() {
	s1_clean
	dd if=/dev/zero of=$IMGD/r.img bs=1m count=16 2>/dev/null &&
	vnconfig vnd0 $IMGD/r.img && lbl vnd0 "" &&
	newfs -q -O 1 /dev/rvnd0a >/dev/null &&
	mount /dev/vnd0a $VM || { v 1.230 SKIP "setup failed"; return; }
	mkdir $VM/d0 $VM/d1
	s2_230 $VM/d0 $S2SECS > /tmp/c230.0 2>&1 &
	_p0=$!
	s2_230 $VM/d1 $S2SECS > /tmp/c230.1 2>&1 &
	_p1=$!
	wait $_p0 $_p1
	cat /tmp/c230.0 /tmp/c230.1
	sync
	timed 120 umount $VM
	if [ $? = 124 ]; then
		v 1.230 BUG "umount did not return after the rename race"
		return
	fi
	_urc=$(cat /tmp/timed.rc)
	if [ "$_urc" != 0 ]; then
		v 1.230 SKIP "umount failed: $(tr '\n' ' ' < /tmp/timed.out)"
		return
	fi
	timed 120 fsck_ffs -fn /dev/rvnd0a
	if [ $? = 124 ]; then
		v 1.230 BUG "fsck_ffs did not return after the rename race"
		return
	fi
	_frc=$(cat /tmp/timed.rc)
	echo "INFO fsck_ffs -fn rc $_frc: $(grep -aE 'UNREF|DIR|CLEAN|CORRUPT|LINK|loop' /tmp/timed.out | head -6 | tr '\n' ';')"
	if [ "$_frc" = 0 ]; then
		v 1.230 OK "no directory loop after $S2SECS s of racing renames (fsck clean; race may not have been hit)"
	else
		v 1.230 BUG "fsck_ffs found damage after racing directory renames: $(grep -aE 'UNREF|DIR|LINK|CORRUPT' /tmp/timed.out | head -3 | tr '\n' ';')"
	fi
}
chk 1.230 c230
vnconfig -u vnd0 >/dev/null 2>&1
sync
finish
