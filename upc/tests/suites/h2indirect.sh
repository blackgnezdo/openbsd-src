# 241533f0c: indirect blocks wider than their parent's key range.  Many
# inodes in one directory (inode keys), plus a sparse file with 64 KB writes
# scattered over a wide range (data keys), in create/sync/delete/sync rounds
# so the flusher splits and folds indirect blocks
# (hammer2_chain_create_indirect, hammer2_chain_indirect_maintenance).
# Without the fix this can panic: "collision" in hammer2_chain_insert or
# "overlapping elements" in hammer2_base_insert.  Then remount, fsck, verify.
. /root/upc/lib.sh
UPC_FS=hammer2; H2_BULKFREE=0; . $T/fs-hammer2.sh
: ${IN_ROUNDS:=6} ${IN_FILES:=6000} ${IN_SPARSE:=3000}
say "BEGIN h2indirect rounds=$IN_ROUNDS files=$IN_FILES sparse=$IN_SPARSE"
info
mkfs1; mnt
mkdir -p $M/d
dd if=/dev/urandom of=/tmp/blk bs=64k count=1 2>/dev/null
r=0
while [ $r -lt $IN_ROUNDS ]; do
	i=0
	while [ $i -lt $IN_FILES ]; do : > $M/d/f$r.$i; i=$((i + 1)); done
	sync
	# delete about 2/3 of this round's files, keeping every third
	i=0
	while [ $i -lt $IN_FILES ]; do
		[ $((i % 3)) = 0 ] || rm -f $M/d/f$r.$i
		i=$((i + 1))
	done
	# sparse: 64 KB blocks at pseudo-random 64 KB-aligned offsets up to 64 GB
	j=0
	while [ $j -lt $IN_SPARSE ]; do
		o=$(( (r * 7919 + j * 104729) % 1048576 ))
		dd if=/tmp/blk of=$M/sparse bs=64k seek=$o count=1 conv=notrunc 2>/dev/null || { fail "sparse write r$r j$j"; break; }
		echo $o >> /tmp/sparse.offs
		j=$((j + 1))
	done
	sync
	say "round $r: $(ls $M/d | wc -l | tr -d ' ') files, $(df -k $M | awk 'NR==2 {print $3"K used"}')"
	r=$((r + 1))
done
n=$(ls $M/d | wc -l | tr -d ' ')
remount
[ "$(ls $M/d | wc -l | tr -d ' ')" = "$n" ] || fail "file count after remount"
for o in $(sort -un /tmp/sparse.offs | awk 'NR % 50 == 1'); do
	dd if=$M/sparse of=/tmp/rb bs=64k skip=$o count=1 2>/dev/null
	cmp -s /tmp/rb /tmp/blk || { fail "sparse block $o after remount"; break; }
done
# delete everything, so maintenance folds the indirect blocks back up
rm -rf $M/d $M/sparse; sync
remount
umnt
finish
