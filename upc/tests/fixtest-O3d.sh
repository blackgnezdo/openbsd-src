#!/bin/sh
# O3 fix4 (fix4-over-fix3.diff of 332e2b066, patch -p1, on the AO3 tree
# 4fd755395e2): tree c671ed9f11e.  AO4 = KASAN_SYZKALLER (KASAN + WITNESS
# + option UPC), GU4 = GENERIC.MP + option UPC.  Pressure runs log every
# thread's full sleep message every 5 s (progs/wmesg.c, kern.allowkmem=1)
# and count threads in flt_noram1/fltamapcopy/upc_page (old3) and in
# flt_noram3/flt_noamap/flt_pmfail* (new); the guest asks for ddb
# (WANTDDB) when a cleaner/syncer thread sits in upc_page while faults wait.
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-O3fix4.txt
C=c671ed9f11eceb368f682f33b89ddf724e92ba12
cd $T
echo "$(date +%T) tree $C = AO3 4fd755395e2 + fix4-over-fix3.diff (332e2b066); AO4 KASAN_SYZKALLER, GU4 GENERIC.MP + option UPC; both built with 0 warnings" >> $S
(cd ~/kasan-triage && bin/kasan negtest $C) > $L/O3fix4-negtest.txt 2>&1
echo "$(date +%T) AO4 negtest: rc=$? $(grep -E 'summary:|STATUS:' $L/O3fix4-negtest.txt | tr '\n' ' ')" >> $S
echo "$(date +%T) GU4 negtest: not applicable (no KASAN in GENERIC.MP)" >> $S
r() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1
	wq=$(tr -d '\r' < $L/$log.log | grep -a ' ps wq ')
	echo "$(date +%T) $log: $(tail -1 $L/$log.txt) $(grep -aoE 'vref used[^"]*|UVM: pid [0-9]+ \([a-z]+\)|UPCRUN (HANG|STALL [0-9]+: [a-z(A-Z) /]+)|WANTDDB [0-9]+|hog: [A-Za-z ]*[0-9]+ MB|hog: MEMHOG [0-9]+|OK memhog W [0-9]+|FAIL memhog[^"]*|panic: [^"]*|KASAN: invalid[^"]*|witness: [^"]*|wmesg error[^"]*' $L/$log.log | sort -u | tr '\n' ' ' | cut -c1-300) wq_samples=$(echo "$wq" | grep -c wq) old3_max=$(echo "$wq" | sed -n 's/.*old3=\([0-9]*\).*/\1/p' | sort -n | tail -1) new_max=$(echo "$wq" | sed -n 's/.*new=\([0-9]*\).*/\1/p' | sort -n | tail -1) maxswap=$(grep -aoE 'swap [0-9]+K used' $L/$log.log | awk '{print $2}' | sort -n | tail -1)" >> $S; }
P="--env PR_PS=1 --env PR_WCHAN=1 --stall-ddb 30 --timeout 2400"
for K in GU4 AO4; do
	r O3fix4-$K-U2-repro $K fsxmatrix --env FSX_FS=ffs16k --env FSX_CELLS=flush --timeout 1800
	for i in 1 2 3; do r O3fix4-$K-U3-silly-$i $K nfssilly --env NFS_MODE=1 --timeout 900; done
	r O3fix4-$K-U45-nfsrw $K nfsrw --env "NFS_MODES=1 0" --timeout 1800
	r O3fix4-$K-pressure-768M $K pressure --mem 768M --env PR_Z=96 $P
	r O3fix4-$K-pressure-2G $K pressure $P
	r O3fix4-$K-swap-768M $K pressure --mem 768M --env PR_Z=96 --env PR_SWAP=1 $P
	for i in 1 2 3; do r O3fix4-$K-swap-2G-$i $K pressure --env PR_SWAP=1 $P; done
done
for K in GU4 AO4; do
	r O3fix4-$K-fsxmatrix $K fsxmatrix --disk 4096 --timeout 10800
done
echo "$(date +%T) O3fix4 DONE" >> $S
