# Build and install newfs_hammer2, mount_hammer2, fsck_hammer2, hammer2 and
# the tree's sysctl (knows vfs.hammer2.*) in the guest; sources were put in
# /usr/src by stage-image-h2.py.  Then build the stress programs.  The
# installed tools persist in the guest image.
. /root/upc/lib.sh
say "BEGIN h2setup $(cat /usr/src/UPC-TREE)"
info
for d in sbin/newfs_hammer2 sbin/mount_hammer2 sbin/fsck_hammer2 sbin/hammer2; do
	if (cd /usr/src/$d && make -j4 > /tmp/build.out 2>&1 && make install >> /tmp/build.out 2>&1); then
		say "built $d"
	else
		fail "build $d"; tail -30 /tmp/build.out
	fi
done
# Optional: without it the h2 ctr samples are empty.
if (cd /usr/src/sbin/sysctl && make -j4 > /tmp/build.out 2>&1 && make install >> /tmp/build.out 2>&1); then
	say "built sbin/sysctl"
else
	say "INFO sbin/sysctl did not build (h2 counters unavailable)"; tail -15 /tmp/build.out
fi
buildprogs
sysctl vfs.hammer2 2>&1 | sed 's/^/  /'
finish
