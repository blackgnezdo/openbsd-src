#!/bin/sh
# R1: the reaper/wait4 use after free and its two patches under KASAN.
# Kernels and expected results: RUNBOOK-R1.md.
# Usage: batch-R1.sh [STEP...]
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-R1.txt
W="--env WITNESS_WATCH=2 --lor-ok"
RG="sys/kern/wait sys/kern/ptrace sys/kern/ptrace2 sys/kern/kqueue sys/kern/fork-exit sys/kern/exit sys/kern/execve sys/kern/signal sys/kern/main-thread-exited sys/kern/getrusage sys/kern/recvwait"
cd $T || exit 1
r() { log=R1-$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1
	echo "$(date +%T) $log: $(tail -1 $L/$log.txt) $(tr -d '\r' < $L/$log.log | grep -aoE 'R1CHK [^"]{0,90}|UPC [0-9:]* (PASS|FAIL) [^"]{0,60}|INFO parent[^"]{0,60}|INFO BLOCKED[^"]{0,40}|UPCRUN HANG[^"]{0,60}|panic: [^"]{0,120}|KASAN: [^"]{0,120}|#[0-5]  [a-z_0-9]+\+0x[0-9a-f]+|witness: [^"]{0,80}|lock order reversal[^"]{0,80}|allproclk|END rc=[a-z0-9]+' | sort -u | tr '\n' ' ' | cut -c1-1600)" >> $S; }
stress() { # step kern secs
	r $1 $2 reapstress $W --disk 64 --env RS_SECS=$3 --timeout $(($3 + 1200)); }
steps=${*:-win-R0W win-RMW win-RCW fuse-R0 fuse-RC regress-R0 regress-RC nat-RC nat-R0 nat-GC fuse-GC fuse-RM}
echo "$(date +%T) R1 start: $steps" >> $S
for k in R0 RM RC R0W RMW RCW GC; do
	echo "  $k $(ssh -n -o BatchMode=yes home cat upck/kern/$k/COMMIT 2>/dev/null || echo missing)" >> $S
done
for s in $steps; do k=${s#*-}; case $s in
win-*)		stress $s $k ${RS_WIN:-300} ;;
nat-GC)		r $s $k reapstress --disk 64 --env RS_SECS=${RS_NAT:-1800} --timeout 3600 ;;
nat-*)		stress $s $k ${RS_NAT:-1800} ;;
fuse-GC)	r $s $k reapfuse --disk 64 --timeout 1800 ;;
fuse-*)		r $s $k reapfuse $W --disk 64 --timeout 1800 ;;
regress-*)	r $s $k regress $W --env "REGRESS_DIRS=$RG" --timeout 5400 ;;
*)		echo "unknown step $s" >> $S ;;
esac; done
echo "$(date +%T) R1 DONE $steps" >> $S
