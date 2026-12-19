#!/bin/sh
# S1b: the S1 checks that did not separate the kernels, reworked (wave V1b).  RUNBOOK
# upc/min/vm/RUNBOOK-S1.md.
#   S0 = GENERIC.MP from upstream 409832006bc (no series1)
#   S1 = GENERIC.MP from the tip of claude/project-thread-5ho3vv
# Every check prints "S1CHK <id> OK|BUG|SKIP detail": BUG is the stock
# behaviour, OK the fixed one.  Expected: BUG on S0, OK on S1.  A step whose
# suite may panic S0 (p1.100, p1.97, p1.84) has no S1CHK line on S0 when it
# does: the panic is the BUG outcome.
# Usage: batch-S1.sh [STEP...]
#   steps: safe-S0 safe-S1 nfs-S0 nfs-S1 p1.100-S0 p1.100-S1 p1.84-S0 p1.84-S1
# Changes from S1: the write-error group's host FFS is on sd1a (1.141 now
# refuses a vnd on a vnd); 1.100 probes an address below every mapping;
# 1.83's client binds a reserved port; 1.84's inode-filling loop uses touch.
# safe re-runs all of s1safe (its S1-pass checks are cheap).
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-S1b.txt
cd $T
# r LOG KERN SUITE [timeout]: one upcrun; the summary gets the status line, the
# faults and every S1CHK line of the log, in console order.
r() {
	log=$1 kern=$2 suite=$3; to=${4:-2400}
	./upcrun.py --disk 64 --timeout $to $kern $suite $L/$log.log > $L/$log.txt 2>&1
	echo "$(date +%T) $log: $(tail -1 $L/$log.txt)" >> $S
	tr -d '\r' < $L/$log.log | grep -aoE 'panic: [^"]{0,120}|Stopped at[^"]{0,80}|UPCRUN (HANG|STALL)[^"]{0,60}|uvm_fault\([^"]{0,60}|KASAN: [^"]{0,100}|#[0-3]  [a-z_0-9]+\+0x[0-9a-f]+|UPC [0-9:]* END rc=[a-z0-9]+' | awk '!seen[$0]++' | sed 's/^/    /' >> $S
	tr -d '\r' < $L/$log.log | grep -ao 'S1CHK [^"]*' | awk '!seen[$0]++' | sed 's/^/    /' >> $S
}
steps=${*:-safe-S0 safe-S1 nfs-S0 nfs-S1 p1.100-S0 p1.100-S1 p1.84-S0 p1.84-S1}
echo "$(date +%T) S1b start: $steps; S0 $(ssh -o BatchMode=yes home cat upck/kern/S0/COMMIT) S1 $(ssh -o BatchMode=yes home cat upck/kern/S1/COMMIT)" >> $S
for s in $steps; do case $s in
safe-S0)	r S1b-safe-S0 S0 s1safe ;;
safe-S1)	r S1b-safe-S1 S1 s1safe ;;
nfs-S0)		r S1b-nfs-S0 S0 s1nfs ;;
nfs-S1)		r S1b-nfs-S1 S1 s1nfs ;;
p1.100-S0)	r S1b-p1.100-S0 S0 s1p1.100 900 ;;
p1.100-S1)	r S1b-p1.100-S1 S1 s1p1.100 900 ;;
p1.97-S0)	r S1b-p1.97-S0 S0 s1p1.97 900 ;;
p1.97-S1)	r S1b-p1.97-S1 S1 s1p1.97 900 ;;
p1.84-S0)	r S1b-p1.84-S0 S0 s1p1.84 900 ;;
p1.84-S1)	r S1b-p1.84-S1 S1 s1p1.84 900 ;;
*)	echo "unknown step $s" >> $S ;;
esac; done
echo "$(date +%T) S1b DONE $steps" >> $S
