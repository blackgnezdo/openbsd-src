#!/bin/sh
# K1: first HAMMER2 batch.  HAMMER2-complete.diff on the O3e tree T14 (UPC +
# Chris's #1+#4).  Order = earliest return first, favouring places where
# HAMMER2 can expose UPC bugs (pageout that allocates, heavy
# uvm_pc_backing use, 64 KB read-modify-write pageout).
#
# Kernels (build first, see hammer2/RUNBOOK-K1.md):
#   AH1 = KASAN conf of AO5 + HAMMER2     GH1 = GENERIC.MP conf of GU5 + HAMMER2
# Guest image: ~/upck/guest-h2.raw (copy of guest.raw, staged for HAMMER2).
#
# Usage: batch-K1.sh [STEP...]   steps: smoke fsx churn pressure stress fsx2
# (default: all, in that order).  Summary: logs/summary-K1.txt.
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-K1.txt
G="--guest $HOME/upck/guest-h2.raw"
H="--env UPC_FS=hammer2 --no-fsck"
cd $T
victim() {
	tr -d '\r' < $1 | awk '
	/ ps [0-9 ]/ { sub(/.* ps /, ""); n = split($0, a, ";")
		for (i = 1; i <= n; i++) if (split(a[i], f, " ") == 4 && f[4] == "memhog" && f[2] + 0 > rss[f[1]] + 0) rss[f[1]] = f[2] + 0 }
	/UVM: pid [0-9]+ \(/ { match($0, /UVM: pid [0-9]+/); k[substr($0, RSTART + 9, RLENGTH - 9)] = 1 }
	END { big = 0; for (p in rss) if (rss[p] > big) { big = rss[p]; hog = p }
		out = ""; for (p in k) out = out (p == hog ? "hog" : "OTHER(pid " p ",maxrss " rss[p] "K)") " "
		print (out == "" ? "none" : out) }'
}
# h2wq: the largest count seen per HAMMER2/UPC wait channel
h2wq() {
	tr -d '\r' < $1 | sed -n 's/.* h2 wq //p' | tr ' ' '\n' | awk -F= 'NF == 2 && $2 + 0 > m[$1] + 0 {m[$1] = $2 + 0} END {for (k in m) printf "%s=%d ", k, m[k]}'
}
r() { log=$1; shift; ./upcrun.py $G "$@" $L/$log.log > $L/$log.txt 2>&1
	echo "$(date +%T) $log: $(tail -1 $L/$log.txt) fails=$(grep -ac 'UPC [0-9:]* FAIL' $L/$log.log) passes=$(grep -ac 'UPC [0-9:]* PASS' $L/$log.log) $(grep -aoE 'UVM: pid [0-9]+ \([a-z]+\)|UPCRUN (HANG|STALL [0-9]+: [a-z(A-Z) /]+)|WANTDDB [0-9]+|hog: [A-Za-z ]*[0-9]+ MB|OK memhog W [0-9]+|FAIL [^"]{0,60}|panic: [^"]*|KASAN: [^"]{0,80}|witness: [^"]*|lock order reversal|h2 bulkfree rc=[1-9][^"]{0,40}|END rc=[a-z]+' $L/$log.log | sort -u | tr '\n' ' ' | cut -c1-400) victim=$(victim $L/$log.log) h2wq_max=[$(h2wq $L/$log.log)]" >> $S; }
P="--env PR_PS=1 --env PR_WCHAN=1 --stall-ddb 30 --timeout 2400"
steps=${*:-smoke fsx churn pressure stress fsx2}
echo "$(date +%T) K1 start: $steps; AH1 $(cat ~/upck/kern/AH1/COMMIT 2>/dev/null); GH1 $(cat ~/upck/kern/GH1/COMMIT 2>/dev/null)" >> $S
for s in $steps; do case $s in
smoke)	r K1-AH1-smoke AH1 h2smoke $H --timeout 1200 ;;
fsx)	r K1-AH1-fsx AH1 fsxmatrix $H --disk 4096 --env "FSX_FS=h2 h2c" --env "FSX_CELLS=default flush nommap" --timeout 3600 ;;
churn)	r K1-AH1-churn-2G AH1 h2churn $H --disk 4096 --stall-ddb 60 --timeout 2400
	r K1-AH1-churn-768M AH1 h2churn $H --disk 4096 --mem 768M --stall-ddb 60 --timeout 2400 ;;
pressure)
	# O3e load with the writers on HAMMER2 (ffs reference: O3e-AO5-*, O3e-GU5-*)
	r K1-AH1-pressure-768M AH1 pressure $H --disk 8192 --mem 768M --env PR_Z=96 $P
	r K1-AH1-pressure-2G AH1 pressure $H --disk 8192 $P
	r K1-AH1-swap-2G AH1 pressure $H --disk 8192 --env PR_SWAP=1 $P
	r K1-GH1-pressure-768M GH1 pressure $H --disk 8192 --mem 768M --env PR_Z=96 $P
	r K1-GH1-pressure-2G GH1 pressure $H --disk 8192 $P ;;
stress)	r K1-AH1-stress AH1 stress $H --disk 4096 --timeout 3600 ;;
fsx2)	r K1-AH1-fsx2 AH1 fsxmatrix $H --disk 4096 --env "FSX_FS=h2 h2c" --env "FSX_CELLS=sync reopen big" --timeout 3600 ;;
*)	echo "unknown step $s" >> $S ;;
esac; done
echo "$(date +%T) K1 DONE $steps" >> $S
