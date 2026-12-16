# fsx matrix on FFS (sd1) and MFS: FSX_P parallel fsx per cell, each its own
# file; then fsstress; then umount/fsck/mount and a full read-back.
# FSX_CELLS limits the cells (names below), FSX_N ops per instance.
. /root/upc/lib.sh
: ${FSX_N:=20000} ${FSX_P:=4} ${SEED:=1} ${FSS_N:=5000} ${FSS_P:=8}
: ${FSX_FS:="ffs16k ffs4k mfs"}
: ${FSX_CELLS:="default nommap flush sync reopen big"}
say "BEGIN fsxmatrix fs='$FSX_FS' cells='$FSX_CELLS' N=$FSX_N P=$FSX_P"
info
# fsx -c runs "echo 3 > /proc/sys/vm/drop_caches" (Linux): give it a file to
# write so the close/open itself runs; OpenBSD has no cache-drop knob.
mkdir -p /proc/sys/vm
cellargs() {
	case $1 in
	default) echo "" ;;
	nommap) echo "-R -W" ;;
	flush) echo "-f" ;;
	sync) echo "-y" ;;
	reopen) echo "-c 50" ;;
	big) echo "-l 8388608 -o 262144" ;;
	esac
}
for fs in $FSX_FS; do
	case $fs in
	ffs16k) FFS_NEWFS="" ; mkfs1; mnt ;;
	ffs4k) FFS_NEWFS="-b 4096 -f 512"; mkfs1; mnt ;;
	# HAMMER2 (needs UPC_FS=hammer2): h2 plain, h2c always_compress=1
	h2) H2_COMP=; h2ctl always_compress 0 >/dev/null; mkfs1; mnt ;;
	h2c) H2_COMP=1; mkfs1; mnt ;;
	mfs) mkdir -p $M; mount_mfs -s 1g swap $M || { fail "mount_mfs"; continue; } ;;
	esac
	for c in $FSX_CELLS; do
		args=$(cellargs $c)
		i=0; pids=
		while [ $i -lt $FSX_P ]; do
			mkdir -p /tmp/fsx.$i
			$T/fsx -q -N $FSX_N -S $((SEED + i)) -P /tmp/fsx.$i $args $M/fsx.$c.$i \
			    > /tmp/fsx.$i/out 2>&1 &
			pids="$pids $!"; i=$((i + 1))
		done
		i=0; bad=0
		for p in $pids; do
			if ! wait $p; then
				bad=1; fail "fsx $fs/$c.$i (args '$args')"
				tail -30 /tmp/fsx.$i/out
				tail -40 /tmp/fsx.$i/*.fsxlog 2>/dev/null
			fi
			i=$((i + 1))
		done
		ops=$(cat /tmp/fsx.*/out | sed -n 's/.*All \([0-9]*\) operations completed A-OK.*/\1/p' | tr '\n' ' ')
		[ $bad = 0 ] && say "PASS fsx $fs/$c ops: $ops"
	done
	mkdir -p $M/fss
	if $T/fsstress -d $M/fss -p $FSS_P -n $FSS_N -s $SEED > /tmp/fss.out 2>&1; then
		say "PASS fsstress $fs"
	else
		fail "fsstress $fs"; tail -30 /tmp/fss.out
	fi
	if [ $fs = mfs ]; then
		find $M -type f -exec cat {} + > /dev/null || fail "read-back $fs"
		umount $M || fail "umount mfs"
	else
		remount
		n=$(find $M | wc -l)
		find $M -type f -exec cat {} + > /dev/null || fail "read-back $fs"
		say "read-back $fs $n entries"
		umnt
	fi
done
finish
