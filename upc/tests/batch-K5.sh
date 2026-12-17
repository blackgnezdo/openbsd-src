#!/bin/sh
# K5: repeat K4's pressure runs with the harness fixed (k5-harness.diff),
# GH pressure on a disk that bulkfree can keep up with, and a deliberate
# ENOSPC run.  No new kernels: AH4, GH4, AH4i from K4.  RUNBOOK-K5.md.
# Usage: batch-K5.sh [STEP...]
#   steps: pressure-AH pressure-GH inject-pressure enospc-GH growfs
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-K5.txt
G='--guest $HOME/upck/guest-h2.raw'
H="--env UPC_FS=hammer2 --no-fsck"
W="--env WITNESS_WATCH=2 --lor-ok"
P="--env PR_PS=1 --env PR_WCHAN=1 --stall-ddb 30 --timeout 2400"
cd $T
# diag: per kind/size/thread/reserve: count, highest n, lowest free
diag() { tr -d '\r' < $L/$1.log | grep -aoE 'upc_backing_alloc: [a-z_]+ failed \(n=[0-9]+\) size [0-9]+ free [0-9]+ .* thread [^ ]+ reserve [01]' |
	sed -E 's/upc_backing_alloc: ([a-z_]+) failed \(n=([0-9]+)\) size ([0-9]+) free ([0-9]+) .* thread ([^ ]+) reserve ([01])/\1 \3 \5 r\6 \2 \4/' |
	awk '{k=$1" "$2" "$3" "$4; c[k]++; if ($5+0 > m[k]+0) m[k]=$5; if (!(k in f) || $6+0 < f[k]+0) f[k]=$6}
	     END {for (k in c) printf "%s lines=%d max_n=%d min_free=%d; ", k, c[k], m[k], f[k]}'; }
r() { log=$1; shift; ./upcrun.py $G "$@" $L/$log.log > $L/$log.txt 2>&1
	echo "$(date +%T) $log: $(tail -1 $L/$log.txt) fails=$(grep -ac 'UPC [0-9:]* FAIL' $L/$log.log) passes=$(grep -ac 'UPC [0-9:]* PASS' $L/$log.log) stalls=$(grep -ac '^  STALL [0-9]* (continued' $L/$log.txt) $(grep -aoE 'UVM: pid [0-9]+ \([a-z]+\)|UPCRUN HANG|FAIL [^"]{0,60}|panic: [^"]*|KASAN: [^"]{0,80}|witness: [^"]{0,60}|hammer2_chain_testcheck|pwrite: [A-Za-z ]+|Bad HAMMER2_CHECK[A-Z0-9_]*|forced unmount after sync error [0-9]+|h2stop: [^"]{0,60}|writeback error [0-9]+|umount -f /mnt/t (ok|failed)|fsck_hammer2 after umount -f: rc=[0-9]+|END rc=[a-z0-9]+' $L/$log.log | sort -u | tr '\n' ' ' | cut -c1-400) k4lines=$(grep -ac 'k4: ' $L/$log.log) diag=[$(diag $log)]" >> $S; }
steps=${*:-pressure-AH pressure-GH inject-pressure enospc-GH}
echo "$(date +%T) K5 start: $steps; AH4 $(cat ~/upck/kern/AH4/COMMIT 2>/dev/null) GH4 $(cat ~/upck/kern/GH4/COMMIT 2>/dev/null) AH4i $(cat ~/upck/kern/AH4i/COMMIT 2>/dev/null)" >> $S
for s in $steps; do case $s in
pressure-AH)	for n in 1 2; do r K5-AH4-pressure-2G-$n AH4 pressure $H $W --disk 16384 --env H2_BULKFREE=10 $P; done ;;
# All HAMMER2 pressure runs: 16 GB, bulkfree every 10 s. GH4 wrote ~8 GB in 55 s;
# K5 AH4 run 1 hit ENOSPC on 8 GB when one bulkfree pass took ~100 s.
# Bulkfree only stages a block on one pass and frees it on the next.
pressure-GH)	for n in ${GH_RUNS:-1 2}; do r K5-GH4-pressure-2G-$n GH4 pressure $H $W --disk 16384 --env H2_BULKFREE=10 $P; done ;;
inject-pressure) r K5-AH4i-pressure-2G AH4i pressure $H $W --disk 16384 --env H2_BULKFREE=10 $P ;;
# deliberate disk full: memhog-W fails with ENOSPC by design; the check is
# the umount (no -f), guest fsck_hammer2 and no testcheck afterwards
enospc-GH)	r K5-GH4-enospc GH4 pressure $H $W --disk 4096 --env H2_BULKFREE=0 $P ;;
# needs newfs_hammer2 rebuilt with k3-newfs-stalehdr.diff (RUNBOOK-K5.md)
growfs)		r K5-AH4-growfs AH4 h2growfs $H $W --disk 4096 --env H2_ZAP_HDRS=0 --timeout 1200 ;;
*)	echo "unknown step $s" >> $S ;;
esac; done
echo "$(date +%T) K5 DONE $steps" >> $S
