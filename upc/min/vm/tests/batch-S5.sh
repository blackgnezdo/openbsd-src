#!/bin/sh
# S5: runtime check of x.2 (ffs_checkrange off-by-one, dbe3cebee8a).
# RUNBOOK upc/min/vm/RUNBOOK-S1.md, section S5.  Kernels:
#   S0 = GENERIC.MP from upstream 409832006bc (stock)          expect BUG
#   S1 = GENERIC.MP from fc457eab940 (series1, without x.2)    expect BUG
#   S5 = GENERIC.MP from 2de6f768c34 (upstream c6fc8f6951c + series1 + x.2)
#                                                             expect OK
# Usage: batch-S5.sh [STEP...]   steps: x2-S0 x2-S1 x2-S5
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-S5.txt
cd $T
r() {
	log=$1 kern=$2 suite=$3 to=$4; shift 4
	./upcrun.py --disk 64 "$@" --timeout $to $kern $suite $L/$log.log > $L/$log.txt 2>&1
	echo "$(date +%T) $log: $(tail -1 $L/$log.txt)" >> $S
	tr -d '\r' < $L/$log.log | grep -aoE 'panic: [^"]{0,120}|Stopped at[^"]{0,80}|UPCRUN (HANG|STALL)[^"]{0,60}|uvm_fault\([^"]{0,60}|KASAN: [^"]{0,100}|#[0-3]  [a-z_0-9]+\+0x[0-9a-f]+|UPC [0-9:]* END rc=[a-z0-9]+' | awk '!seen[$0]++' | sed 's/^/    /' >> $S
	tr -d '\r' < $L/$log.log | grep -aoE 'S1CHK [^"]*|INFO [^"]*' | awk '!seen[$0]++' | sed 's/^/    /' >> $S
}
steps=${*:-x2-S0 x2-S1 x2-S5}
echo "$(date +%T) S5 start: $steps; S0 $(ssh -o BatchMode=yes home cat upck/kern/S0/COMMIT) S1 $(ssh -o BatchMode=yes home cat upck/kern/S1/COMMIT) S5 $(ssh -o BatchMode=yes home cat upck/kern/S5/COMMIT 2>/dev/null)" >> $S
for s in $steps; do case $s in
x2-S0)	r S5-x2-S0 S0 s5px2 600 ;;
x2-S1)	r S5-x2-S1 S1 s5px2 600 ;;
x2-S5)	r S5-x2-S5 S5 s5px2 600 ;;
*)	echo "unknown step $s" >> $S ;;
esac; done
echo "$(date +%T) S5 DONE $steps" >> $S
