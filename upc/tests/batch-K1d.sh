#!/bin/sh
# K1d: ENOMEM fix A (k1-backing-waitva.diff) + the K1c diagnostic on TH
# (h2k1e).  AH1e = KASAN_SYZKALLER, GH1e = GENERIC.MP + option UPC.  K1b's
# failing steps on AH1e, pressure-2G on both.  Usage: batch-K1d.sh [STEP...]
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
P="--env PR_PS=1 --env PR_WCHAN=1 --stall-ddb 30 --timeout 2400"
diag() { echo "$(date +%T) $1 diag: $(tr -d '\r' < $L/$1.log | grep -aoE 'upc_backing_alloc: [a-z_]+(\([a-z_]+\))? failed \(n=[0-9]+\) size [0-9]+' | sed 's/upc_backing_alloc: //; s/ failed (n=\([0-9]*\)) size \([0-9]*\)/ \2 \1/' | awk '{k=$1" size "$2; c[k]++; if ($3+0 > m[$1]+0) m[$1]=$3} END {for (k in c) printf "%s lines=%d; ", k, c[k]; for (s in m) printf "%s max_n=%d; ", s, m[s]}') umount_f: $(tr -d '\r' < $L/$1.log | grep -aoE 'umount -f /mnt/t (ok|failed)|fsck_hammer2 after umount -f: rc=[0-9]+' | head -2 | tr '\n' ' ')" >> $S; }
steps=${*:-nommap fsx2 stress pressure-AH1e pressure-GH1e}
echo "$(date +%T) K1d start: $steps" >> $S
for s in $steps; do case $s in
nommap)	r K1d-AH1e-fsx-nommap AH1e fsxmatrix $H $W --disk 4096 --env FSX_FS=h2 --env FSX_CELLS=nommap --timeout 1800
	diag K1d-AH1e-fsx-nommap ;;
fsx2)	r K1d-AH1e-fsx2 AH1e fsxmatrix $H $W --disk 4096 --env "FSX_FS=h2 h2c" --env "FSX_CELLS=sync reopen big" --timeout 3600
	diag K1d-AH1e-fsx2 ;;
stress)	r K1d-AH1e-stress AH1e stress $H $W --disk 4096 --timeout 3600
	diag K1d-AH1e-stress ;;
pressure-*) k=${s#pressure-}
	r K1d-$k-pressure-2G $k pressure $H $W --disk 8192 $P
	diag K1d-$k-pressure-2G ;;
*)	echo "unknown step $s" >> $S ;;
esac; done
echo "$(date +%T) K1d DONE $steps" >> $S
