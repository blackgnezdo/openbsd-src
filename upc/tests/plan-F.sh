#!/bin/sh
# plan-F.sh: run the fork directory-reference experiments to a decision and
# stop as soon as the answer is locked.  RUNBOOK upc/forkdir/RUNBOOK-plan-F.md.
#
# Needs: F1b kernels (AF0b GF0b AF1b GF1b) and F1c kernels (AF0c GF0c AF1c
# GF1c) built (RUNBOOK-F1b.md, RUNBOOK-F1c.md); batch-F1b.sh running or done.
# Writes decisions to logs/summary-F.txt (autopush picks it up).
#
#   stage 0  wait for "F1b DONE" in summary-F1b.txt
#   gate A   KASAN / panic / kernel lock assertion in any F1b run -> STOP
#   gate B   old order (AF0b/GF0b) stale > 0  -> power shown:
#              new order (AF1b/GF1b) clean    -> LOCKED: change holds
#              new order stale/other > 0      -> LOCKED: change FAILS
#   stage 1  no power: batch-F1c.sh (test-only 2 ms sleep in the window)
#   gate C   KASAN/panic -> STOP; new order stale > 0 -> LOCKED: FAILS;
#            old order stale = 0 -> STOP: forkmount cannot see a stale cwd
#            old order stale by stat(".") -> detection works, natural
#              window rare; new order clean natural (F1b) and forced
#              (F1c) -> LOCKED: change holds
#            old order stale by marker only -> stat(".") is blind:
#   stage 2  F1d: natural new-order runs again with the marker check
#            (AF1b, GF1b)
#   gate D   new order clean -> LOCKED: change holds; else LOCKED: FAILS
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-F.txt
W="--env WITNESS_WATCH=2 --lor-ok"
F="--env FM_SECS=${FM_SECS:-600} --stall-ddb 30 --timeout 2400"
cd $T
say() { echo "$(date +%T) $*" >> $S; }
# bad LOG: a KASAN report, panic or assertion in the log
bad() { tr -d '\r' < $L/$1.log 2>/dev/null | grep -aqE 'KASAN: invalid|panic: |kernel diagnostic assertion'; }
# info LOG: the log's distinct "INFO rounds=" lines, one per forkmount run
# (the log holds each line more than once: the program's output and run()'s
# copy of it, indented)
info() { tr -d '\r' < $L/$1.log 2>/dev/null | grep -a 'INFO rounds=' |
	sed 's/^[[:space:]]*//' | sort -u; }
# field LOG NAME: sum of NAME=N over the log's "INFO rounds=" lines (fd0, fd32)
field() { info $1 |
	sed -n "s/.* $2=\([0-9]*\).*/\1/p" | awk '{s += $1} END {print s + 0}'; }
# sm LOG: stale found by stat / by marker (0 0 for the F1 forkmount)
sm() { info $1 |
	sed -n 's/.*(stat \([0-9]*\) marker \([0-9]*\)).*/\1 \2/p' |
	awk '{s += $1; m += $2} END {print s + 0, m + 0}'; }
runs() { info $1 | grep -c .; }
# marked LOG: every forkmount run in the log had the marker check (120730137)
marked() { [ "$(info $1 | grep -ac '(stat [0-9]* marker [0-9]*)')" -ge 2 ]; }
desc() { echo "$1[runs=$(runs $1) ok=$(field $1 ok) stale=$(field $1 stale) stat/marker=$(sm $1 | tr ' ' /) other=$(field $1 other) parent_stale=$(field $1 parent_stale) bad=$(bad $1 && echo yes || echo no)]"; }
# clean LOG: both runs present, nothing stale or odd, no bad line
clean() { [ "$(runs $1)" -ge 2 ] && ! bad $1 && [ "$(field $1 stale)" = 0 ] &&
	[ "$(field $1 other)" = 0 ] && [ "$(field $1 parent_stale)" = 0 ] &&
	[ "$(field $1 ok)" -gt 0 ]; }
stop() { say "DECISION $*"; say "PLAN-F DONE"; exit 0; }
r() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1; say "$(desc $log) $(tail -1 $L/$log.txt)"; }

say "PLAN-F start"
# stage 0
while ! grep -q 'F1b DONE' $L/summary-F1b.txt 2>/dev/null; do sleep 60; done
for g in F1b-AF0b-forkmount F1b-GF0b-forkmount F1b-AF1b-forkmount F1b-GF1b-forkmount F1b-AF1b-stress; do
	[ -f $L/$g.log ] && say "F1b $(desc $g)"
