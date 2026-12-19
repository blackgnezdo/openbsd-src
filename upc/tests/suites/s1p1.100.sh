# 1.100: madvise(addr, 0, MADV_FREE) at the end of an anonymous mapping that is
# followed by a hole.  A stock kernel panics in uvm_map_clean/amap_lookup (or
# spins in the kernel and upcrun reports HANG): that is the BUG outcome and
# there is then no S1CHK line.  Patched: returns 0.
. /root/upc/lib.sh
. /root/upc/s1lib.sh
say "BEGIN s1p1.100"
info
buildprogs
chk 1.100 s1_100
finish
