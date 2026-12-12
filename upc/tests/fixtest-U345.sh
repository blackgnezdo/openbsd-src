#!/bin/sh
# Test proposed fixes U3 d5184fc21, U5 b22ac6ca2, U4 5131f64b8 (cherry-picked
# in that order onto 53e83b2c79f = KASAN UPC tree + U2 fix + option UPC).
# Kernel AF = KASAN_SYZKALLER (KASAN + WITNESS + option UPC) of $C.
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-U345fix.txt
C=63e8b8ae9be75c004f56409f111d749f2de1897d
cd $T
echo "$(date +%T) tree $C = 53e83b2c79f + d5184fc2140 (U3) + b22ac6ca2fc (U5) + 5131f64b89f (U4)" >> $S
(cd ~/kasan-triage && bin/kasan negtest $C) > $L/U345fix-negtest.txt 2>&1
echo "$(date +%T) negtest: rc=$? $(grep -E 'summary:|STATUS:' $L/U345fix-negtest.txt | tr '\n' ' ')" >> $S
r() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1; echo "$(date +%T) $log: $(tail -1 $L/$log.txt) $(grep -aoE 'vref used[^"]*|panic: [^"]*|KASAN: invalid[^"]*|witness: [^"]*' $L/$log.log | head -2 | tr '\n' ' ' | cut -c1-140)" >> $S; }
for i in 1 2 3; do r U3fix-silly-$i AF nfssilly --env NFS_MODE=1 --timeout 900; done
r U45fix-nfsrw-m1 AF nfsrw --env "NFS_MODES=1" --timeout 1800
r U45fix-nfsrw-m0 AF nfsrw --env "NFS_MODES=0" --timeout 1800
r U345fix-nfs-m1 AF nfs --env NFS_MODES=1 --timeout 7200
r U345fix-nfs-m0 AF nfs --env NFS_MODES=0 --timeout 7200
echo "$(date +%T) U345fix DONE" >> $S
