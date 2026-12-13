Cold reads, per-open streams and pressure/refault qualification
============================================================

This is an opt-in native OpenBSD protocol. It supplies workloads and
records evidence; it does not contain a native build, boot, throughput
or reclaim result. Build coldread with the native user headers:

    make coldread

Use the same machine, disk layout, source dataset, mount options and
device layer for each kernel. Record the kernel build/configuration and
source identity separately; uname alone is not a source-tree binding.
Alternate the baseline and candidate kernels across trials.
Report cold and warm rows separately, including every failure and skip.

Prepare once, before the cache boundary
--------------------------------------

Use a dedicated FFS filesystem present in fstab, for example /bench.
The dataset is disposable but the runner never removes it or overwrites
existing files. Its tools, current directory and output must be outside
that filesystem. Prefer an otherwise idle physical disk so unrelated
partitions and swap do not contaminate its aggregate counters.

    sh /path/to/upc_bench/run-cold.sh prepare /bench/data 268435456

This writes a dense 256 MiB stream plus sixteen dense text files totaling
256 MiB. It fsyncs the files and records their hashes during preparation.
It needs about twice the requested data space. Preparation may warm all
the data. Preserve that layout between kernels. The measured runner does
not create, rewrite, hash, map or pre-read the data after its cold reset.
Partial preparation fails and remains visible for operator inspection.

The examples assume the helper binary is beside the script. Set COLDREAD
to an absolute binary path when using a separate object directory.

Measure one case per successful reset
------------------------------------

The output directory must be new and its parent must exist. The disk name
is the one hw.diskstats entry whose reads correspond to the test storage.
For a plain /dev/sd1a filesystem this is usually sd1. For stacked storage,
record and deliberately select one layer; never sum its counters with
those of its backing devices. The script cannot infer that relationship.

    sh /path/to/upc_bench/run-cold.sh cold /bench /bench/data sd1 \
        /results/candidate-seq-4k-1 seq 4096
    sh /path/to/upc_bench/run-cold.sh cold /bench /bench/data sd1 \
        /results/candidate-seq-64k-1 seq 65536
    sh /path/to/upc_bench/run-cold.sh cold /bench /bench/data sd1 \
        /results/candidate-independent-1 independent 4096
    sh /path/to/upc_bench/run-cold.sh cold /bench /bench/data sd1 \
        /results/candidate-dup-1 dup 4096

Cold mode requires root, performs a real umount followed by mount using
the named fstab entry, and aborts if either fails. It never uses force or
mount -u. It refuses the root filesystem and checks that the expected FFS
mount returns. A fresh boot followed by a first read of the same prepared
dataset is another useful manual control. Record that boot boundary and
all intervening access; this runner implements the remount route.

The sequential mode uses one open description and pread through the full
file exactly once, with bounded private buffers. Destination pages are
touched before timing. Independent mode starts two child readers together,
each with its own open description and a disjoint half of the same file.
The dup mode uses fork and dup to share one open description, still reading
disjoint halves with explicit offsets. This avoids duplicated data reads
being mistaken for two independent cold streams. It also exercises the
intended difference between independent opens and shared per-open hints.

The helper reports exact byte counts and per-reader elapsed time. Use the
outer real time for aggregate two-reader throughput, not a sum or mean of
the child elapsed times. Fork, open and barrier overhead is included in
that outer interval. The helper consumes only the first and last byte of
each returned buffer; it is an I/O workload, not a full data-integrity test.

Application scans use the same reset and counter protocol:

    sh /path/to/upc_bench/run-cold.sh cold /bench /bench/data sd1 \
        /results/candidate-cp-1 cp
    sh /path/to/upc_bench/run-cold.sh cold /bench /bench/data sd1 \
        /results/candidate-tar-1 tar
    sh /path/to/upc_bench/run-cold.sh cold /bench /bench/data sd1 \
        /results/candidate-grep-1 grep

cp copies the stream to /dev/null. tar archives that stream to /dev/null.
grep recursively scans all sixteen text files for a marker absent from
the generated alphabet. Its expected no-match exit is handled explicitly;
other exits fail the workload. These are read/scan cases, not copy-to-disk
or archive-creation performance claims. grep also includes directory and
file-open work. Its expected bytes are the sum of the sixteen input sizes.

Warm controls
-------------

Replace cold with warm for a separately labeled control. It performs one
explicit warmup pass and does not unmount. The warmup is logged separately.
A dataset larger than available cache may still cause reads after that
pass: WARM_CONTROL describes the protocol, not a residency guarantee.
Choose a fitting dataset for warm regression checks and retain its actual
measured read-byte count. Continue using the existing warm fio concurrency
matrix for comparison of small cached reads at higher job counts.

Small-read ramp and pretrigger observation
----------------------------------------

    sh /path/to/upc_bench/run-cold.sh cold /bench /bench/data sd1 \
        /results/candidate-trace-1 trace 4096 256

This makes 256 sequential 4 KiB requests through the first MiB, using the
same open description. Each record includes request offset, returned
bytes, syscall latency and time since the scan started. A native disk
snapshot follows each request. A sequential demand miss starts a window
of one page or 16 KiB, whichever is larger. A fully accepted window can
double up to the page-aligned device limit. FFS bounds that limit by
MAXBSIZE and MAXPHYS and uses the filesystem block size when the device
has no minphys callback. The next extent can be submitted after the reader
consumes half the previous extent, rounded down to a whole page with a
one-page minimum.

