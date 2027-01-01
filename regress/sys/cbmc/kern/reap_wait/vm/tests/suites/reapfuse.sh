# wait4(2) while the last vrele of a program's file waits for its FUSE
# daemon.  Prints one line per check:
#   R1CHK slow OK|BUG|SKIP	an unrelated wait4 during a 10 s release
#   R1CHK wait OK|SKIP		the daemon calls wait4 in its release
# A kernel with the deadlock has no "R1CHK wait" line: the guest hangs.
. /root/upc/lib.sh
: ${RF_LOOPS:=200}
say "BEGIN reapfuse loops=$RF_LOOPS"
info
mkdir -p $B
D=/mnt/fusewait
mkdir -p $D
cp $T/progs/fusewait.c.txt /tmp/fusewait.c
cc -O2 -Wall -I/usr/include/fuse -o $B/fusewait /tmp/fusewait.c -lfuse &&
cc -O2 -Wall -pthread -o $B/waitprobe $T/progs/waitprobe.c ||
	{ fail "cc"; finish; exit 1; }

# start MODE: mount; the daemon's messages go to /tmp/fuse.out
start() {
	: > /tmp/fuse.out
	fusewait $1 /bin/sleep $D -f 2> /tmp/fuse.out &
	_i=0
	until [ -x $D/prog ]; do
		_i=$((_i + 1))
		[ $_i -gt 30 ] && { cat /tmp/fuse.out; return 1; }
		sleep 1
	done
}
stop_fuse() { pkill -x fusewait; sleep 2; umount -f $D 2>/dev/null; }

if start slow:10; then
	waitprobe 30 > /tmp/probe.out &
	p=$!
	sleep 3
	$D/prog 1
	wait $p
	sed 's/^/  /' /tmp/fuse.out /tmp/probe.out
	ms=$(awk '/longest_ms/ { print $NF }' /tmp/probe.out)
	if ! grep -q 'release /prog: done' /tmp/fuse.out || [ -z "$ms" ]; then
		say "R1CHK slow SKIP no release seen or no probe result"; rc=1
	elif [ $ms -ge 5000 ]; then
		say "R1CHK slow BUG unrelated wait4 blocked $ms ms"; rc=1
	else
		say "R1CHK slow OK longest unrelated wait4 $ms ms"
	fi
else
	say "R1CHK slow SKIP mount"; rc=1
fi
stop_fuse

if start wait; then
	# on the console: a hung guest cannot print it later
	waitprobe 60 &
	say "RUN prog $RF_LOOPS times, daemon waits for a child"
	i=0
	while [ $i -lt $RF_LOOPS ]; do $D/prog 0; i=$((i + 1)); done
	n=$(grep -c 'release /prog: done' /tmp/fuse.out)
	if [ $n -gt 0 ]; then
		say "R1CHK wait OK $n releases"
	else
		say "R1CHK wait SKIP no release seen"; rc=1
	fi
	pkill -x waitprobe
else
	say "R1CHK wait SKIP mount"; rc=1
fi
stop_fuse
finish
