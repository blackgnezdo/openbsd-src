#!/bin/sh
# S4: fourth batch of series1 runtime checks (ids 1.95 1.164 1.14).  RUNBOOK
# upc/min/vm/RUNBOOK-S1.md, section S4.  Same kernels as S1/S2/S3, no rebuild:
#   S0 = GENERIC.MP from upstream 409832006bc (no series1)
#   S1 = GENERIC.MP from fc457eab940 (409832006bc + series1 + fixups)
# Every check prints "S1CHK <id> OK|BUG|SKIP detail", as in batch-S3.sh.
# Usage: batch-S4.sh [STEP...]
#   steps: safe-S0 safe-S1 p1.164-S0 p1.164-S1 p1.14-S0 p1.14-S1
# Total time about 6 minutes (6 boots, no stress steps).
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-S4.txt
cd $T
r() {
	log=$1 kern=$2 suite=$3 to=$4; shift 4
	./upcrun.py --disk 64 "$@" --timeout $to $kern $suite $L/$log.log > $L/$log.txt 2>&1
	echo "$(date +%T) $log: $(tail -1 $L/$log.txt)" >> $S
	tr -d '\r' < $L/$log.log | grep -aoE 'panic: [^"]{0,120}|Stopped at[^"]{0,80}|UPCRUN (HANG|STALL)[^"]{0,60}|uvm_fault\([^"]{0,60}|KASAN: [^"]{0,100}|#[0-3]  [a-z_0-9]+\+0x[0-9a-f]+|UPC [0-9:]* END rc=[a-z0-9]+' | awk '!seen[$0]++' | sed 's/^/    /' >> $S
	tr -d '\r' < $L/$log.log | grep -ao 'S1CHK [^"]*' | awk '!seen[$0]++' | sed 's/^/    /' >> $S
}
steps=${*:-safe-S0 safe-S1 p1.164-S0 p1.164-S1 p1.14-S0 p1.14-S1}
echo "$(date +%T) S4 start: $steps; S0 $(ssh -o BatchMode=yes home cat upck/kern/S0/COMMIT) S1 $(ssh -o BatchMode=yes home cat upck/kern/S1/COMMIT)" >> $S
for s in $steps; do case $s in
safe-S0)	r S4-safe-S0 S0 s4safe 600 ;;
safe-S1)	r S4-safe-S1 S1 s4safe 600 ;;
p1.164-S0)	r S4-p1.164-S0 S0 s4p1.164 600 ;;
p1.164-S1)	r S4-p1.164-S1 S1 s4p1.164 600 ;;
p1.14-S0)	r S4-p1.14-S0 S0 s4p1.14 600 ;;
p1.14-S1)	r S4-p1.14-S1 S1 s4p1.14 600 ;;
*)	echo "unknown step $s" >> $S ;;
esac; done
echo "$(date +%T) S4 DONE $steps" >> $S
