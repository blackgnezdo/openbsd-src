# Gate: newfs/mount/write/read/remount/fsck on HAMMER2, across the 512-byte
# embedded-data and 64 KB block boundaries, compressed and not.  Short.
. /root/upc/lib.sh
UPC_FS=hammer2; . $T/fs-hammer2.sh
say "BEGIN h2smoke"
info
mkfs1; mnt
for s in 0 1 511 512 513 4095 4096 65535 65536 65537 200000 1048576; do
	dd if=/dev/urandom of=/tmp/ref.$s bs=$s count=1 2>/dev/null || : > /tmp/ref.$s
	cp /tmp/ref.$s $M/f.$s || fail "cp $s"
done
dd if=/dev/zero of=$M/zeros bs=64k count=64 2>/dev/null
h2ctl always_compress 1 >/dev/null
dd if=/dev/zero of=$M/zeros.c bs=64k count=64 2>/dev/null
cp /tmp/ref.1048576 $M/rand.c
h2ctl always_compress 0 >/dev/null
# overwrite prefixes of g across the boundaries (exercise only, not verified)
cp /tmp/ref.511 $M/g; for s in 600 70000 513 100 0 65537; do
	dd if=/tmp/ref.1048576 of=$M/g bs=$s count=1 conv=notrunc 2>/dev/null
done
remount
for s in 0 1 511 512 513 4095 4096 65535 65536 65537 200000 1048576; do
	cmp -s /tmp/ref.$s $M/f.$s || fail "content f.$s after remount"
done
cmp -s /tmp/ref.1048576 $M/rand.c || fail "content rand.c (always_compress)"
dd if=/dev/zero of=/tmp/zeros bs=64k count=64 2>/dev/null
cmp -s /tmp/zeros $M/zeros || fail "zeros not zero"
cmp -s /tmp/zeros $M/zeros.c || fail "zeros.c not zero (always_compress)"
say "df $(df -k $M | tail -1)"
umnt
fsck_hammer2 -n /dev/r${DEV#/dev/} > /tmp/fsck.out 2>&1 || { fail "fsck_hammer2"; tail -30 /tmp/fsck.out; }
finish
