#!/bin/sh
# R2: exit1 with a tracer that is not the parent, and the two fixes.
# Kernels and expected results: RUNBOOK-R2.md.
# Usage: batch-R2.sh [STEP...]
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-R2.txt
W="--env WITNESS_WATCH=2 --lor-ok"
RG="sys/kern/wait sys/kern/ptrace sys/kern/ptrace2 sys/kern/kqueue sys/kern/fork-exit sys/kern/exit sys/kern/execve sys/kern/signal sys/kern/main-thread-exited sys/kern/getrusage sys/kern/recvwait"
cd $T || exit 1
r() { log=R2-$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1
	echo "$(date +%T) $log: $(tail -1 $L/$log.txt) $(tr -d '\r' < $L/$log.log | grep -aoE 'R[12]CHK [^"]{0,90}|UPC [0-9:]* (RUN|PASS|FAIL) [^"]{0,60}|INFO [a-z]*: [^"]{0,80}|INFO parent[^"]{0,60}|UPCRUN HANG[^"]{0,60}|panic: [^"]{0,200}|KASAN: [^"]{0,120}|witness: [^"]{0,80}|lock order reversal[^"]{0,80}|END rc=[a-z0-9]+' | sort -u | tr '\n' ' ' | cut -c1-1600)" >> $S; }
one() { r $1 $2 tracerexit $W --disk 64 --env TE_MODES=$3 --timeout 1800; }
steps=${*:-lost-R0 status-R0 panic-R0 orphan-R0 all-RN all-RA all-GA regress-RA stress-RA fuse-RA}
echo "$(date +%T) R2 start: $steps" >> $S
for k in R0 RN RA GA; do
	echo "  $k $(ssh -n -o BatchMode=yes home cat upck/kern/$k/COMMIT 2>/dev/null || echo missing)" >> $S
done
for s in $steps; do k=${s#*-}; case $s in
lost-*)		one $s $k lost:3 ;;
status-*)	one $s $k status:10 ;;
panic-*)	one $s $k panic:3 ;;
orphan-*)	one $s $k orphan:50 ;;
all-GA)		r $s $k tracerexit --disk 64 --timeout 3600 ;;
all-*)		r $s $k tracerexit $W --disk 64 --timeout 5400 ;;
regress-*)	r $s $k regress $W --env "REGRESS_DIRS=$RG" --timeout 5400 ;;
stress-*)	r $s $k reapstress $W --disk 64 --env RS_SECS=600 --timeout 1800 ;;
fuse-*)		r $s $k reapfuse $W --disk 64 --timeout 1800 ;;
*)		echo "unknown step $s" >> $S ;;
esac; done
echo "$(date +%T) R2 DONE $steps" >> $S
