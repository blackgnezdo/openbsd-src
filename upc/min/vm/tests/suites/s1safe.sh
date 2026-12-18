# S1 wave V1, checks that must not panic either kernel (S0 = upstream
# 409832006bc, S1 = S0 + series1).  Each check prints one
# "S1CHK <id> OK|BUG|SKIP detail" line: BUG is the stock behaviour the patch
# fixes, OK the fixed behaviour.  Only harness problems call fail.
# Order matters: the checks most likely to upset a stock kernel come last
# (1.207, 1.214, and 1.208 which leaves a mount behind on a stock kernel).
. /root/upc/lib.sh
. /root/upc/s1lib.sh
say "BEGIN s1safe"
info
buildprogs

# ------------------------------------------------------------------ plain uvm
# 1.32: sysctl vm.anonmin/vtextmin/vnodemin with a value that wraps the sum
c132() {
	_bug=""; _good=""
	for _n in vm.anonmin vm.vtextmin vm.vnodemin; do
		_old=$(sysctl -n $_n 2>/dev/null)
		[ -n "$_old" ] || { v 1.32 SKIP "no sysctl $_n"; return; }
		sysctl $_n=2147483640 > /tmp/c132.out 2>&1
		_now=$(sysctl -n $_n)
		sysctl $_n=$_old >/dev/null 2>&1
		_back=$(sysctl -n $_n)
		echo "INFO $_n: old $_old, after set to 2147483640: $_now ($(tr '\n' ' ' < /tmp/c132.out)), restored $_back"
		[ "$_back" = "$_old" ] || { fail "could not restore $_n"; }
		if [ "$_now" = 2147483640 ]; then _bug="$_bug $_n"; else _good="$_good $_n"; fi
	done
	if [ -n "$_bug" ]; then
		v 1.32 BUG "huge value accepted and read back for:$_bug"
	else
		v 1.32 OK "huge value refused (EINVAL) for:$_good"
	fi
}
chk 1.32 c132
chk 1.31 s1_131 $IMGD/f131
chk 1.139 s1_139 $IMGD/f139
chk 1.88 s1_188
chk 1.173 s1_173 $IMGD/f173

# ------------------------------------------------------------------------- vnd
# 1.141: a vnd on a file in a filesystem that lives on a vnd
c141() {
	s1_clean
	dd if=/dev/zero of=$IMGD/n0.img bs=1m count=16 2>/dev/null &&
	vnconfig vnd0 $IMGD/n0.img &&
	lbl vnd0 "" &&
	newfs -q /dev/rvnd0a >/dev/null &&
	mount /dev/vnd0a $VM || { v 1.141 SKIP "could not build a filesystem on vnd0"; return; }
	dd if=/dev/zero of=$VM/b bs=1m count=4 2>/dev/null
	dd if=/dev/zero of=$IMGD/ctl.img bs=1m count=4 2>/dev/null
	s1_141 $VM/b /dev/vnd0c $IMGD/ctl.img
	umount $VM >/dev/null 2>&1 || umount -f $VM >/dev/null 2>&1
	vnconfig -u vnd0 >/dev/null 2>&1
}
chk 1.141 c141

# 1.142: encrypted vnd, backing file shortened, read past the end
c142() {
	s1_clean
	dd if=/dev/zero of=$IMGD/e.img bs=1m count=1 2>/dev/null
	s1_142 $IMGD/e.img
	vnconfig -u vnd0 >/dev/null 2>&1
}
chk 1.142 c142
chk 1.150 s1_150
chk 1.94 s1_94

# ----------------------------------------------------------- ffs write errors
# 1.05: O_SYNC write whose block cannot be written
c105() {
	werr_setup && mount /dev/vnd0a $VM || { v 1.05 SKIP "setup failed"; werr_teardown; return; }
	: > $VM/f105
	werr_on holes
	werr_probe holes || { v 1.05 SKIP "vnd does not fail writes as expected (probe rc $?)"; werr_teardown; return; }
	s1_ffsw sync $VM/f105
	werr_teardown
}
chk 1.05 c105

# 1.212: fragment moved to a full block cannot be written
c212() {
	werr_setup && mount /dev/vnd0a $VM || { v 1.212 SKIP "setup failed"; werr_teardown; return; }
	mkdir $VM/d212
	s1_ffsw prep $VM/d212 6 || { v 1.212 SKIP "prep failed"; werr_teardown; return; }
	werr_on holes
	werr_probe holes || { v 1.212 SKIP "vnd does not fail writes as expected (probe rc $?)"; werr_teardown; return; }
	s1_ffsw ext $VM/d212 6
	werr_teardown
}
chk 1.212 c212

