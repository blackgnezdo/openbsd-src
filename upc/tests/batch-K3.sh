#!/bin/sh
# K3: fix B for the HAMMER2 writeback page shortage (K1d) on h2k2:
# k3-backing-pagereserve.diff + k3-h2-enomem-retry.diff + k3-backing-diag.diff.
#   AH3 = KASAN_SYZKALLER, GH3 = GENERIC.MP + option UPC, from h2k3.
#   AH3i = AH3 with UPC_BACKING_INJECT 16 (every 16th paging-thread
#   writeback backing allocation fails), from h2k3i.
# Usage: batch-K3.sh [STEP...]
#   steps: pressure-AH3 pressure-GH3 inject-pressure inject-stress fsx
#          growfs growfs-dd fsx2big indirect
# h2k3 also has k3-rbscan-inprog.diff; the upc checkout needs
# k3-harness-h2stop.diff (indirect hang).
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-K3.txt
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
	echo "$(date +%T) $log: $(tail -1 $L/$log.txt) fails=$(grep -ac 'UPC [0-9:]* FAIL' $L/$log.log) passes=$(grep -ac 'UPC [0-9:]* PASS' $L/$log.log) $(grep -aoE 'UVM: pid [0-9]+ \([a-z]+\)|UPCRUN (HANG|STALL [0-9]+: [a-z(A-Z) /]+)|FAIL [^"]{0,60}|panic: [^"]*|KASAN: [^"]{0,80}|witness: [^"]{0,60}|hammer2_chain_testcheck|h2stop: [^"]{0,60}|block I/O error [0-9]+|writeback error [0-9]+|umount -f /mnt/t (ok|failed)|fsck_hammer2 after umount -f: rc=[0-9]+|END rc=[a-z]+' $L/$log.log | sort -u | tr '\n' ' ' | cut -c1-400) diag=[$(diag $log)]" >> $S; }
steps=${*:-fsx2big pressure-AH3 pressure-GH3 inject-pressure inject-stress fsx growfs-dd indirect}
echo "$(date +%T) K3 start: $steps; AH3 $(cat ~/upck/kern/AH3/COMMIT 2>/dev/null) AH3i $(cat ~/upck/kern/AH3i/COMMIT 2>/dev/null)" >> $S
for s in $steps; do case $s in
pressure-*)	k=${s#pressure-}
		r K3-$k-pressure-2G $k pressure $H $W --disk 8192 --env H2_BULKFREE=30 $P ;;
inject-pressure) r K3-AH3i-pressure-2G AH3i pressure $H $W --disk 8192 --env H2_BULKFREE=30 $P ;;
inject-stress)	r K3-AH3i-stress AH3i stress $H $W --disk 4096 --timeout 3600 ;;
fsx)		r K3-AH3-fsx AH3 fsxmatrix $H $W --disk 4096 --env "FSX_FS=h2 h2c" --env "FSX_CELLS=nommap sync reopen big" --timeout 3600 ;;
growfs)		r K3-AH3-growfs AH3 h2growfs $H $W --disk 4096 --timeout 1200 ;;
growfs-dd)	r K3-AH3-growfs-dd AH3 h2growfs $H $W --disk 4096 --env H2_ZAP_HDRS=1 --timeout 1200 ;;
fsx2big)	r K3-AH3-fsx2big AH3 fsxmatrix $H $W --disk 16384 --env "FSX_FS=h2 h2c" --env FSX_CELLS=big --env H2_BULKFREE=30 --timeout 3600 ;;
indirect)	r K3-AH3-indirect AH3 h2indirect $H $W --disk 8192 --timeout 3600 ;;
*)	echo "unknown step $s" >> $S ;;
esac; done
echo "$(date +%T) K3 DONE $steps" >> $S
