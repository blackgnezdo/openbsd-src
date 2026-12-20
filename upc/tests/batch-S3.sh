#!/bin/sh
# S3: third batch of series1 runtime checks (ids 1.24 1.143 1.144 1.07 1.87
# 1.211 1.210 1.170 1.171 1.137 1.172).  RUNBOOK upc/min/vm/RUNBOOK-S1.md,
# section S3.  Same kernels as S1/S2, no rebuild:
#   S0 = GENERIC.MP from upstream 409832006bc (no series1)
#   S1 = GENERIC.MP from fc457eab940 (409832006bc + series1 + fixups)
# Every check prints "S1CHK <id> OK|BUG|SKIP detail", as in batch-S2.sh.
# Usage: batch-S3.sh [STEP...]
#   steps: safe-S0 safe-S1 p1.24-S0 p1.24-S1 p1.143-S0 p1.143-S1
#          p1.144-S0 p1.144-S1 p1.210-S0 p1.210-S1 p1.170-S0 p1.170-S1
#          p1.171-S0 p1.171-S1 p1.137-S0 p1.137-S1 p1.172-S0 p1.172-S1
# Total time about 50 minutes (18 boots; the stress steps run 60-120 s).
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-S3.txt
cd $T
r() {
	log=$1 kern=$2 suite=$3 to=$4; shift 4
	./upcrun.py --disk 64 "$@" --timeout $to $kern $suite $L/$log.log > $L/$log.txt 2>&1
	echo "$(date +%T) $log: $(tail -1 $L/$log.txt)" >> $S
	tr -d '\r' < $L/$log.log | grep -aoE 'panic: [^"]{0,120}|Stopped at[^"]{0,80}|UPCRUN (HANG|STALL)[^"]{0,60}|uvm_fault\([^"]{0,60}|KASAN: [^"]{0,100}|#[0-3]  [a-z_0-9]+\+0x[0-9a-f]+|UPC [0-9:]* END rc=[a-z0-9]+' | awk '!seen[$0]++' | sed 's/^/    /' >> $S
	tr -d '\r' < $L/$log.log | grep -ao 'S1CHK [^"]*' | awk '!seen[$0]++' | sed 's/^/    /' >> $S
}
steps=${*:-safe-S0 safe-S1 p1.24-S0 p1.24-S1 p1.143-S0 p1.143-S1 p1.144-S0 p1.144-S1 p1.210-S0 p1.210-S1 p1.170-S0 p1.170-S1 p1.171-S0 p1.171-S1 p1.137-S0 p1.137-S1 p1.172-S0 p1.172-S1}
echo "$(date +%T) S3 start: $steps; S0 $(ssh -o BatchMode=yes home cat upck/kern/S0/COMMIT) S1 $(ssh -o BatchMode=yes home cat upck/kern/S1/COMMIT)" >> $S
for s in $steps; do case $s in
safe-S0)	r S3-safe-S0 S0 s3safe 1200 ;;
safe-S1)	r S3-safe-S1 S1 s3safe 1200 ;;
p1.24-S0)	r S3-p1.24-S0 S0 s3p1.24 600 ;;
p1.24-S1)	r S3-p1.24-S1 S1 s3p1.24 600 ;;
p1.143-S0)	r S3-p1.143-S0 S0 s3p1.143 600 ;;
p1.143-S1)	r S3-p1.143-S1 S1 s3p1.143 600 ;;
p1.144-S0)	r S3-p1.144-S0 S0 s3p1.144 600 ;;
p1.144-S1)	r S3-p1.144-S1 S1 s3p1.144 600 ;;
p1.210-S0)	r S3-p1.210-S0 S0 s3p1.210 600 ;;
p1.210-S1)	r S3-p1.210-S1 S1 s3p1.210 600 ;;
p1.170-S0)	r S3-p1.170-S0 S0 s3p1.170 600 ;;
p1.170-S1)	r S3-p1.170-S1 S1 s3p1.170 600 ;;
p1.171-S0)	r S3-p1.171-S0 S0 s3p1.171 600 ;;
p1.171-S1)	r S3-p1.171-S1 S1 s3p1.171 600 ;;
p1.137-S0)	r S3-p1.137-S0 S0 s3p1.137 900 --mem 256M --disk 256 ;;
p1.137-S1)	r S3-p1.137-S1 S1 s3p1.137 900 --mem 256M --disk 256 ;;
p1.172-S0)	r S3-p1.172-S0 S0 s3p1.172 900 --mem 128M ;;
p1.172-S1)	r S3-p1.172-S1 S1 s3p1.172 900 --mem 128M ;;
*)	echo "unknown step $s" >> $S ;;
esac; done
echo "$(date +%T) S3 DONE $steps" >> $S
