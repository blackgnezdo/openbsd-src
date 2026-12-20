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
# sd1 gets three RAID partitions a, d, e of 12M each, starting at sectors
# 64, 32130 and 64260 (cylinder boundaries: disklabel -E rounds a partition
# end up to a cylinder, S2b refused d at 26624): NOT at sector 0.  A partition that starts at 0 (what
# disklabel -E offers by default on a fresh disk) contains the disklabel
# itself, and zeroing it wiped the label (S2: "could not open /dev/sd1a").
# raid_zero clears the first MB of each partition only (old metadata would
# make bioctl -c refuse) and checks that the label survived.
disknames() { sysctl -n hw.disknames | tr ',' '\n' | sed 's/:.*//' | sort; }
raid_label() {
	printf 'a a\n64\n%s\nRAID\na d\n32130\n%s\nRAID\na e\n64260\n%s\nRAID\nw\nq\n' $1 $1 $1 | disklabel -E sd1 >/dev/null 2>&1
	raid_label_ok
}
# raid_label_ok: partitions a d e exist, are RAID and start past sector 0
raid_label_ok() {
	disklabel sd1 2>/dev/null | awk '
		$1 ~ /^[ade]:$/ && $4 == "RAID" && $3 + 0 >= 64 { n++ }
		END { exit !(n == 3) }'
}
raid_zero() {
	raid_label_ok || { echo "INFO sd1 disklabel lost: $(disklabel sd1 2>&1 | grep -E '^ +[a-e]:' | tr '\n' ';')"; return 1; }
	for _p in a d e; do dd if=/dev/zero of=/dev/rsd1$_p bs=1m count=1 2>/dev/null; done
	raid_label_ok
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

# mbufstable: wait (at most 90 s) until "mbufs in use" is the same on three
# readings 2 s apart, print it.  nfsd zaps a closed connection only when it
# gets to run, so right after a connection loop the count is still falling.
mbufstable() {
	_ms=0; _mp=-1; _mn=0
	while [ $_ms -lt 45 ]; do
		_mc=$(mbufinuse)
		if [ "$_mc" = "$_mp" ]; then _mn=$((_mn + 1)); else _mn=0; fi
		[ $_mn -ge 2 ] && break
		_mp=$_mc
		sleep 2
		_ms=$((_ms + 1))
	done
	echo $_mc
}
