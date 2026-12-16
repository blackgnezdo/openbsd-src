#!/bin/sh
# K1b: HAMMER2 memory safety on AH1 (KASAN).  smoke on 8G and 3G disks (the
# 8G pressure runs failed every freemap allocation; 2G/4G work), then the
# non-resource-limited steps with witness reporting LORs without stopping
# (WITNESS_WATCH=2, --lor-ok).  Usage: batch-K1b.sh [STEP...]
# steps: smoke8g smoke3g fsx stress fsx2
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-K1.txt
G='--guest $HOME/upck/guest-h2.raw'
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
W="--env WITNESS_WATCH=2 --lor-ok"
steps=${*:-smoke8g smoke3g fsx stress fsx2}
echo "$(date +%T) K1b start: $steps" >> $S
for s in $steps; do case $s in
smoke8g) r K1b-AH1-smoke-8G AH1 h2smoke $H $W --disk 8192 --timeout 1200 ;;
smoke3g) r K1b-AH1-smoke-3G AH1 h2smoke $H $W --disk 3072 --timeout 1200 ;;
fsx)	r K1b-AH1-fsx AH1 fsxmatrix $H $W --disk 4096 --env "FSX_FS=h2 h2c" --env "FSX_CELLS=default flush nommap" --timeout 3600 ;;
stress)	r K1b-AH1-stress AH1 stress $H $W --disk 4096 --timeout 3600 ;;
fsx2)	r K1b-AH1-fsx2 AH1 fsxmatrix $H $W --disk 4096 --env "FSX_FS=h2 h2c" --env "FSX_CELLS=sync reopen big" --timeout 3600 ;;
*)	echo "unknown step $s" >> $S ;;
esac; done
echo "$(date +%T) K1b DONE $steps" >> $S
