# S2 userland checks, 1.78 (libfuse) and 1.191 (pstat).  These patches change
# lib/libfuse and usr.sbin/pstat, programs of the guest image, not the kernel:
# the result is the same on S0 and S1 and says only whether the guest's own
# libfuse/pstat carries the fix (BUG expected on an unpatched image).  The
# batch runs this suite once, on S0 (pstat reads struct vnode through kvm, and
# series1 1.93 changes that layout, so S1 would give pstat garbage).
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
say "BEGIN s2user"
info
buildprogs

# 1.78: exit status of a libfuse daemon after a clean unmount
c178() {
	mkdir -p $N1
	cc -O2 -Wall -I/usr/include/fuse -x c -o $B/s2_178 $T/progs/s2_178.c.txt -lfuse > /tmp/cc.s2_178 2>&1 || {
		tail -5 /tmp/cc.s2_178
		v 1.78 SKIP "could not compile the fuse program"
		return
	}
	rm -f /tmp/f178.rc
	( $B/s2_178 -f $N1 > /tmp/f178.out 2>&1; echo $? > /tmp/f178.rc ) &
	_k=0
	while [ $_k -lt 25 ] && ! mount | grep -q " on $N1 "; do sleep .2; _k=$((_k + 1)); done
	if ! mount | grep -q " on $N1 "; then
		v 1.78 SKIP "fuse mount did not appear: $(tr '\n' ' ' < /tmp/f178.out)"
		[ -f /tmp/f178.rc ] || pkill -x s2_178
		return
	fi
	ls $N1 > /dev/null 2>&1
	umount $N1 > /tmp/f178.um 2>&1 || { v 1.78 SKIP "umount failed: $(tr '\n' ' ' < /tmp/f178.um)"; return; }
	_k=0
	while [ $_k -lt 50 ] && [ ! -f /tmp/f178.rc ]; do sleep .2; _k=$((_k + 1)); done
	if [ ! -f /tmp/f178.rc ]; then
		pkill -x s2_178
		v 1.78 SKIP "the fuse daemon did not exit after umount"
		return
	fi
	_rc=$(cat /tmp/f178.rc)
	echo "INFO fuse daemon exit status $_rc after umount"
	if [ "$_rc" = 0 ]; then
		v 1.78 OK "fuse_main returned 0 after a clean umount (userland: this image's libfuse)"
	else
		v 1.78 BUG "fuse daemon exited with status $_rc after a clean umount (userland: this image's libfuse)"
	fi
}
chk 1.78 c178

# 1.191: pstat -v prints "-" for an inode with no displayed flags
c191() {
	s1_clean
	dd if=/dev/zero of=$IMGD/p.img bs=1m count=8 2>/dev/null &&
	vnconfig vnd0 $IMGD/p.img && lbl vnd0 "" &&
	newfs -q -O 1 /dev/rvnd0a >/dev/null &&
	mount /dev/vnd0a $VM || { v 1.191 SKIP "setup failed"; return; }
	_i=0
	while [ $_i -lt 20 ]; do echo $_i > $VM/p$_i; _i=$((_i + 1)); done
	sync; sleep 1
	cat $VM/p* > /dev/null
	sync
	pstat -v > /tmp/pstat.out 2>&1 || { v 1.191 SKIP "pstat -v failed: $(head -2 /tmp/pstat.out | tr '\n' ' ')"; umount $VM; vnconfig -u vnd0; return; }
	# ufs vnode lines: ADDR TYP VFLAG USE HOLD FILEID IFLAG SIZE (8 fields;
	# 7 when IFLAG is empty).  Syncer vnodes have '-' as FILEID: skipped.
	echo "INFO pstat -v: $(wc -l < /tmp/pstat.out) lines; first lines:"
	head -6 /tmp/pstat.out | sed 's/^/INFO | /'
	grep -aE '^[0-9a-f]+ +(reg|dir|lnk|chr|blk) ' /tmp/pstat.out | head -4 | sed 's/^/INFO | /'
	_dash=$(awk '$2 ~ /^(reg|dir|lnk|chr|blk)$/ && $6 ~ /^[0-9]+$/ && NF == 8 && $7 == "-"' /tmp/pstat.out | wc -l)
	_empty=$(awk '$2 ~ /^(reg|dir|lnk|chr|blk)$/ && $6 ~ /^[0-9]+$/ && NF == 7' /tmp/pstat.out | wc -l)
	_all=$(awk '$2 ~ /^(reg|dir|lnk|chr|blk)$/ && $6 ~ /^[0-9]+$/' /tmp/pstat.out | wc -l)
	echo "INFO pstat -v inode lines: $_all, with '-' flags $_dash, with empty flags $_empty"
	umount $VM >/dev/null 2>&1 || umount -f $VM >/dev/null 2>&1
	vnconfig -u vnd0 >/dev/null 2>&1
	if [ "$_dash" -gt 0 ] && [ "$_empty" = 0 ]; then
		v 1.191 OK "pstat -v prints '-' for inodes without flags ($_dash lines; userland: this image's pstat)"
	elif [ "$_empty" -gt 0 ]; then
		v 1.191 BUG "pstat -v leaves the flags column empty on $_empty inode lines (userland: this image's pstat)"
	elif [ "$_all" -gt 0 ]; then
		v 1.191 SKIP "inode lines seen ($_all) but neither '-' nor empty flags (all lines show flag letters)"
	else
		v 1.191 SKIP "no inode lines recognised in pstat -v"
	fi
}
chk 1.191 c191
sync
finish
