# 1.172: uvn_get() slept in uvm_wait() with the object lock held.  Run with
# --mem 128M.  Four processes read pages of one 640 MB sparse file through a
# shared mapping (several times the RAM of the guest) for S3LOOP seconds
# (default 100); progs/s3_172 reports BUG when no process reads a page for 60 s.
# A hang of the whole guest (upcrun HANG) on S0 is the BUG outcome too.
# Probabilistic: OK on S0 means that no stall happened.
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
. /root/upc/s3lib.sh
say "BEGIN s3p1.172"
info
buildprogs
: ${S3LOOP:=100}

c1172() {
	_pm=$(physmem_mb)
	[ $_pm -le 400 ] || { v 1.172 SKIP "guest has $_pm MB: run with --mem 128M"; return; }
	s1_clean
	echo "INFO physmem $_pm MB, 640 MB sparse file, 4 readers, $S3LOOP s"
	s3_172 $IMGD/big172 $S3LOOP 4 640
}
chk 1.172 c1172
s1_clean
sync
finish