The trace can expose stalls, reads issued beyond consumed bytes and
different behavior between kernels. Aggregate disk reads and latency do
not prove a particular accepted window or its exact trigger call. Device
I/O can complete between observations, metadata also contributes reads,
and the counter syscalls/output perturb the schedule. Treat trace as an
observation case, not the bulk throughput row or proof of asynchronous
overlap. Policy and refusal/reset invariants need the separate source
tests, or a suitable native trace of the actual submission path.

Pressure, scan resistance and refaults
-----------------------------------

    sh /path/to/upc_bench/run-cold.sh cold /bench /bench/data sd1 \
        /results/candidate-refault-1 refault 16777216 536870912 4 65536

Choose sizes for the actual machine; the example is not a safe universal
memory budget. The helper rejects pressure above 75 percent of physical
RAM and permits at most sixteen cycles. It can still encounter a process
limit or system shortage below that cap. Such failures remain failures;
they are not successful reclaim observations. Run in a controlled native
test environment. No memory is wired and no swap setting is changed.

The helper first reads a page-aligned hot prefix, then allocates and
touches the requested anonymous memory. While that memory remains mapped,
each cycle retouches it, streams the remaining file, then rereads the hot
prefix. Hot and streaming reads have separate open descriptions. Exact
stream and hot-refault byte counts/times and per-phase disk snapshots are
retained. The initial hot fill is intentionally warmup within a staged
experiment; it is not part of a claimed one-pass cold result.

Compare hot-refault reads/latency and total scan throughput with the same
sizes on both kernels. Increase the prepared dataset or the explicit
pressure budget when needed, within the machine's controlled limits. Zero
hot-refault device reads can mean the hot set survived, not that an
eviction/refault path ran. Conversely, device reads alone do not identify
the evicted pages or prove a ghost-history hit. Preserve vmstat-before and
vmstat-after plus the implementation's separate reclaim/ghost tests.
Do not present an unobserved refault or inactive pressure case as a pass.

What the recorded cold evidence establishes
------------------------------------------

The runner records the successful unmount/mount boundary, system/mount
identity, exact workload/status, expected input bytes, and four raw disk
snapshots: idle before, idle after, immediate workload completion and a
one-second trailing sample. It also records vmstat snapshots. Counter
identity includes disk attachment time so reattachment/reset is rejected.

CONSISTENT_WITH_KERNEL_COLD_PROTOCOL requires a successful non-refault
cold workload, no observed idle read bytes, and measured device read bytes
at least equal to the input bytes. A lower count or idle reads produce
INCONCLUSIVE and exit 2, while preserving the measurement. Malformed,
reordered, decreasing or reattached counters are invalid evidence.
The native awk parser rejects counters above its exact integer range.

This is aggregate corroboration, not a page-residency oracle. Unrelated
reads during the measured interval or metadata/read-ahead can mask some
cache hits. A one-second quiet sample does not rule out later activity.
Trailing reads are reported separately and do not extend the measured
syscall interval. Disk controller, device and VM-host caches may remain
warm across a guest unmount or boot. Results therefore concern the guest
kernel's filesystem cache, not cold physical media. Use a dedicated idle
device and repeated, alternating trials; preserve all raw logs.

Why other shortcuts are not used
-------------------------------

OpenBSD has no mincore(2) or posix_fadvise(2) system call.
MADV_DONTNEED in sys/uvm/uvm_mmap.c deactivates mapped pages without
discarding their data. MADV_WILLNEED is ignored there. msync with
MS_INVALIDATE reaches mapped object cleaning/freeing, but uvn_flush
explicitly permits concurrent repopulation and does not promise an empty
resident tree. It also does not establish that a legacy buffered-read
cache is empty. sync and device-cache synchronization flush dirty data;
they do not establish a cold filesystem cache. There is no Linux
drop_caches or O_DIRECT assumption in this protocol.

Source reference for these checks:
  sys/kern/syscalls.master; sys/sys/mman.h; sys/sys/fcntl.h
  sys/uvm/uvm_mmap.c:sys_madvise and sys_msync
  sys/uvm/uvm_vnode.c:uvn_flush
  sys/kern/kern_sysctl.c:HW_DISKSTATS and sysctl_diskinit
  sys/sys/disk.h:struct diskstats
  sys/ufs/ffs/ffs_vfsops.c:ffs_unmount_work and ffs_flushfiles

Official interface references:
  https://man.openbsd.org/madvise.2
  https://man.openbsd.org/msync.2
  https://man.openbsd.org/disk.9

Host testing scope
------------------

The portable helper operations and counter parser can be exercised on a
host for byte counts, bounds, shared/independent descriptor controls,
barrier completion and error handling. A modeled shell-control test can
check that a failed unmount stops the measurement and that no warmup is
inserted after a cold boundary. Those tests do not run native OpenBSD
cache management, SMP readahead, reclaim, disk counters or hardware.
On other systems the real scope/disk subcommands fail explicitly with
NOT_RUN. Never substitute host timing for native kernel qualification.
