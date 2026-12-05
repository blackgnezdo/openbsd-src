#!/bin/sh
# Compare the functions harness.c copies from ext2fs_inode.c with the tree.
# usage: sh check_copies.sh [path to sys/ufs/ext2fs/ext2fs_inode.c]
H=$(dirname "$0")/harness.c
S=${1:-$(dirname "$0")/../../../../../../sys/ufs/ext2fs/ext2fs_inode.c}
ext() { awk -v f="$2" 'index($0, f "(") == 1 { p = 1; print prev }
	p { print } p && $0 == "}" { exit } { prev = $0 }' "$1"; }
rc=0
for f in ext2fs_size ext2fs_setsize ext2fs_inactive ext2fs_set_atime ext2fs_set_mtime ext2fs_set_ctime; do
	ext "$S" $f > /tmp/check_copies.$$.a
	ext "$H" $f > /tmp/check_copies.$$.b
	if cmp -s /tmp/check_copies.$$.a /tmp/check_copies.$$.b; then
		echo "same: $f"
	else
		echo "DIFFERS: $f"; rc=1
	fi
done
rm -f /tmp/check_copies.$$.a /tmp/check_copies.$$.b
exit $rc
