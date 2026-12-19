# Sourced by the S2 suites after /root/upc/lib.sh and /root/upc/s1lib.sh.
# Plain /bin/sh (ksh).  Only new functions; s1lib.sh is unchanged.

# poolinuse NAME: items in use of the kernel pool NAME (vmstat -m)
poolinuse() { vmstat -m | sed -n "s/^$1  *//p" | awk '{print $4; exit}'; }

# mbufinuse: "N mbufs in use" of netstat -m
mbufinuse() { netstat -m | sed -n 's/^\([0-9][0-9]*\) mbufs in use.*/\1/p' | head -1; }

# timed SECS cmd...: run cmd, wait at most SECS.  rc 0: it finished (its own
# status is in /tmp/timed.rc), rc 124: still running (it is left running).
timed() {
	_ts=$1; shift
	rm -f /tmp/timed.rc
	( "$@" > /tmp/timed.out 2>&1; echo $? > /tmp/timed.rc ) &
	_tt=0
	while [ ! -f /tmp/timed.rc ]; do
		[ $_tt -ge $((_ts * 5)) ] && return 124
		sleep .2
		_tt=$((_tt + 1))
	done
	return 0
}

# ---------------------------------------------------------------- softraid
# sd1 gets three RAID partitions a, d, e of SIZE each; the first MB of each
# is cleared before every volume (old metadata would make bioctl -c refuse).
disknames() { sysctl -n hw.disknames | tr ',' '\n' | sed 's/:.*//' | sort; }
raid_label() {
	printf 'a a\n\n%s\nRAID\na d\n\n%s\nRAID\na e\n\n%s\nRAID\nw\nq\n' $1 $1 $1 | disklabel -E sd1 >/dev/null 2>&1
	[ "$(disklabel sd1 2>/dev/null | grep -c RAID)" -ge 3 ]
}
raid_zero() {
	for _p in a d e; do dd if=/dev/zero of=/dev/rsd1$_p bs=1m count=1 2>/dev/null; done
}
# raid_create CHUNK1 CHUNK2: RAID1 volume (any block devices), name in $RVOL
raid_create() {
	_before=$(disknames)
	bioctl -c 1 -l $1,$2 softraid0 > /tmp/raid.out 2>&1 || return 1
	_k=0
	RVOL=
	while [ -z "$RVOL" ] && [ $_k -lt 25 ]; do
		RVOL=$(disknames | grep -vxF "$_before" | head -1)
		[ -n "$RVOL" ] || sleep .2
		_k=$((_k + 1))
	done
	[ -n "$RVOL" ] && [ -c /dev/r${RVOL}c ]
}
# raid_label_vnd VNDn: one RAID partition a over the whole vnd
raid_label_vnd() { printf 'a a\n\n\nRAID\nw\nq\n' | disklabel -E $1 >/dev/null 2>&1; }

# swapsampler PATH: until /tmp/s2.stop exists, keep the highest "Used" (KB) of
# the swap file PATH from swapctl -l in /tmp/s2.su
swapsampler() {
	_ssu=0
	while [ ! -f /tmp/s2.stop ]; do
		_u=$(swapctl -l 2>/dev/null | awk -v f=$1 '$1 == f {print $3; exit}')
		[ -n "$_u" ] && [ "$_u" -gt "$_ssu" ] && _ssu=$_u
		echo $_ssu > /tmp/s2.su
		sleep .3
	done
}
