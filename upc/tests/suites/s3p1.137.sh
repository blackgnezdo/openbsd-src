# 1.137: uvm_pageclean() vs the pagedaemon.  Run with --mem 256M --disk 256.
# Four workers dirty and truncate 24 MB shared mappings of files on sd1a while
# a hog cycles through anonymous memory (half of RAM), so that the pagedaemon
# keeps scanning the queues for S3LOOP seconds (default 120).  A pagedaemon
# panic on S0 is the BUG outcome (no S1CHK line).  Probabilistic: OK on S0
# means the window was not hit.
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
. /root/upc/s3lib.sh
say "BEGIN s3p1.137"
info
buildprogs
: ${S3LOOP:=120}

c1137() {
	_pm=$(physmem_mb)
	[ $_pm -le 700 ] || { v 1.137 SKIP "guest has $_pm MB: run with --mem 256M"; return; }
	s1_clean
	lbl sd1 "" && newfs -q /dev/rsd1a >/dev/null && mount /dev/sd1a $HM || { v 1.137 SKIP "no filesystem on sd1a"; return; }
	echo "INFO physmem $_pm MB, hog $((_pm / 2)) MB, 4 x 24 MB mappings, $S3LOOP s"
	s3_137 $HM $S3LOOP 4 24 $((_pm / 2))
	umount $HM >/dev/null 2>&1
}
chk 1.137 c1137
sync
finish
