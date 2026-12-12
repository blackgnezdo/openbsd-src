# UPC runtime test plan for the KASAN VM worker

Goal: maximize runtime review coverage of the UPC (UVM Page Cache) patch with
KASAN kernels on VMs. Delegate to cheaper subagents where practical (writing
test programs, reading logs).

Rules: do NOT disturb the existing checkout (branch fsck_ext2fs, uncommitted
changes). Work in a separate `git worktree` or clone in a new directory.

## 0. Inputs
- This branch: upc/UPC-complete.diff and upc/UPC-intro.txt. Read the intro first
  (sections "mechanics", "writeback errors", "lockless atomic reads", "writes",
  "testing").
- The diff applies with `patch -p0` to cvs `-D '2026-12-10 18:00:00 UTC'`: use
  the last openbsd-src master commit at or before that time as the base. Report
  any rejects.

## 1. Build
From the patched tree, amd64 GENERIC.MP-based KASAN kernels:
- (A) with `option UPC`
- (B) without it
- (C) stock KASAN kernel for the same base, if available
- If cheap: a WITNESS variant of A.
Build regress and top/vmstat/systat from the same tree. VMs with >=4 vCPUs; for
memory-pressure items also one VM with <1GB RAM (reserves are wired lazily
under 1GB).

## 2. Standard suites (on A; rerun failures on B)
regress/sys/uvm/upc (incl. indirect, isolation, observe),
regress/sys/kern/msync_file, regress/sys/kern/vnode_recycle, a short
regress/sys/kern/upc_bench, regress/sys/ffs on FFS and MFS (and
regress/sys/ffs/nfs if it can run), fsx extended matrix, and e2fstest (ext2fs is
outside UPC but uses the newly unlocked buffer cache; if e2fstest's method can
target ffs, run that too).

## 3. Targeted stress (small C programs that verify data, several CPUs at once)
a. Lockless warm reads (v_ioseq): writers alternate full-buffer patterns over
   unaligned multi-page ranges; readers assert each read is all-old or all-new.
   Same with truncate/extend racing reads (size and content must agree).
b. Redirty during writeback: MAP_SHARED stores with counters while
   fsync/msync/syncer run; after a final msync(MS_SYNC), umount/mount (cold
   cache) and compare against the last stores. Also write(2) racing the same
   pages.
c. fsync cutoff: continuous writers to one file; fsync must return in bounded
   time; data written before fsync started must survive a hard VM reset
   (cache=none disk), checked after fsck.
d. Truncate vs mmap: SIGBUS past EOF; shrink then re-extend must read zeros;
   stores past EOF through a mapping must not become file data when the file
   grows.
e. v_wb_err: induce writeback failures (e.g. ffs on vnd whose backing file sits
   on a nearly full mfs, or an erroring disk). fsync/msync must report the error
   once per open file description, shared across dup/fork, separate for
   independent opens; failed pages stay dirty and retry; umount/reboot with
   stuck dirty pages must not hang or panic.
f. Writes that grow files: concurrent O_APPEND writers, writes crossing
   frag/block boundaries and 64KB pieces, writes into holes, write() whose source
   is a mapping of the same file, and a source buffer partly unmapped (partial
   write; rest of block must be zero). Verify size and contents.
g. Memory pressure without swap: dirty-heavy writers plus an anonymous memory
   hog; watch for deadlock, OOM kills, lost data.
h. If feasible, nfs LOGICAL mode: nfs mount (loopback or second VM), run fsx and
   items a/b/d with vfs.nfs.upcenable=1 and then 0.

## 4. Attribution
Any failure on A: rerun on B (and C if B fails) to say whether it is UPC, the
rest of the patch, or preexisting.

## Reporting
For each finding: test, minimal repro, KASAN/panic text with ddb trace, A/B/C
result. Commit test programs and logs on a new branch `claude/upc-kasan-tests`
and push it. Report progress to Greg (he relays to the project): base commit
picked, kernels booted, each finding as found, and a final summary of what ran
and passed.
