# Sourced by the S1 suites after /root/upc/lib.sh.  Plain /bin/sh (ksh).
#
# Layout: every filesystem used here lives on a vnd over a file in $IMGD (the
# guest root filesystem), so the test disk sd1 is never touched.
#   vnd3 -> $IMGD/host.img   "host" FFS mounted on $HM      (write-error group)
#   vnd0 -> $HM/back         sparse backing file, the "lower" FFS on vnd0a
#                            mounted on $VM
#   other checks put the lower filesystem on vnd0 over $IMGD/*.img directly.
IMGD=/var/tmp/s1
HM=/mnt/h
VM=/mnt/v
T1=/mnt/t
N1=/mnt/n
mkdir -p $HM $VM $T1 $N1 $IMGD

# v ID OK|BUG|SKIP detail...: the one verdict line of a shell check
v() { _vid=$1; _vv=$2; shift 2; echo "S1CHK $_vid $_vv $*"; }

# chk ID cmd...: run one check.  The check prints INFO lines and exactly one
# "S1CHK ID verdict detail" line; both go to the console log.  A check that
# prints no verdict line becomes SKIP.  The verdict line is left in $_l.
chk() {
	_id=$1; shift
	say "CHECK $_id: $*"
	"$@" > /tmp/chk.$_id.out 2>&1
	_r=$?
	grep -a '^INFO ' /tmp/chk.$_id.out | head -40 | sed 's/^/  /'
	_l=$(grep -a "^S1CHK $_id " /tmp/chk.$_id.out | head -1)
	if [ -z "$_l" ]; then
		_l="S1CHK $_id SKIP no verdict line (exit $_r)"
		tail -15 /tmp/chk.$_id.out | sed 's/^/  | /'
	fi
	say "$_l"
}

# lbl vndN [SIZE]: disklabel with one partition a (default: the whole vnd)
lbl() { printf 'a a\n\n%s\n\nw\nq\n' "$2" | disklabel -E $1 >/dev/null 2>&1; }

# isro DIR: DIR is mounted read-only
isro() { mount | grep " on $1 " | grep -q 'read-only'; }
ismounted() { mount | grep -q " on $1 "; }

# s1_clean: leave nothing from an earlier check behind (no -f: a forced
# unmount could wait for a vnode lock leaked by a stock kernel)
s1_clean() {
	for _m in $N1 $T1 $VM $HM; do umount $_m >/dev/null 2>&1; done
	for _u in 0 1 2 3; do vnconfig -u vnd$_u >/dev/null 2>&1; done
	for _u in 0 1 2 3; do vnconfig -u vnd$_u >/dev/null 2>&1; done
	rm -rf $IMGD; mkdir -p $IMGD
}

# ---------------------------------------------------------------- write errors
# The "host" filesystem is 24M and gets completely filled; the lower
# filesystem lives on vnd0 over a 16M sparse file on it.  The lower partition
# a is the first 12M; 13M-14M of the vnd is written once (scratch) and 14M-16M
# is never written, for probing.
#   holes: host full.  Writes to blocks of the backing file that were never
#          written fail with ENOSPC; blocks that exist (written by newfs: cg,
#          inodes of an FFS1) still take writes.
#   all:   backing file marked uappnd.  Every write at an offset other than the
#          end of the file fails with EPERM (ffs_write), existing blocks too.
host_up() {
	dd if=/dev/zero of=$IMGD/host.img bs=1m count=24 2>/dev/null &&
	vnconfig vnd3 $IMGD/host.img &&
	lbl vnd3 "" &&
	newfs -q -m 0 -b 8192 -f 1024 /dev/rvnd3a >/dev/null &&
	mount /dev/vnd3a $HM
}
low_up() {
	dd if=/dev/zero of=$HM/back bs=1m count=0 seek=16 2>/dev/null &&
	vnconfig vnd0 $HM/back &&
	lbl vnd0 12M &&
	dd if=/dev/zero of=/dev/rvnd0c bs=1m seek=13 count=1 conv=notrunc 2>/dev/null
}
lower_mkfs() { newfs -q -O 1 -b 8192 -f 1024 /dev/rvnd0a >/dev/null; }
# werr_setup: host fs, backing file, vnd0, lower fs (not mounted)
werr_setup() { s1_clean; host_up && low_up && lower_mkfs; }
fill_host() {
	dd if=/dev/zero of=$HM/fill bs=1k 2>/dev/null
	_i=0
	while [ $_i -lt 3000 ]; do
		printf x 2>/dev/null > $HM/fr$_i || break
		_i=$((_i + 1))
	done
	sync
}
werr_on() {
	case $1 in
	holes)	sync; sleep 1; fill_host ;;
	all)	chflags uappnd $HM/back ;;
	esac
}
werr_off() {
	chflags nouappnd $HM/back >/dev/null 2>&1
	rm -f $HM/fill $HM/fr* >/dev/null 2>&1
}
# wr UNIT8K: write 8k of zeros to /dev/rvnd0c at UNIT8K * 8k; rc is the write's
wr() { dd if=/dev/zero of=/dev/rvnd0c bs=8k seek=$1 count=1 conv=notrunc >/dev/null 2>&1; }
# werr_probe MODE: the vnd must really return write errors before a result is
# trusted.  holes: 15.2M (never written) fails, the scratch block at 13M works;
# all: even the scratch block fails.
werr_probe() {
	case $1 in
	holes)	wr 1900 && return 1; wr 1664 || return 2 ;;
	all)	wr 1664 && return 1 ;;
	esac
	return 0
}
werr_teardown() {
	werr_off
	sync
	umount $VM >/dev/null 2>&1 || umount -f $VM >/dev/null 2>&1
	vnconfig -u vnd0 >/dev/null 2>&1
	umount $HM >/dev/null 2>&1 || umount -f $HM >/dev/null 2>&1
	vnconfig -u vnd3 >/dev/null 2>&1
	rm -f $IMGD/host.img
}

# ------------------------------------------------------------------------- nfs
# nfs_daemons: portmap, mountd, nfsd (as nfs.sh does); mountd is restarted so
# that it exports whatever is mounted now.
nfs_daemons() {
	rcctl -f start portmap >/dev/null 2>&1
	pkill mountd >/dev/null 2>&1; sleep 1
	rcctl -f start mountd >/dev/null 2>&1
	rcctl -f start nfsd >/dev/null 2>&1
}
# nfs_export DIR: export DIR to 127.0.0.1 with root mapped to root, wait for it
nfs_export() {
	echo "$1 -maproot=root 127.0.0.1" > /etc/exports
	pkill -HUP mountd >/dev/null 2>&1
	for _i in $(jot 100); do
		mount | grep -q "$1 .*NFS exported" && return 0
		sleep .2
	done
	return 1
}
# nfs_server_fs MB NEWFS_OPTS...: lower filesystem on vnd0, mounted on $T1
nfs_server_fs() {
	_mb=$1; shift
	dd if=/dev/zero of=$IMGD/srv.img bs=1m count=$_mb 2>/dev/null &&
	vnconfig vnd0 $IMGD/srv.img &&
	lbl vnd0 "" &&
	newfs -q -O 1 "$@" /dev/rvnd0a >/dev/null &&
	mount /dev/vnd0a $T1
}
