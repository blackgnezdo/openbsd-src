#!/bin/sh
# KASAN-off runs: GU = GENERIC.MP + option UPC of the AO3 tree 4fd755395e2
# (U2-U5 fixes + O3 fix2 + fix3); GS = GENERIC.MP of the stock tree
# 2c399693451 (C's tree, KASAN not configured).
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-generic.txt
cd $T
echo "$(date +%T) GU = GENERIC.MP + option UPC @ 4fd755395e2; GS = GENERIC.MP @ 2c399693451" >> $S
r() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1; echo "$(date +%T) $log: $(tail -1 $L/$log.txt) $(grep -aoE 'Flags: 0x[0-9a-f]+|vref used[^"]*|UVM: pid [0-9]+ \([a-z]+\)|UPCRUN (HANG|STALL [0-9]+: no)|hog: [A-Za-z ]*[0-9]+ MB|hog: MEMHOG [0-9]+|OK memhog W [0-9]+|panic: [^"]*|witness: [^"]*' $L/$log.log | sort -u | tr '\n' ' ' | cut -c1-220)" >> $S; }
for i in 1 2 3; do r G-U2-repro-$i GU fsxmatrix --env FSX_FS=ffs16k --env FSX_CELLS=flush --timeout 1800; done
for i in 1 2 3; do r G-U3-silly-$i GU nfssilly --env NFS_MODE=1 --timeout 900; done
r G-U3-silly-m0 GU nfssilly --env NFS_MODE=0 --timeout 900
r G-nfsrw GU nfsrw --env "NFS_MODES=1 0" --timeout 1800
r G-nfs-m1 GU nfs --env NFS_MODES=1 --timeout 7200
P="--env PR_PS=1 --stall-ddb 30 --timeout 2400"
for k in GU GS; do
	r G-$k-pressure-768M $k pressure --mem 768M --env PR_Z=96 $P
	r G-$k-pressure-2G $k pressure $P
	r G-$k-swap-2G $k pressure --env PR_SWAP=1 $P
done
r G-GU-swap-768M GU pressure --mem 768M --env PR_Z=96 --env PR_SWAP=1 $P
r G-GU-fsxmatrix GU fsxmatrix --disk 4096 --timeout 10800
r G-GU-stress GU stress --timeout 7200
r G-GS-stress GS stress --timeout 7200
echo "$(date +%T) GENERIC DONE" >> $S
