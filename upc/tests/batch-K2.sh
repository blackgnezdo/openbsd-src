#!/bin/sh
# K2: upstream HAMMER2 fixes (k2-h2fixes.diff = LZ4 bounds 7d85c93e4, io_alloc
# radix c58ea9248, indirect key range 241533f0c, v1 growfs f99b7e78d, igetv
# lock order 08892d241) and the bulkfree EBUSY candidate
# (k2-bulkfree-waitbusy.diff), on h2k1e (TH + fix A + K1c diag).
#   AH2 = KASAN_SYZKALLER, GH2 = GENERIC.MP + option UPC, from h2k2.
#   AH1e (K1d kernel, no K2 fixes) is the before-kernel for indirect/growfs.
# Usage: batch-K2.sh [STEP...]
#   steps: growfs-before growfs indirect-before indirect witness bulkfree
#          fsx2big pressure-AH2 pressure-GH2
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-K2.txt
G='--guest $HOME/upck/guest-h2.raw'
H="--env UPC_FS=hammer2 --no-fsck"
W="--env WITNESS_WATCH=2 --lor-ok"
P="--env PR_PS=1 --env PR_WCHAN=1 --stall-ddb 30 --timeout 2400"
cd $T
r() { log=$1; shift; ./upcrun.py $G "$@" $L/$log.log > $L/$log.txt 2>&1
	echo "$(date +%T) $log: $(tail -1 $L/$log.txt) fails=$(grep -ac 'UPC [0-9:]* FAIL' $L/$log.log) passes=$(grep -ac 'UPC [0-9:]* PASS' $L/$log.log) bulkfree_ok=$(grep -ac 'h2 bulkfree rc=0' $L/$log.log) bulkfree_fail=$(grep -acE 'h2 bulkfree rc=[1-9]' $L/$log.log) lor=$(tr -d '\r' < $L/$log.log | grep -aA3 'lock order reversal' | grep -aoE '(1st|2nd) [^ ]+ [a-z0-9_]+' | awk '{print $3}' | paste -sd/ - | cut -c1-80) $(grep -aoE 'UVM: pid [0-9]+ \([a-z]+\)|UPCRUN (HANG|STALL [0-9]+: [a-z(A-Z) /]+)|FAIL [^"]{0,60}|panic: [^"]*|KASAN: [^"]{0,80}|witness: [^"]{0,60}|hammer2_chain_testcheck|collision|overlapping elements|upc_backing_alloc: [a-z_()]+ failed|END rc=[a-z]+' $L/$log.log | sort -u | tr '\n' ' ' | cut -c1-400)" >> $S; }
steps=${*:-growfs-before growfs indirect-before indirect witness bulkfree fsx2big pressure-AH2 pressure-GH2}
echo "$(date +%T) K2 start: $steps; AH2 $(cat ~/upck/kern/AH2/COMMIT 2>/dev/null)" >> $S
for s in $steps; do case $s in
growfs-before)	r K2-AH1e-growfs AH1e h2growfs $H $W --disk 4096 --timeout 1200 ;;
growfs)		r K2-AH2-growfs AH2 h2growfs $H $W --disk 4096 --timeout 1200 ;;
indirect-before) r K2-AH1e-indirect AH1e h2indirect $H $W --disk 8192 --timeout 3600 ;;
indirect)	r K2-AH2-indirect AH2 h2indirect $H $W --disk 8192 --timeout 3600 ;;
witness)	# does 08892d241 remove the h2ip/h2vn_lk LOR? (K1: fsx then fsstress)
		r K2-AH2-witness-fsx AH2 fsxmatrix $H $W --disk 4096 --env FSX_FS=h2 --env "FSX_CELLS=default nommap" --env H2_BULKFREE=0 --timeout 2400
		r K2-AH2-witness-stress AH2 stress $H $W --disk 4096 --env H2_BULKFREE=0 --timeout 3600 ;;
bulkfree)	r K2-AH2-bulkfree AH2 h2bulkfree $H $W --disk 4096 --timeout 3600 ;;
fsx2big)	r K2-AH2-fsx2big AH2 fsxmatrix $H $W --disk 16384 --env "FSX_FS=h2 h2c" --env FSX_CELLS=big --env H2_BULKFREE=30 --timeout 3600 ;;
pressure-*)	k=${s#pressure-}
		r K2-$k-pressure-2G $k pressure $H $W --disk 8192 --env H2_BULKFREE=30 $P ;;
*)	echo "unknown step $s" >> $S ;;
esac; done
echo "$(date +%T) K2 DONE $steps" >> $S
