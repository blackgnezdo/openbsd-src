#!/bin/sh
# O3e: Chris's request (2026-12-14 20:59 PT): "try just #1 and #4 and see
# if that fixes it?  Then, #2 if needed?"
#
#   upc-fault-wait-1+4.diff        #1 (40-wait cap with swap full,
#                                  uvm_reclaim_fault_expired) + #4 (swap-in,
#                                  file-backed fault alloc, amap_copy through
#                                  the counted wait).  No #2, no #3.
#   upc-fault-wait-2-over-1+4.diff #2 on top (small process: 4x limit, no
#                                  early no-progress ENOMEM).  Still no #3.
#
# Kernels (same configs as GU4/AO4, see ~/upck/kern/GU4/COMMIT):
#   GU5 = GENERIC.MP + option UPC, #1+#4     AO5 = KASAN_SYZKALLER, #1+#4
#   GU6 = GENERIC.MP + option UPC, #1+#2+#4  (only if GU5 is not fixed)
#
# Usage: fixtest-O3e.sh KERN [KERN...]   e.g. fixtest-O3e.sh GU5 AO5
#
# Load is the one in the email: swap off, 768M (PR_Z=96) and 2G guests,
# memhog -H holding ~90% of RAM, four memhog -W file writers; swap on (1G
# sd0b) at 768M and 3x at 2G.
#
# What to look for in summary-O3e.txt:
#   fixed:   swap off -> "UVM: pid N (memhog)" kill and "OK memhog W" (the
#            hog dies, writers survive), no "UPCRUN HANG/STALL".
#   #3 case: "FAIL memhog" (a writer, i.e. the small process, was killed)
#            or a KILL whose pid is not the hog's: victim= below says which.
#   old waits: old3_max > 0 means a fault slept in flt_noram1/fltamapcopy/
#            upc_page, which #4 should have removed.
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-O3e.txt
cd $T
# victim: which process the kernel killed.  The ps sampler logs
# "pid rss wchan comm"; the largest-RSS memhog is the hog (-H).
victim() {
	tr -d '\r' < $1 | awk '
	/ ps [0-9 ]/ { sub(/.* ps /, ""); n = split($0, a, ";")
		for (i = 1; i <= n; i++) if (split(a[i], f, " ") == 4 && f[4] == "memhog" && f[2] + 0 > rss[f[1]] + 0) rss[f[1]] = f[2] + 0 }
	/UVM: pid [0-9]+ \(/ { match($0, /UVM: pid [0-9]+/); k[substr($0, RSTART + 9, RLENGTH - 9)] = 1 }
	END { big = 0; for (p in rss) if (rss[p] > big) { big = rss[p]; hog = p }
		out = ""; for (p in k) out = out (p == hog ? "hog" : "OTHER(pid " p ",maxrss " rss[p] "K)") " "
		print (out == "" ? "none" : out) }'
}
r() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1
	wq=$(tr -d '\r' < $L/$log.log | grep -a ' ps wq ')
	echo "$(date +%T) $log: $(tail -1 $L/$log.txt) $(grep -aoE 'UVM: pid [0-9]+ \([a-z]+\)|UPCRUN (HANG|STALL [0-9]+: [a-z(A-Z) /]+)|WANTDDB [0-9]+|hog: [A-Za-z ]*[0-9]+ MB|hog: MEMHOG [0-9]+|OK memhog W [0-9]+|FAIL memhog[^"]*|panic: [^"]*|KASAN: invalid[^"]*|witness: [^"]*' $L/$log.log | sort -u | tr '\n' ' ' | cut -c1-300) victim=$(victim $L/$log.log) killtime=$(grep -aoE 'KILL .*' $L/$log.log | head -1 | cut -c1-80) old3_max=$(echo "$wq" | sed -n 's/.*old3=\([0-9]*\).*/\1/p' | sort -n | tail -1) new_max=$(echo "$wq" | sed -n 's/.*new=\([0-9]*\).*/\1/p' | sort -n | tail -1) maxswap=$(grep -aoE 'swap [0-9]+K used' $L/$log.log | awk '{print $2}' | sort -n | tail -1)" >> $S; }
P="--env PR_PS=1 --env PR_WCHAN=1 --stall-ddb 30 --timeout 2400"
for K in "$@"; do
	echo "$(date +%T) kernel $K: $(cat ~/upck/kern/$K/COMMIT 2>/dev/null)" >> $S
	r O3e-$K-pressure-768M $K pressure --mem 768M --env PR_Z=96 $P
	r O3e-$K-pressure-2G $K pressure $P
	r O3e-$K-swap-768M $K pressure --mem 768M --env PR_Z=96 --env PR_SWAP=1 $P
	for i in 1 2 3; do r O3e-$K-swap-2G-$i $K pressure --env PR_SWAP=1 $P; done
	# #4 changes the file-backed fault path: quick fsx/NFS sanity
	r O3e-$K-U2-repro $K fsxmatrix --env FSX_FS=ffs16k --env FSX_CELLS=flush --timeout 1800
	r O3e-$K-U45-nfsrw $K nfsrw --env "NFS_MODES=1 0" --timeout 1800
done
echo "$(date +%T) O3e DONE $*" >> $S