# 1.11: a writable mount must not succeed when the dirty marker cannot be written
c111() {
	werr_setup || { v 1.11 SKIP "setup failed"; werr_teardown; return; }
	werr_on all
	werr_probe all || { v 1.11 SKIP "vnd does not fail writes as expected (probe rc $?)"; werr_teardown; return; }
	mount /dev/vnd0a $VM > /tmp/c111.err 2>&1; _rc=$?
	echo "INFO mount rc $_rc: $(tr '\n' ' ' < /tmp/c111.err)"
	if [ $_rc = 0 ]; then
		v 1.11 BUG "rw mount succeeded although the superblock write failed"
	else
		v 1.11 OK "rw mount refused: $(tr '\n' ' ' < /tmp/c111.err)"
	fi
	werr_teardown
}
chk 1.11 c111

# 1.12: ro -> rw update must not succeed when the dirty marker cannot be written
c112() {
	werr_setup && mount -r /dev/vnd0a $VM || { v 1.12 SKIP "setup failed"; werr_teardown; return; }
	werr_on all
	werr_probe all || { v 1.12 SKIP "vnd does not fail writes as expected (probe rc $?)"; werr_teardown; return; }
	mount -u -o rw $VM > /tmp/c112.err 2>&1; _rc=$?
	if isro $VM; then _st=read-only; else _st=read-write; fi
	echo "INFO mount -u -o rw rc $_rc, mount now $_st: $(tr '\n' ' ' < /tmp/c112.err)"
	if [ $_rc = 0 -a $_st = read-write ]; then
		v 1.12 BUG "ro to rw update succeeded although the superblock write failed"
	elif [ $_rc != 0 -a $_st = read-only ]; then
		v 1.12 OK "update refused ($(tr '\n' ' ' < /tmp/c112.err)), the filesystem stays read-only"
	else
		v 1.12 SKIP "rc $_rc, state $_st"
	fi
	werr_teardown
}
chk 1.12 c112

# ----------------------------------------------------------------- ffs reload
# 1.176: names looked up before a reload must not survive it
c176() {
	s1_clean
	dd if=/dev/zero of=$IMGD/a.img bs=1m count=8 2>/dev/null &&
	vnconfig vnd0 $IMGD/a.img && lbl vnd0 "" &&
	newfs -q -O 1 /dev/rvnd0a >/dev/null && mount /dev/vnd0a $VM || { v 1.176 SKIP "setup failed"; return; }
	mkdir $VM/d; echo one > $VM/d/old; echo two > $VM/d/keep
	umount $VM || { v 1.176 SKIP "umount"; return; }
	cp $IMGD/a.img $IMGD/before.img
	mount /dev/vnd0a $VM && mv $VM/d/old $VM/d/new && umount $VM || { v 1.176 SKIP "rename step failed"; return; }
	vnconfig -u vnd0
	cp $IMGD/a.img $IMGD/after.img
	vnconfig vnd0 $IMGD/before.img && mount -r /dev/vnd0a $VM || { v 1.176 SKIP "remount failed"; return; }
	s1_reload names $VM $VM/d old new /dev/rvnd0c $IMGD/after.img
	umount $VM >/dev/null 2>&1 || umount -f $VM >/dev/null 2>&1
	vnconfig -u vnd0 >/dev/null 2>&1
}
chk 1.176 c176

# ---------------------------------------------- ffs mount flag state machine
# 1.207: rw -> ro must fail when dirty data cannot be written
c207() {
	werr_setup && mount /dev/vnd0a $VM || { v 1.207 SKIP "setup failed"; werr_teardown; return; }
	echo hello > $VM/f207
	werr_on all
	werr_probe all || { v 1.207 SKIP "vnd does not fail writes as expected (probe rc $?)"; werr_teardown; return; }
	mount -u -o ro $VM > /tmp/c207.err 2>&1; _rc=$?
	if isro $VM; then _st=read-only; else _st=read-write; fi
	echo "INFO mount -u -o ro rc $_rc, mount now $_st: $(tr '\n' ' ' < /tmp/c207.err)"
	if [ $_rc = 0 ]; then
		v 1.207 BUG "rw to ro update succeeded although dirty data could not be written (now $_st)"
	elif [ $_st = read-write ]; then
		v 1.207 OK "update refused ($(tr '\n' ' ' < /tmp/c207.err)), the filesystem stays read-write"
	else
		v 1.207 SKIP "rc $_rc, state $_st"
	fi
	werr_teardown
}
chk 1.207 c207