done
# gate A
for g in F1b-AF0b-forkmount F1b-GF0b-forkmount F1b-AF1b-forkmount F1b-GF1b-forkmount F1b-AF1b-stress; do
	bad $g && stop "STOP gate A: KASAN/panic/assertion in $g: new finding, push the log"
done
# gate B
pow=$(( $(field F1b-AF0b-forkmount stale) + $(field F1b-GF0b-forkmount stale) ))
tostage2=
if [ $pow -gt 0 ]; then
	if clean F1b-AF1b-forkmount && clean F1b-GF1b-forkmount; then
		# Gate C's rule applies here too: a new-order run that only had
		# the stat(".") check (forkmount before 120730137) does not
		# count when the old order's stale were found by the marker
		if marked F1b-AF1b-forkmount && marked F1b-GF1b-forkmount; then
			stop "LOCKED gate B: change holds (old order stale=$pow, new order clean on KASAN and GENERIC.MP)"
		fi
		say "gate B: power shown (old order stale=$pow, stat/marker AF0b=$(sm F1b-AF0b-forkmount | tr ' ' /) GF0b=$(sm F1b-GF0b-forkmount | tr ' ' /)), but AF1b/GF1b ran without the marker check (stat(\".\") only): their clean result does not count; F1c not needed, stage 2 F1d"
		tostage2=1
	else
		stop "LOCKED gate B: change FAILS or new order odd (old order stale=$pow; $(desc F1b-AF1b-forkmount) $(desc F1b-GF1b-forkmount))"
	fi
else
	say "gate B: no stale child in the old order (power not shown); stage 1 F1c"
fi

if [ -z "$tostage2" ]; then
# stage 1
for k in AF0c GF0c AF1c GF1c; do
	# the kernels live on home, not on this box
	ssh -o BatchMode=yes home "test -s upck/kern/$k/bsd" ||
		stop "STOP stage 1: kernel $k not built (RUNBOOK-F1c.md)"
done
sh ./batch-F1c.sh old-AF0c new-AF1c new-GF1c old-GF0c
for g in F1c-AF0c-forkmount F1c-GF0c-forkmount F1c-AF1c-forkmount F1c-GF1c-forkmount; do
	say "F1c $(desc $g)"
	bad $g && stop "STOP gate C: KASAN/panic/assertion in $g: new finding, push the log"
done
newc=$(( $(field F1c-AF1c-forkmount stale) + $(field F1c-GF1c-forkmount stale) ))
[ $newc -gt 0 ] && stop "LOCKED gate C: change FAILS (new order stale=$newc with the forced sleep before fdcopy)"
set -- $(sm F1c-AF0c-forkmount); s1=$1 m1=$2
set -- $(sm F1c-GF0c-forkmount); s2=$1 m2=$2
st=$((s1 + s2)) mk=$((m1 + m2))
[ $st = 0 ] && [ $mk = 0 ] && stop "STOP gate C: forkmount sees no stale cwd even with the forced window: test has no power, investigate"
if [ $st -gt 0 ]; then
	if clean F1b-AF1b-forkmount && clean F1b-GF1b-forkmount &&
	    clean F1c-AF1c-forkmount && clean F1c-GF1c-forkmount; then
		stop "LOCKED gate C: change holds (forced window: old stale stat=$st marker=$mk, new clean; natural new order clean; natural old window too rare to hit)"
	fi
	stop "LOCKED gate C: new order not clean (see F1b/F1c lines above)"
fi
say "gate C: stale seen only by the marker (stat=0 marker=$mk): stat(\".\") is blind, F1b's natural results do not count; stage 2 F1d"
fi

# stage 2
r F1d-AF1b-forkmount AF1b forkmount $W $F
r F1d-GF1b-forkmount GF1b forkmount $F
for g in F1d-AF1b-forkmount F1d-GF1b-forkmount; do
	bad $g && stop "STOP gate D: KASAN/panic/assertion in $g: new finding, push the log"
done
clean F1d-AF1b-forkmount && clean F1d-GF1b-forkmount &&
	stop "LOCKED gate D: change holds (marker check: new order clean in the natural runs; old order showed stale children in F1b)"
stop "LOCKED gate D: change FAILS (marker check: $(desc F1d-AF1b-forkmount) $(desc F1d-GF1b-forkmount))"
