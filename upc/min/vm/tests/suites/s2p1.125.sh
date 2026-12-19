# 1.125: softraid must count a rebuild (sd_reb_active) before it schedules the
# rebuild thread.  RAID1 of two partitions of sd1, one chunk offline; progs/
# s2_125 asks for a rebuild onto sd1e and deletes the volume in the next
# ioctl.  Stock: the deferred sr_rebuild_start()/thread run on the freed
# discipline (panic or page fault, with malloc junking).  Probabilistic:
# repeated for S2LOOP seconds (default 150).  A panic on S0 is the BUG
# outcome and leaves no S1CHK line.
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
say "BEGIN s2p1.125"
info
buildprogs
: ${S2LOOP:=150}

c125() {
	[ -c /dev/bio ] || { v 1.125 SKIP "no softraid0"; return; }
	raid_label 12M || { v 1.125 SKIP "could not put RAID partitions on sd1"; return; }
	_t0=$(date +%s); _i=0; _good=0; _nf=0
	while [ $(( $(date +%s) - _t0 )) -lt $S2LOOP ]; do
		raid_zero || { v 1.125 SKIP "the disklabel of sd1 is gone after raid_zero"; return; }
		raid_create /dev/sd1a /dev/sd1d || {
			_nf=$((_nf + 1))
			echo "INFO create failed: $(tr '\n' ' ' < /tmp/raid.out)"
			[ $_nf -ge 3 ] && { v 1.125 SKIP "bioctl -c failed $_nf times: $(tr '\n' ' ' < /tmp/raid.out)"; return; }
			continue
		}
		if ! bioctl -O /dev/sd1d $RVOL > /tmp/off.out 2>&1; then
			echo "INFO bioctl -O failed: $(tr '\n' ' ' < /tmp/off.out)"
			bioctl -d $RVOL >/dev/null 2>&1
			_nf=$((_nf + 1))
			[ $_nf -ge 3 ] && { v 1.125 SKIP "bioctl -O failed: $(tr '\n' ' ' < /tmp/off.out)"; return; }
			continue
		fi
		s2_125 $RVOL /dev/sd1e 0 > /tmp/r125.out 2>&1
		_r=$(sed -n 's/^INFO 125 //p' /tmp/r125.out)
		[ $_i -lt 3 ] && echo "INFO iteration $_i: ${_r:-no output: $(tr '\n' ' ' < /tmp/r125.out)}"
		case "$_r" in
		"setstate=0 delete=0")	_good=$((_good + 1)) ;;
		*)	bioctl -d $RVOL >/dev/null 2>&1 ;;
		esac
		_i=$((_i + 1))
		[ $((_i % 10)) = 0 ] && say "iterations: $_i, rebuild+delete pairs: $_good"
		sleep 1
	done
	if [ $_good = 0 ]; then
		v 1.125 SKIP "no iteration got a rebuild request and a delete through ($_i tried; last: $_r)"
	else
		v 1.125 OK "$_good rebuild-then-delete pairs ($_i iterations) without a fault (race may not have been hit)"
	fi
}
chk 1.125 c125
sync
finish
