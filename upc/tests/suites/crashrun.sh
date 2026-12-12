# Plan item 3c, phase 1: fsynclat writers + fsync loop on sd1a until the
# runner hard-stops the VM on "FSYNCLAT CHECKPOINT $CRASH_AT".
. /root/upc/lib.sh
: ${CRASH_T:=0} ${STRESS_J:=4} ${SEED:=1}
say "BEGIN crashrun"
info
buildprogs
mkfs1; mnt
rm -f /var/tmp/fsynclat.journal*
sync
fsynclat -t $CRASH_T -j $STRESS_J -s $SEED -J /var/tmp/fsynclat.journal $M 2>&1
fail "fsynclat returned before the hard stop"
finish
