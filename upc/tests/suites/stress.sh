# Plan items 3a, 3b, 3d, 3f on a fresh FFS (sd1a): run, umount/fsck/mount
# (cold cache), verify.  STRESS_T seconds per program, STRESS_J threads.
. /root/upc/lib.sh
: ${STRESS_T:=120} ${STRESS_J:=8} ${SEED:=1} ${STRESS:="warmread growwrite redirty redirty_x truncmap"}
MD=/var/tmp/upcmodel
say "BEGIN stress '$STRESS' t=$STRESS_T j=$STRESS_J"
info
buildprogs
mkfs1; mnt
rm -rf $MD; mkdir -p $MD
for s in $STRESS; do
	d=$M/$s; mkdir -p $d
	case $s in
	warmread)
		run warmread warmread -t $STRESS_T -j $STRESS_J -s $SEED $d ;;
	growwrite)
		run growwrite growwrite -t $STRESS_T -j 4 -s $SEED -K -M $MD $d
		remount
		run growwrite-R growwrite -R -M $MD $d ;;
	redirty|redirty_x)
		x=; [ $s = redirty_x ] && x=-x
		run $s redirty -t $STRESS_T -j 4 -s $SEED $x -M $MD/$s.model $d
		remount
		run $s-R redirty -R -M $MD/$s.model $d ;;
	truncmap)
		run truncmap truncmap -t $STRESS_T -j 4 -s $SEED -K -M $MD $d
		remount
		run truncmap-R truncmap -R -M $MD $d ;;
	esac
done
umnt
finish
