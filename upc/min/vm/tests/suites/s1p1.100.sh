# 1.100: msync and madvise(MADV_FREE) of a page below every mapping (progs/s1_100.c).
# Stock returns 0 (BUG), patched fails.  S1 showed the old len == 0 recipe
# does not reach the bug: stock returned 0 without a panic.
. /root/upc/lib.sh
. /root/upc/s1lib.sh
say "BEGIN s1p1.100"
info
buildprogs
chk 1.100 s1_100
finish
