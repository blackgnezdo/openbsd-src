# Bulkfree under write load.  In K1 every "hammer2 bulkfree" returned EBUSY:
# its MNT_WAIT sync skips locked vnodes and gives up after one retry, and
# with writers some vnode is always locked.  With k2-bulkfree-waitbusy.diff
# it retries for up to ~10 s.  4 writers rewrite 4 x 192 MB for BF_T
# seconds on a 4 GB disk (fills in a few minutes unless bulkfree frees),
# bulkfree every H2_BULKFREE s.  Then the UPC verifying programs run with
# bulkfree active, then remount, fsck_hammer2, re-verify.  A bulkfree that
# frees a live block shows up as a content FAIL, fsck damage or a
# hammer2_chain_testcheck message.
. /root/upc/lib.sh
UPC_FS=hammer2; : ${H2_BULKFREE:=20}; . $T/fs-hammer2.sh
: ${BF_T:=600} ${STRESS_T:=120} ${SEED:=1}
MD=/var/tmp/upcmodel
say "BEGIN h2bulkfree t=$BF_T every=${H2_BULKFREE}s"
info
buildprogs
mkfs1; mnt
run memhog-W memhog -W -t $BF_T -j 4 -z 192 $M
say "bulkfree passes completed (kernel log): $(dmesg | grep -c 'bulkfree pass statistics')"
rm -rf $MD; mkdir -p $MD $M/v
run growwrite growwrite -t $STRESS_T -j 4 -s $SEED -K -M $MD $M/v
run redirty redirty -t $STRESS_T -j 4 -s $SEED -M $MD/redirty.model $M/v
remount
run growwrite-R growwrite -R -M $MD $M/v
run redirty-R redirty -R -M $MD/redirty.model $M/v
dmesg | grep -E 'testcheck|bulkfree.*(ERR|error)|hammer2.*error' | tail -10 | sed 's/^/  dmesg /'
umnt
finish
