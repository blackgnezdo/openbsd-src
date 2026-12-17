#!/bin/sh
# F1c: only if F1b's old-order kernels show stale=0.  Separates "the old
# order's natural window is too rare" from "forkmount cannot see a stale
# cwd": a test-only 2 ms sleep right after sigactsinit() in process_new()
# for forks by forkmount (f1c-window-sleep-{old,new}.diff).  In the old
# order it lies between the directory copy and the allprocess insertion; in
# the new order it lies before fdcopy().  forkmount now also looks up a
# marker file COVERED in the child's cwd.  RUNBOOK upc/forkdir/RUNBOOK-F1c.md.
#   AF0c/GF0c = AO5/GU5 base + fix + f1-revert-order + f1c-window-sleep-old
#   AF1c/GF1c = AO5/GU5 base + fix + f1b-kernlock-asserts + f1c-window-sleep-new
# Usage: batch-F1c.sh [STEP...]   steps: old-AF0c new-AF1c new-GF1c old-GF0c
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-F1c.txt
W="--env WITNESS_WATCH=2 --lor-ok"
F="--env FM_SECS=${FM_SECS:-600} --stall-ddb 30 --timeout 2400"
cd $T
r() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1
	echo "$(date +%T) $log: $(tail -1 $L/$log.txt) $(tr -d '\r' < $L/$log.log | grep -aoE 'PASS forkmount-fd[0-9]+|FAIL forkmount[^"]{0,80}|INFO rounds=[^"]*|FAIL parent cwd[^"]{0,40}|UPC [0-9:]* (PASS|FAIL) [^"]{0,60}|UPCRUN (HANG|STALL)[^"]{0,60}|panic: [^"]{0,120}|kernel diagnostic assertion[^"]{0,120}|KASAN: [^"]{0,120}|#[0-3]  [a-z_0-9]+\+0x[0-9a-f]+|witness: [^"]{0,80}|END rc=[a-z0-9]+' | sort -u | tr '\n' ' ' | cut -c1-1200)" >> $S; }
steps=${*:-old-AF0c new-AF1c new-GF1c old-GF0c}
echo "$(date +%T) F1c start: $steps; AF0c $(cat ~/upck/kern/AF0c/COMMIT 2>/dev/null) AF1c $(cat ~/upck/kern/AF1c/COMMIT 2>/dev/null) GF0c $(cat ~/upck/kern/GF0c/COMMIT 2>/dev/null) GF1c $(cat ~/upck/kern/GF1c/COMMIT 2>/dev/null)" >> $S
for s in $steps; do case $s in
old-AF0c)	r F1c-AF0c-forkmount AF0c forkmount $W $F ;;
old-GF0c)	r F1c-GF0c-forkmount GF0c forkmount $F ;;
new-AF1c)	r F1c-AF1c-forkmount AF1c forkmount $W $F ;;
new-GF1c)	r F1c-GF1c-forkmount GF1c forkmount $F ;;
*)	echo "unknown step $s" >> $S ;;
esac; done
echo "$(date +%T) F1c DONE $steps" >> $S