# 1.214 (a): mount -u on a read-only mount writes nothing
c214a() {
	werr_setup && mount -r /dev/vnd0a $VM || { echo SKIP "setup failed"; werr_teardown; return; }
	sync; sleep 1
	_m1=$(stat -f %m $HM/back)
	sleep 2
	mount -u -o noatime $VM >/dev/null 2>&1; _rc=$?
	sync
	_m2=$(stat -f %m $HM/back)
	echo "INFO 1.214a: mount -u -o noatime rc $_rc, backing file mtime $_m1 -> $_m2" >&2
	if [ $_rc != 0 ]; then echo SKIP "mount -u rc $_rc"
	elif [ "$_m1" = "$_m2" ]; then echo OK "no write to the device"
	else echo BUG "superblock rewritten on a read-only mount"; fi
	werr_teardown
}
# 1.214 (b): rw -> ro with a failing clean-marker write must return an error
c214b() {
	werr_setup && mount /dev/vnd0a $VM || { echo SKIP "setup failed"; werr_teardown; return; }
	sync; sleep 1
	werr_on all
	werr_probe all || { echo SKIP "probe rc $?"; werr_teardown; return; }
	mount -u -o ro $VM >/dev/null 2>&1; _rc=$?
	echo "INFO 1.214b: mount -u -o ro rc $_rc" >&2
	if [ $_rc = 0 ]; then echo BUG "rw to ro update reported success although the clean marker write failed"
	else echo OK "update refused"; fi
	werr_teardown
}
# 1.214 (c): a failed umount must leave the filesystem read-only
c214c() {
	werr_setup && mount /dev/vnd0a $VM || { echo SKIP "setup failed"; werr_teardown; return; }
	sync; sleep 1
	werr_on all
	werr_probe all || { echo SKIP "probe rc $?"; werr_teardown; return; }
	umount $VM >/dev/null 2>&1; _rc=$?
	if ismounted $VM; then
		if isro $VM; then _st=read-only; else _st=read-write; fi
		echo "INFO 1.214c: umount rc $_rc, mount now $_st" >&2
		if [ $_st = read-only ]; then echo OK "failed umount left the mount read-only"
		else echo BUG "failed umount left the mount read-write with the dirty marker cleared in memory"; fi
	else
		echo SKIP "umount rc $_rc but the filesystem is gone"
	fi
	werr_teardown
}
c214() {
	_a=$(c214a | tr '\n' ' ')
	_b=$(c214b | tr '\n' ' ')
	_c=$(c214c | tr '\n' ' ')
	_s="(a) $_a(b) $_b(c) $_c"
	case "$_s" in
	*BUG*)	v 1.214 BUG "$_s" ;;
	*OK*)	v 1.214 OK "$_s" ;;
	*)	v 1.214 SKIP "$_s" ;;
	esac
}
chk 1.214 c214

# 1.208: reload must refuse a superblock with another geometry.  Last: a stock
# kernel accepts it and the mount is left alone (no unmount of a mismatched fs).
c208() {
	s1_clean
	dd if=/dev/zero of=$IMGD/g1.img bs=1m count=8 2>/dev/null
	dd if=/dev/zero of=$IMGD/g2.img bs=1m count=8 2>/dev/null
	# g2: the larger block size (its summary area is not bigger than g1's, so
	# a stock kernel that accepts it does not overrun the old arrays)
	vnconfig vnd0 $IMGD/g2.img && lbl vnd0 "" &&
	newfs -q -O 1 -b 16384 -f 2048 /dev/rvnd0a >/dev/null && vnconfig -u vnd0 &&
	vnconfig vnd0 $IMGD/g1.img && lbl vnd0 "" &&
	newfs -q -O 1 -b 8192 -f 1024 /dev/rvnd0a >/dev/null &&
	mount -r /dev/vnd0a $VM || { v 1.208 SKIP "setup failed"; return; }
	s1_reload geom $VM /dev/rvnd0c $IMGD/g2.img
}
chk 1.208 c208
case "$_l" in
*"1.208 OK"*)	umount $VM >/dev/null 2>&1; vnconfig -u vnd0 >/dev/null 2>&1 ;;
*)		say "1.208: leaving $VM mounted (stock behaviour or inconclusive)" ;;
esac
sync
finish
