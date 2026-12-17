#!/bin/sh
# F1b: F1 again with the checkdirs fix (f1b-checkdirs-exiting.diff) in every
# kernel.  F1's old-AF0 panicked on an exit1/checkdirs use-after-free
# (fdescpl) before it could count stale children.  RUNBOOK
# upc/forkdir/RUNBOOK-F1b.md.
#   AF0b = AO5 base + fix + f1-revert-order.diff     (old fork order, KASAN)   power check
#   GF0b = GU5 base + fix + f1-revert-order.diff     (old fork order, GENERIC.MP)
#   AF1b = AO5 base + fix + f1b-kernlock-asserts.diff (new order, KASAN)
#   GF1b = GU5 base + fix + f1b-kernlock-asserts.diff (new order, GENERIC.MP)
# Usage: batch-F1b.sh [STEP...]   steps: old-AF0b new-AF1b new-GF1b old-GF0b stress-AF1b
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-F1b.txt
W="--env WITNESS_WATCH=2 --lor-ok"
F="--env FM_SECS=${FM_SECS:-600} --stall-ddb 30 --timeout 2400"
cd $T
r() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1
	echo "$(date +%T) $log: $(tail -1 $L/$log.txt) $(tr -d '\r' < $L/$log.log | grep -aoE 'PASS forkmount-fd[0-9]+|FAIL forkmount[^"]{0,80}|INFO rounds=[^"]*|FAIL parent cwd[^"]{0,40}|UPC [0-9:]* (PASS|FAIL) [^"]{0,60}|UPCRUN (HANG|STALL)[^"]{0,60}|panic: [^"]{0,120}|kernel diagnostic assertion[^"]{0,120}|KASAN: [^"]{0,120}|#[0-3]  [a-z_0-9]+\+0x[0-9a-f]+|witness: [^"]{0,80}|END rc=[a-z0-9]+' | sort -u | tr '\n' ' ' | cut -c1-1200)" >> $S; }
steps=${*:-old-AF0b new-AF1b new-GF1b old-GF0b stress-AF1b}
echo "$(date +%T) F1b start: $steps; AF0b $(cat ~/upck/kern/AF0b/COMMIT 2>/dev/null) AF1b $(cat ~/upck/kern/AF1b/COMMIT 2>/dev/null) GF0b $(cat ~/upck/kern/GF0b/COMMIT 2>/dev/null) GF1b $(cat ~/upck/kern/GF1b/COMMIT 2>/dev/null)" >> $S
for s in $steps; do case $s in
old-AF0b)	r F1b-AF0b-forkmount AF0b forkmount $W $F ;;
old-GF0b)	r F1b-GF0b-forkmount GF0b forkmount $F ;;
new-AF1b)	r F1b-AF1b-forkmount AF1b forkmount $W $F ;;
new-GF1b)	r F1b-GF1b-forkmount GF1b forkmount $F ;;
stress-AF1b)	r F1b-AF1b-stress AF1b stress $W --stall-ddb 30 --timeout 2400 ;;
*)	echo "unknown step $s" >> $S ;;
esac; done
echo "$(date +%T) F1b DONE $steps" >> $S
