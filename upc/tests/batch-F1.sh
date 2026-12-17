#!/bin/sh
# F1: runtime check of "fork: take directory references after sleeping
# allocations" (fdcopy takes fd_cdir/fd_rdir after its last sleeping
# allocation; process_new calls fdcopy/fdshare just before allprocess
# insertion).  The change is already in every UPC kernel (UPC-complete.diff
# since 6e38c8c67).  RUNBOOK upc/forkdir/RUNBOOK-F1.md.
#   AF0 = AO5 base + f1-revert-order.diff     (old order, KASAN)  power check
#   GF0 = GU5 base + f1-revert-order.diff     (old order, GENERIC.MP)
#   AF1 = AO5 base + f1-kernlock-asserts.diff (new order, KASAN)
#   GU5 = existing                            (new order, GENERIC.MP)
# Usage: batch-F1.sh [STEP...]   steps: old-AF0 old-GF0 new-AF1 new-GU5 stress-AF1
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-F1.txt
W="--env WITNESS_WATCH=2 --lor-ok"
F="--env FM_SECS=${FM_SECS:-600} --stall-ddb 30 --timeout 2400"
cd $T
r() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1
	echo "$(date +%T) $log: $(tail -1 $L/$log.txt) $(tr -d '\r' < $L/$log.log | grep -aoE 'PASS forkmount-fd[0-9]+|FAIL forkmount[^"]{0,80}|INFO rounds=[^"]*|FAIL parent cwd[^"]{0,40}|UPC [0-9:]* (PASS|FAIL) [^"]{0,60}|UPCRUN (HANG|STALL)[^"]{0,60}|panic: [^"]{0,120}|kernel diagnostic assertion[^"]{0,120}|KASAN: [^"]{0,80}|witness: [^"]{0,80}|END rc=[a-z0-9]+' | sort -u | tr '\n' ' ' | cut -c1-900)" >> $S; }
steps=${*:-old-AF0 new-AF1 new-GU5 old-GF0 stress-AF1}
echo "$(date +%T) F1 start: $steps; AF0 $(cat ~/upck/kern/AF0/COMMIT 2>/dev/null) AF1 $(cat ~/upck/kern/AF1/COMMIT 2>/dev/null) GF0 $(cat ~/upck/kern/GF0/COMMIT 2>/dev/null) GU5 $(cat ~/upck/kern/GU5/COMMIT 2>/dev/null)" >> $S
for s in $steps; do case $s in
old-AF0)	r F1-AF0-forkmount AF0 forkmount $W $F ;;
old-GF0)	r F1-GF0-forkmount GF0 forkmount $F ;;
new-AF1)	r F1-AF1-forkmount AF1 forkmount $W $F ;;
new-GU5)	r F1-GU5-forkmount GU5 forkmount $F ;;
# the asserts under a broad load (fork-heavy shell work, mmap, truncate)
stress-AF1)	r F1-AF1-stress AF1 stress $W --stall-ddb 30 --timeout 2400 ;;
*)	echo "unknown step $s" >> $S ;;
esac; done
echo "$(date +%T) F1 DONE $steps" >> $S
