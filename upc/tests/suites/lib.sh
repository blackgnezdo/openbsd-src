# Sourced by every suite.  Runs from rc.firsttime as root, console attached.
T=/root/upc
B=$T/bin
M=/mnt/t
DEV=/dev/sd1a
export PATH=$PATH:/usr/local/bin:$B
. $T/env
# WITNESS_WATCH=2: witness reports a lock order reversal with a stack and
# carries on (3, the KASAN_SYZKALLER default, stops in ddb)
[ -n "${WITNESS_WATCH:-}" ] && sysctl kern.witness.watch=$WITNESS_WATCH
rc=0
say() { echo "UPC $(date +%T) $*"; }
fail() { say "FAIL $*"; rc=1; }
finish() { sync; say "END rc=$rc"; }
info() {
	say "kernel $(sysctl -n kern.version | head -1) ($UPC_KERN)"
	say "ncpu $(sysctl -n hw.ncpu) physmem $(sysctl -n hw.physmem)"
	say "upc $(ps -axk -o ppid= -o ucomm= | awk '$1 == 0 && $2 == "upcclean" {f=1} END {print f ? "active" : "inactive"}')" \
	    "$(sysctl vfs.ffs.fsync_flush vfs.nfs.upcenable 2>/dev/null | tr '\n' ' ')"
}
# Fresh FFS on sd1a (sd2a with DEV2), FFS_NEWFS for newfs options.
mkfs1() {
	d=${1:-sd1}
	printf 'a a\n\n\n\nw\nq\n' | disklabel -E $d >/dev/null 2>&1
	newfs -q ${FFS_NEWFS:-} /dev/r${d}a >/dev/null || fail "newfs $d"
}
mnt() { mkdir -p $M; mount "$@" $DEV $M || { say "END rc=mountfail"; exit 1; }; }
umnt() { umount $M || fail "umount $M"; }
# Remount for a cold cache: umount, fsck -n (guest's view), mount.
remount() {
	umnt
	fsck_ffs -fn /dev/r${DEV#/dev/} > /tmp/fsck.out 2>&1 || { fail "guest fsck after umount"; tail -20 /tmp/fsck.out; }
	mnt
}
buildprogs() {
	mkdir -p $B
	for c in $T/progs/*.c; do
		n=$(basename $c .c)
		cc -O2 -Wall -pthread -o $B/$n $c -lkvm > /tmp/cc.$n 2>&1 || { fail "cc $n"; cat /tmp/cc.$n; }
	done
}
# run NAME cmd...: run with output to /tmp/NAME.out, report the verdict and
# the program's own OK/FAIL lines.
run() {
	_n=$1; shift
	say "RUN $_n: $*"
	"$@" > /tmp/$_n.out 2>&1
	_r=$?
	grep -E '^(OK|FAIL|WBERR|INFO|HANG|TORN)' /tmp/$_n.out | head -60 | sed 's/^/  /'
	if [ $_r = 0 ]; then say "PASS $_n"; else fail "$_n exit $_r"; tail -25 /tmp/$_n.out; fi
	return $_r
}
# UPC_FS=hammer2 (or another fs-*.sh): the test filesystem's mkfs1, mnt,
# umnt and remount come from suites/fs-$UPC_FS.sh instead of FFS.
if [ -n "${UPC_FS:-}" ]; then
	[ -f $T/fs-$UPC_FS.sh ] || { say "END rc=no-fs-$UPC_FS"; exit 1; }
	. $T/fs-$UPC_FS.sh
fi
