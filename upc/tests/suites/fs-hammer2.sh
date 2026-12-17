# Sourced by lib.sh when UPC_FS=hammer2.  HAMMER2 on sd1a (sd2a with DEV2)
# in place of FFS.  Tools come from h2setup.sh (installed in /sbin).
#   H2_BULKFREE=S   run "hammer2 bulkfree $M" every S seconds while mounted
#                   (default 60, 0 = never).  HAMMER2 is copy-on-write and
#                   reuses freed blocks only after a bulkfree, so rewrite
#                   loads hit ENOSPC without it.
#   H2_COMP=1       sysctl vfs.hammer2.always_compress=1 (LZ4 every block)
#   H2_DIOLIMIT=N   sysctl vfs.hammer2.dio_limit=N (idle device blocks kept;
#                   small N means constant uvm_pc_backing free/realloc)
#   H2_SAMPLE=S     every S seconds log HAMMER2 counters and the count of
#                   threads sleeping on HAMMER2/UPC wait channels (default 10)
: ${H2_BULKFREE:=60} ${H2_SAMPLE:=10}
h2pids=
h2ctl() { sysctl vfs.hammer2.$1${2:+=$2} 2>/dev/null; }
mkfs1() {
	d=${1:-sd1}
	# a starts at 2048: newfs_hammer2 writes from offset 0, which on a
	# partition at sector 0 overwrites the label (sector 1)
	printf 'a a\n2048\n\n\nw\nq\n' | disklabel -E $d >/dev/null 2>&1
	disklabel $d 2>&1 | grep -E '^  (a|c):' | sed 's/^/  label /'
	newfs_hammer2 /dev/r${d}a > /tmp/newfs_h2.out 2>&1 || { fail "newfs_hammer2 $d"; cat /tmp/newfs_h2.out; }
	tail -5 /tmp/newfs_h2.out | sed 's/^/  newfs_hammer2 /'
	# smoke test the new filesystem before the kernel sees it
	fsck_hammer2 -n /dev/r${d}a > /tmp/fsck.out 2>&1 && say "PASS fsck_hammer2 after newfs $d" ||
		{ fail "fsck_hammer2 after newfs $d"; tail -30 /tmp/fsck.out; }
	tail -3 /tmp/fsck.out | sed 's/^/  fsck_hammer2 /'
}
mnt() {
	mkdir -p $M
	[ -n "${H2_COMP:-}" ] && h2ctl always_compress 1 >/dev/null
	[ -n "${H2_DIOLIMIT:-}" ] && h2ctl dio_limit $H2_DIOLIMIT >/dev/null
	mount_hammer2 "$@" $DEV $M || { disklabel ${DEV#/dev/} 2>&1 | tail -6 | sed 's/^/  label /'; say "END rc=mountfail"; exit 1; }
	say "h2 mounted $DEV: $(h2ctl always_compress) $(h2ctl dio_limit)"
	# The loops below also stop on their own once umnt removes $h2run.
	h2run=/tmp/h2run.$$; : > $h2run
	if [ "$H2_BULKFREE" != 0 ]; then
		( while [ -e $h2run ] && sleep $H2_BULKFREE && [ -e $h2run ]; do
			o=$(hammer2 bulkfree $M 2>&1); r=$?
			say "h2 bulkfree rc=$r $(echo "$o" | tail -1) df $(df -k $M | awk 'NR==2 {print $3"K used "$4"K avail"}')"
		done ) &
		h2pids="$h2pids $!"
	fi
	if [ "$H2_SAMPLE" != 0 ]; then
		( while [ -e $h2run ] && sleep $H2_SAMPLE && [ -e $h2run ]; do
			say "h2 ctr $(for c in chain_allocated chain_modified dio_allocated inode_allocated; do h2ctl $c; done | tr '\n' ' ')"
			[ -x $B/wmesg ] && say "h2 wq $($B/wmesg 2>/dev/null | awk '$4 ~ /^(h2|upc|flt|uvm_wait|pdaemon|getblk|biowait)/ {c[$4]++} END {for (k in c) printf "%s=%d ", k, c[k]}')"
		done ) &
		h2pids="$h2pids $!"
	fi
}
# Stop the bulkfree/sampler loops. K2 indirect hung for an hour in a
# plain "kill; wait" with the sampler still printing, so bound the wait:
# a watchdog reports the process group and SIGKILLs the loops after 60 s.
h2stop() {
	local w
	rm -f $h2run
	# K5: a loop in "sleep $H2_BULKFREE" only sees the kill once the
	# sleep ends (up to H2_BULKFREE s, 37 s of silence after K4's
	# pressure run): end the sleeps first
	for p in $h2pids; do pkill -x -P $p sleep 2>/dev/null; done
	kill $h2pids 2>/dev/null
	( sleep 60
	  say "h2stop: loops still running 60 s after kill:$h2pids"
	  # OpenBSD ps has no -g: show the loops and their children
	  ps -ax -o pid,ppid,stat,wchan,command |
	    awk -v p=" $h2pids " 'NR == 1 || index(p, " " $1 " ") || index(p, " " $2 " ")' |
	    sed 's/^/  h2stop /'
	  kill -9 $h2pids 2>/dev/null ) &
	w=$!
	wait $h2pids 2>/dev/null
	kill $w 2>/dev/null
	h2pids=
}
umnt() {
	[ -n "$h2pids" ] && h2stop
	umount $M && return
	fail "umount $M"
	# K1c: force it off, then check what reached the disk
	umount -f $M && say "umount -f $M ok" || say "umount -f $M failed"
	fsck_hammer2 -n /dev/r${DEV#/dev/} > /tmp/fsck-f.out 2>&1
	say "fsck_hammer2 after umount -f: rc=$?"
	sed 's/^/  fsck_hammer2 -f /' /tmp/fsck-f.out | tail -60
}
# Remount for a cold cache: umount, fsck_hammer2 (read-only check), mount.
remount() {
	umnt
	fsck_hammer2 -n /dev/r${DEV#/dev/} > /tmp/fsck.out 2>&1 || { fail "guest fsck_hammer2 after umount"; tail -30 /tmp/fsck.out; }
	tail -3 /tmp/fsck.out | sed 's/^/  fsck_hammer2 /'
	mnt
}
