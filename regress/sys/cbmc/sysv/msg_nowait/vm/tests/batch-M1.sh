#!/bin/sh
# M1: msgsnd with IPC_NOWAIT must not sleep for memory.
# Kernels and expected results: RUNBOOK-M1.md.
# Usage: batch-M1.sh [STEP...]
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-M1.txt
W="--env WITNESS_WATCH=2 --lor-ok"
RG="sys/kern/sysvmsg sys/kern/sysvsem sys/kern/sysvshm sys/kern/mbuf sys/kern/unixsockets"
cd $T || exit 1
r() { log=M1-$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1
	echo "$(date +%T) $log: $(tail -1 $L/$log.txt) $(tr -d '\r' < $L/$log.log | grep -aoE 'M1CHK [^"]{0,90}|UPC [0-9:]* (RUN|PASS|FAIL) [^"]{0,60}|INFO (BUG|starve|race)[^"]{0,120}|UPCRUN HANG[^"]{0,60}|panic: [^"]{0,200}|KASAN: [^"]{0,120}|witness: [^"]{0,80}|lock order reversal[^"]{0,80}|END rc=[a-z0-9]+' | sort -u | tr '\n' ' ' | cut -c1-2000)" >> $S; }
steps=${*:-starve-R0 all-MN all-MI all-GN regress-R0 regress-MN}
echo "$(date +%T) M1 start: $steps" >> $S
for k in R0 MN MI GN; do
	echo "  $k $(ssh -n -o BatchMode=yes home cat upck/kern/$k/COMMIT 2>/dev/null || echo missing)" >> $S
done
for s in $steps; do k=${s#*-}; case $s in
starve-*)	r $s $k msgnowait $W --disk 64 --env "MN_MODES=basic starve" --timeout 1800 ;;
all-GN)		r $s $k msgnowait --disk 64 --timeout 2400 ;;
all-*)		r $s $k msgnowait $W --disk 64 --timeout 2400 ;;
regress-*)	r $s $k regress $W --env "REGRESS_DIRS=$RG" --timeout 3600 ;;
*)		echo "unknown step $s" >> $S ;;
esac; done
echo "$(date +%T) M1 DONE $steps" >> $S
