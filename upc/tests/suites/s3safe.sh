# S3, checks that should not panic either kernel (S0 = upstream 409832006bc,
# S1 = S0 + series1): 1.07 1.211 1.87.  Each prints one
# "S1CHK <id> OK|BUG|SKIP detail" line: BUG is the stock behaviour the patch
# fixes, OK the fixed one.  Only harness problems call fail.
# 1.211 and 1.87 use the write-error setup of S1 (host FFS on sd1a, vnd0 over a
# sparse file on it, uappnd on the file makes every write fail); they come
# last because the filesystem under test is left damaged.
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
. /root/upc/s3lib.sh
say "BEGIN s3safe"
info
buildprogs

# 1.07: ftruncate() extending a file on a full FFS fails with ENOSPC; stock
# had already told UVM the new size.
c107() {
	plain_fs 8 -O 1 -b 8192 -f 1024 || { v 1.07 SKIP "filesystem setup"; plain_down; return; }
	touch $VM/f07 || { v 1.07 SKIP "touch"; plain_down; return; }
	dd if=/dev/zero of=$VM/fill bs=8k 2>/dev/null
	sync
	echo "INFO $(df -k $VM | tail -1)"
	s3_07 $VM/f07
	rm -f $VM/fill
	plain_down
}
chk 1.07 c107

# 1.211: UFS2 inode block initialisation.  Fill cg 0's initialised inodes up
# to the last one with working writes, then fail every write and create one
# more file on an async mount (so that only the new inode block's own write
# is synchronous on the patched kernel).
c1211() {
	werr_setup2 -O 2 -b 8192 -f 1024 && mount -o async /dev/vnd0a $VM || { v 1.211 SKIP "setup failed"; werr_teardown; return; }
	s3_211 prep /dev/rvnd0a $VM > /tmp/c211.prep 2>&1; _rc=$?
	cat /tmp/c211.prep
	_p=$(sed -n 's/^PREP //p' /tmp/c211.prep)
	if [ $_rc != 0 ] || [ -z "$_p" ]; then v 1.211 SKIP "prep failed: $(tr '\n' ' ' < /tmp/c211.prep)"; werr_teardown; return; fi
	set -- $_p
	echo "INFO cg0 initediblk $1, ipg $2, ncg $3, trigger inode $4"
	werr_on all
	werr_probe all || { v 1.211 SKIP "vnd does not fail writes as expected (probe rc $?)"; werr_teardown; return; }
	s3_211 boom $VM $4 $2
	werr_teardown
}
chk 1.211 c1211

# 1.87: ftruncate() of a file with an indirect block while the inode write
# fails: the blocks must not be freed.
c187() {
	werr_setup && mount /dev/vnd0a $VM || { v 1.87 SKIP "setup failed"; werr_teardown; return; }
	dd if=/dev/zero of=$VM/f87 bs=8k count=40 2>/dev/null
	sync; sleep 1
	werr_on all
	werr_probe all || { v 1.87 SKIP "vnd does not fail writes as expected (probe rc $?)"; werr_teardown; return; }
	s3_87 $VM/f87
	werr_teardown
}
chk 1.87 c187
sync
finish
