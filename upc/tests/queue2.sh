#!/bin/sh
# After queue.sh: NFS runs that really switch vfs.nfs.upcenable (nfsupc).
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-A.txt
until grep -q '^QUEUE-DONE' $S 2>/dev/null; do sleep 60; done
cd $T
r() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1; echo "$(date +%T) $log: $(tail -1 $L/$log.txt) $(grep -ao 'panic: [^"]*' $L/$log.log | head -1 | cut -c1-80)" >> $S; }
r U3-A-mode0-real A nfssilly --env NFS_MODE=0 --timeout 900
r A-nfs-mode0 A nfs --env NFS_MODES=0 --timeout 7200
r A-nfs-mode1 A nfs --env NFS_MODES=1 --timeout 7200
echo QUEUE2-DONE >> $S
