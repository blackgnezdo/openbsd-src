# Build and install the UPC tree's libkvm, libfuse, top, vmstat, systat and
# pstat in the guest (headers were installed by stage-image.py), then build
# the regress programs.  Persistent in the guest image.
. /root/upc/lib.sh
say "BEGIN setup $(cat /usr/src/UPC-TREE)"
info
for d in lib/libkvm lib/libfuse usr.bin/top usr.bin/vmstat usr.bin/systat usr.sbin/pstat; do
	if (cd /usr/src/$d && make -j4 > /tmp/build.out 2>&1 && make install >> /tmp/build.out 2>&1); then
		say "built $d"
	else
		fail "build $d"; tail -30 /tmp/build.out
	fi
done
for d in sys/uvm/upc sys/kern/msync_file sys/kern/vnode_recycle sys/kern/upc_bench sys/ffs; do
	(cd /usr/src/regress/$d && make -j4 > /tmp/build.out 2>&1) && say "built regress/$d" ||
	    { fail "build regress/$d"; tail -30 /tmp/build.out; }
done
buildprogs
ls $B
finish
