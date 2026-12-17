# fork(2) racing mount(2) over the forking process's cwd (checkdirs must
# not miss a child whose fork is in progress).  progs/forkmount.c; a 16 MB
# FFS image on vnd2, mounted read-only over /var/tmp/fmdir repeatedly.
#   FM_SECS   seconds per run (default 600)
#   FM_FDS    extra descriptors, space separated, one run each (default
#             "0 32": 32 puts fd_lastfile past NDFILE, so fdcopy() allocates)
#   FM_FORKERS, FM_CHURN  forking and mmap-churn threads (4, 2)
. /root/upc/lib.sh
: ${FM_SECS:=600} ${FM_FDS:="0 32"} ${FM_FORKERS:=4} ${FM_CHURN:=2}
say "BEGIN forkmount secs=$FM_SECS fds='$FM_FDS' forkers=$FM_FORKERS churn=$FM_CHURN"
info
buildprogs
IMG=/var/tmp/fm.img D=/var/tmp/fmdir
mkdir -p $D
dd if=/dev/zero of=$IMG bs=1m count=16 2>/dev/null
vnconfig vnd2 $IMG || { fail vnconfig; finish; exit 1; }
printf 'a a\n\n\n\nw\nq\n' | disklabel -E vnd2 >/dev/null 2>&1
newfs -q /dev/rvnd2a >/dev/null || { fail "newfs vnd2a"; finish; exit 1; }
say "kern.maxproc $(sysctl -n kern.maxproc) nprocs $(sysctl -n kern.nprocs)"
for n in $FM_FDS; do
	run forkmount-fd$n forkmount -t $FM_SECS -f $FM_FORKERS -c $FM_CHURN -n $n -v /dev/vnd2a $D
	grep -E '^INFO (rounds|forkmount)' /tmp/forkmount-fd$n.out | sed 's/^/  /'
	mount | grep -q " on $D " && { fail "$D still mounted"; umount -f $D; }
done
vnconfig -u vnd2
finish
