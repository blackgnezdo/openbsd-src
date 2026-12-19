#!/bin/sh
# S2b: rerun of the S2 steps whose harness was wrong, same kernels as S2 (no
# rebuild).  RUNBOOK upc/min/vm/RUNBOOK-S1.md, section S2b.
#   S0 = GENERIC.MP from upstream 409832006bc (no series1)
#   S1 = GENERIC.MP from fc457eab940 (409832006bc + series1 + fixups)
# Every check prints "S1CHK <id> OK|BUG|SKIP detail", as in batch-S2.sh.
# Usage: batch-S2b.sh [STEP...]
#   steps: p1.10-S0 p1.10-S1 p1.125-S0 p1.125-S1 p1.149-S0 p1.149-S1
#          p1.80-S0 p1.80-S1 p1.81-S0 p1.81-S1 user-S0
# Total time about 35 minutes (p1.10 and p1.125 run 150 s of load each).
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-S2b.txt
cd $T
r() {
	log=$1 kern=$2 suite=$3 to=$4; shift 4
	./upcrun.py --disk 64 "$@" --timeout $to $kern $suite $L/$log.log > $L/$log.txt 2>&1
	echo "$(date +%T) $log: $(tail -1 $L/$log.txt)" >> $S
	tr -d '\r' < $L/$log.log | grep -aoE 'panic: [^"]{0,120}|Stopped at[^"]{0,80}|UPCRUN (HANG|STALL)[^"]{0,60}|uvm_fault\([^"]{0,60}|KASAN: [^"]{0,100}|#[0-3]  [a-z_0-9]+\+0x[0-9a-f]+|UPC [0-9:]* END rc=[a-z0-9]+' | awk '!seen[$0]++' | sed 's/^/    /' >> $S
	tr -d '\r' < $L/$log.log | grep -ao 'S1CHK [^"]*' | awk '!seen[$0]++' | sed 's/^/    /' >> $S
}
steps=${*:-p1.10-S0 p1.10-S1 p1.125-S0 p1.125-S1 p1.149-S0 p1.149-S1 p1.80-S0 p1.80-S1 p1.81-S0 p1.81-S1 user-S0}
echo "$(date +%T) S2b start: $steps; S0 $(ssh -o BatchMode=yes home cat upck/kern/S0/COMMIT) S1 $(ssh -o BatchMode=yes home cat upck/kern/S1/COMMIT)" >> $S
for s in $steps; do case $s in
p1.10-S0)	r S2b-p1.10-S0 S0 s2p1.10 900 --no-fsck ;;
p1.10-S1)	r S2b-p1.10-S1 S1 s2p1.10 900 --no-fsck ;;
p1.125-S0)	r S2b-p1.125-S0 S0 s2p1.125 900 --no-fsck ;;
p1.125-S1)	r S2b-p1.125-S1 S1 s2p1.125 900 --no-fsck ;;
p1.149-S0)	r S2b-p1.149-S0 S0 s2p1.149 900 ;;
p1.149-S1)	r S2b-p1.149-S1 S1 s2p1.149 900 ;;
p1.80-S0)	r S2b-p1.80-S0 S0 s2p1.80 900 --mem 256M --disk 700 ;;
p1.80-S1)	r S2b-p1.80-S1 S1 s2p1.80 900 --mem 256M --disk 700 ;;
p1.81-S0)	r S2b-p1.81-S0 S0 s2p1.81 600 --mem 256M --disk 700 ;;
p1.81-S1)	r S2b-p1.81-S1 S1 s2p1.81 600 --mem 256M --disk 700 ;;
user-S0)	r S2b-user-S0 S0 s2user 900 ;;
*)	echo "unknown step $s" >> $S ;;
esac; done
echo "$(date +%T) S2b DONE $steps" >> $S
