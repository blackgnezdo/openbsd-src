#!/bin/sh
# K4: undo the HAMMER2 block move on ENOMEM (k4-h2-write-undo.diff) and
# the upc_io diagnostic (k4-h2-ioerr-diag.diff), on h2k3b.  RUNBOOK-K4.md.
#   AH4 = KASAN_SYZKALLER, GH4 = GENERIC.MP + option UPC, from h2k4.
#   AH4i = AH4 with UPC_BACKING_INJECT 16, from h2k4i.
# Usage: batch-K4.sh [STEP...]
#   steps: pressure-AH4 pressure-GH4 inject-pressure inject-stress fsx fsx2big
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-K4.txt
G='--guest $HOME/upck/guest-h2.raw'
H="--env UPC_FS=hammer2 --no-fsck"
W="--env WITNESS_WATCH=2 --lor-ok"
P="--env PR_PS=1 --env PR_WCHAN=1 --stall-ddb 30 --timeout 2400"
cd $T
# diag: per step/thread/reserve counts of upc_backing_alloc failures
diag() { tr -d '\r' < $L/$1.log | grep -aoE 'upc_backing_alloc: [a-z_]+ failed \(n=[0-9]+\) size [0-9]+ .* thread [^ ]+ reserve [01]' |
	sed -E 's/upc_backing_alloc: ([a-z_]+) failed \(n=([0-9]+)\) size ([0-9]+) .* thread ([^ ]+) reserve ([01])/\1 \3 \4 r\5 \2/' |
	awk '{k=$1" "$2" "$3" "$4; c[k]++; if ($5+0 > m[k]+0) m[k]=$5} END {for (k in c) printf "%s lines=%d max_n=%d; ", k, c[k], m[k]}'; }
r() { log=$1; shift; ./upcrun.py $G "$@" $L/$log.log > $L/$log.txt 2>&1
	echo "$(date +%T) $log: $(tail -1 $L/$log.txt) fails=$(grep -ac 'UPC [0-9:]* FAIL' $L/$log.log) passes=$(grep -ac 'UPC [0-9:]* PASS' $L/$log.log) $(grep -aoE 'UVM: pid [0-9]+ \([a-z]+\)|UPCRUN (HANG|STALL [0-9]+: [a-z(A-Z) /]+)|FAIL [^"]{0,60}|panic: [^"]*|KASAN: [^"]{0,80}|witness: [^"]{0,60}|hammer2_chain_testcheck|pwrite: [A-Za-z ]+|k4: [a-z ]+ failed [^"]{0,40}error [0-9]+|Bad HAMMER2_CHECK[A-Z0-9_]*|forced unmount after sync error [0-9]+|h2stop: [^"]{0,60}|block I/O error [0-9]+|writeback error [0-9]+|umount -f /mnt/t (ok|failed)|fsck_hammer2 after umount -f: rc=[0-9]+|END rc=[a-z]+' $L/$log.log | sort -u | tr '\n' ' ' | cut -c1-400) diag=[$(diag $log)]" >> $S; }
steps=${*:-pressure-AH4 pressure-GH4 inject-pressure inject-stress fsx fsx2big}
echo "$(date +%T) K4 start: $steps; AH4 $(cat ~/upck/kern/AH4/COMMIT 2>/dev/null) AH4i $(cat ~/upck/kern/AH4i/COMMIT 2>/dev/null)" >> $S
for s in $steps; do case $s in
pressure-*)	k=${s#pressure-}
		r K4-$k-pressure-2G $k pressure $H $W --disk 8192 --env H2_BULKFREE=30 $P ;;
inject-pressure) r K4-AH4i-pressure-2G AH4i pressure $H $W --disk 8192 --env H2_BULKFREE=30 $P ;;
inject-stress)	r K4-AH4i-stress AH4i stress $H $W --disk 4096 --timeout 3600 ;;
fsx)		r K4-AH4-fsx AH4 fsxmatrix $H $W --disk 4096 --env "FSX_FS=h2 h2c" --env "FSX_CELLS=nommap sync reopen big" --timeout 3600 ;;
fsx2big)	for n in 1 2; do r K4-AH4-fsx2big-$n AH4 fsxmatrix $H $W --disk 16384 --env "FSX_FS=h2 h2c" --env FSX_CELLS=big --env H2_BULKFREE=30 --timeout 3600; done ;;
*)	echo "unknown step $s" >> $S ;;
esac; done
echo "$(date +%T) K4 DONE $steps" >> $S
