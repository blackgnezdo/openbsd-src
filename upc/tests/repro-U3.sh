#!/bin/sh
# U3: nfs_inactive -> nfs_invalidate_pages -> uvm_pc_revalidate_begin -> vref
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-U3.txt
cd $T
r() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1; echo "$(date +%T) $log: $(tail -1 $L/$log.txt) $(grep -ao 'panic: [^"]*' $L/$log.log | head -1 | cut -c1-80)" >> $S; }
r U3-A-mode1 A nfssilly --env NFS_MODE=1 --timeout 900
r U3-A-mode0 A nfssilly --env NFS_MODE=0 --timeout 900
r U3-B-mode1 B nfssilly --env NFS_MODE=1 --timeout 900
r U3-C-mode1 C nfssilly --env NFS_MODE=1 --timeout 900
echo "U3 DONE" >> $S
