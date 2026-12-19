#!/bin/sh
# S2: runtime checks of series1 patches 1.06 1.10 1.80 1.81 1.86 1.93 1.125
# 1.126 1.147 1.148 1.149 1.174 1.183 1.186 1.188 1.203 1.230 (and the
# userland ones 1.78 1.191).  RUNBOOK upc/min/vm/RUNBOOK-S1.md, section S2.
#   S0 = GENERIC.MP from upstream 409832006bc (no series1)
#   S1 = GENERIC.MP from fc457eab940 (409832006bc + series1 + fixups), the
#        kernels of S1 and S1b, no rebuild
# Every check prints "S1CHK <id> OK|BUG|SKIP detail": BUG is the stock
# behaviour, OK the fixed one.  Expected: BUG on S0, OK on S1 (exceptions in
# the RUNBOOK).  A step whose suite may panic S0 (p1.10 p1.125 p1.188, maybe
# p1.126 p1.230) has no S1CHK line on S0 when it does: the panic is the BUG
# outcome.
# Usage: batch-S2.sh [STEP...]
#   steps: safe-S0 safe-S1 nfs-S0 nfs-S1 p1.10-S0 p1.10-S1 p1.125-S0 p1.125-S1
#          p1.126-S0 p1.126-S1 p1.230-S0 p1.230-S1 p1.188-S0 p1.188-S1
#          p1.80-S0 p1.80-S1 p1.81-S0 p1.81-S1 user-S0
# Total time about 50 minutes (the race steps run 90-150 s of load each).
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-S2.txt
cd $T
# r LOG KERN SUITE TIMEOUT [upcrun options]: one upcrun; the summary gets the
# status line, the faults and every S1CHK line of the log, in console order.
r() {
	log=$1 kern=$2 suite=$3 to=$4; shift 4
	./upcrun.py --disk 64 "$@" --timeout $to $kern $suite $L/$log.log > $L/$log.txt 2>&1
	echo "$(date +%T) $log: $(tail -1 $L/$log.txt)" >> $S
	tr -d '\r' < $L/$log.log | grep -aoE 'panic: [^"]{0,120}|Stopped at[^"]{0,80}|UPCRUN (HANG|STALL)[^"]{0,60}|uvm_fault\([^"]{0,60}|KASAN: [^"]{0,100}|#[0-3]  [a-z_0-9]+\+0x[0-9a-f]+|UPC [0-9:]* END rc=[a-z0-9]+' | awk '!seen[$0]++' | sed 's/^/    /' >> $S
	tr -d '\r' < $L/$log.log | grep -ao 'S1CHK [^"]*' | awk '!seen[$0]++' | sed 's/^/    /' >> $S
}
steps=${*:-safe-S0 safe-S1 nfs-S0 nfs-S1 p1.10-S0 p1.10-S1 p1.125-S0 p1.125-S1 p1.126-S0 p1.126-S1 p1.230-S0 p1.230-S1 p1.188-S0 p1.188-S1 p1.80-S0 p1.80-S1 p1.81-S0 p1.81-S1 user-S0}
echo "$(date +%T) S2 start: $steps; S0 $(ssh -o BatchMode=yes home cat upck/kern/S0/COMMIT) S1 $(ssh -o BatchMode=yes home cat upck/kern/S1/COMMIT)" >> $S
for s in $steps; do case $s in
safe-S0)	r S2-safe-S0 S0 s2safe 1200 ;;
safe-S1)	r S2-safe-S1 S1 s2safe 1200 ;;
nfs-S0)		r S2-nfs-S0 S0 s2nfs 1200 ;;
nfs-S1)		r S2-nfs-S1 S1 s2nfs 1200 ;;
p1.10-S0)	r S2-p1.10-S0 S0 s2p1.10 900 --no-fsck ;;
p1.10-S1)	r S2-p1.10-S1 S1 s2p1.10 900 --no-fsck ;;
p1.125-S0)	r S2-p1.125-S0 S0 s2p1.125 900 --no-fsck ;;
p1.125-S1)	r S2-p1.125-S1 S1 s2p1.125 900 --no-fsck ;;
p1.126-S0)	r S2-p1.126-S0 S0 s2p1.126 900 ;;
p1.126-S1)	r S2-p1.126-S1 S1 s2p1.126 900 ;;
p1.230-S0)	r S2-p1.230-S0 S0 s2p1.230 900 ;;
p1.230-S1)	r S2-p1.230-S1 S1 s2p1.230 900 ;;
p1.188-S0)	r S2-p1.188-S0 S0 s2p1.188 1200 ;;
p1.188-S1)	r S2-p1.188-S1 S1 s2p1.188 1200 ;;
p1.80-S0)	r S2-p1.80-S0 S0 s2p1.80 1200 --mem 256M --disk 700 ;;
p1.80-S1)	r S2-p1.80-S1 S1 s2p1.80 1200 --mem 256M --disk 700 ;;
p1.81-S0)	r S2-p1.81-S0 S0 s2p1.81 1200 --mem 256M --disk 700 ;;
p1.81-S1)	r S2-p1.81-S1 S1 s2p1.81 1200 --mem 256M --disk 700 ;;
user-S0)	r S2-user-S0 S0 s2user 900 ;;
*)	echo "unknown step $s" >> $S ;;
esac; done
echo "$(date +%T) S2 DONE $steps" >> $S
