# S1: runtime checks of the series1 patches (wave V1)

## Why

`upc/min/review/<id>.md` marks a number of series1 patches `vm: yes`: the bug
they fix is visible from userland on an amd64 guest. This batch runs the
deterministic ones on two kernels and compares:

- S0 = GENERIC.MP from upstream `409832006bc` (no series1)
- S1 = GENERIC.MP from the tip of `claude/project-thread-5ho3vv`
  (`409832006bc` + series1)

Every check prints exactly one line

    S1CHK <id> OK <detail>      the fixed behaviour
    S1CHK <id> BUG <detail>     the behaviour the patch fixes
    S1CHK <id> SKIP <reason>    the check could not be set up

Expected: BUG on S0, OK on S1. SKIP on either kernel, or OK on S0, or BUG on
S1, is a finding about the check or the patch: report it with the log line.
A check that panics S0 has no line on S0: the panic is the BUG outcome.

The suites do not use sd1. Every filesystem lives on a vnd over a file in
`/var/tmp/s1` of the guest root filesystem. `upcrun.py` therefore reports
`(no sd1a: nothing to check)` for the host fsck. A stock kernel can leave a
mount behind (1.83, 1.208, see below); the host fsck still has nothing to
look at.

## Kernels

On the worker, with `R=$HOME/s/kasan-triage/.work/src` (the repo
`tests/buildk.sh` builds from):

    git -C $R fetch https://github.com/blackgnezdo/openbsd-src claude/project-thread-5ho3vv
    S1=$(git -C $R rev-parse FETCH_HEAD)
    git -C $R cat-file -e 409832006bc || git -C $R fetch https://github.com/blackgnezdo/openbsd-src 409832006bc
    tests/buildk.sh S0 409832006bc GENERIC.MP
    tests/buildk.sh S1 $S1 GENERIC.MP

(Run `tests/buildk.sh` from the upc/ checkout, like the other kernels. S0 and
S1 land in `~/upck/kern/S0` and `~/upck/kern/S1`; `COMMIT` in each shows what
was built.) Upstream has no KASAN config, so both are plain GENERIC.MP. Both
need `dt`, the NFS server and client and 4 vnd units, which GENERIC.MP has.

## Files

- `tests/progs/s1_*.c`, `s1_common.h`: the check programs (compiled in the
  guest by `buildprogs`, together with the existing progs).
- `tests/suites/s1lib.sh`: helpers sourced by every suite (`chk`, the
  write-error setup, the NFS setup).
- `tests/suites/s1safe.sh`, `s1nfs.sh`, `s1p1.100.sh`, `s1p1.97.sh`,
  `s1p1.84.sh`: the suites.
- `tests/batch-S1.sh`: the batch, writes `logs/summary-S1.txt`.

## Steps

    cp -R upc/min/vm/tests/. upc/tests/        # new files only
    tests/batch-S1.sh                           # all steps, about 1 h

Steps: `safe-S0 safe-S1 nfs-S0 nfs-S1 p1.100-S0 p1.100-S1 p1.97-S0 p1.97-S1
p1.84-S0 p1.84-S1`, each is one `upcrun.py` run (`--disk 64`; the disk is not
used). A single step can be given: `tests/batch-S1.sh safe-S0 safe-S1`.
`logs/summary-S1.txt` gets, per step, the upcrun status line, any panic/ddb
lines and every `S1CHK` line in console order. Push the `S1-*` logs and the
summary.

A run of an S0 step can end `FAIL` in upcrun (panic, hang, a check that left
the suite without `END`); read the S1CHK lines and the fault, not the status.

## Expected results

| suite | id | S0 | S1 | what is observed |
|---|---|---|---|---|
| s1safe | 1.32 | BUG | OK | `sysctl vm.anonmin/vtextmin/vnodemin=2147483640` accepted and read back / EINVAL. Values are restored afterwards. |
| s1safe | 1.31 | BUG | OK | two children with RLIMIT_DATA: (a) mprotect of a 96M private file mapping under a 64M limit: ENOMEM / success; (b) after 32M anon rw, mprotect(PROT_NONE) of a 16M private rw file mapping, a 24M anon mmap under a 52M limit: succeeds (charge released twice) / ENOMEM. |
| s1safe | 1.139 | BUG | OK | msync(MS_SYNC\|MS_INVALIDATE) of an mlock()ed shared file page: 0 / EBUSY; the unwired page gives 0 on both. |
| s1safe | 1.88 | BUG | OK | uvmexp.wired after mlock, mprotect RO then RW, write all, munlock: stays +128 pages / back to the start. See the note below. |
| s1safe | 1.173 | BUG | OK | RLIMIT_FSIZE of one page, msync of 4 dirty shared pages: 0 (pages marked clean, data lost after MS_INVALIDATE) / error. |
| s1safe | 1.141 | BUG | OK | vnconfig of a file inside a vnd filesystem and of `/dev/vnd0c`: accepted / EINVAL; a plain file still works (control). |
| s1safe | 1.142 | BUG | OK | encrypted vnd, backing file cut to 512k, 512k raw read at 256k into a 0xaa buffer: bytes past the returned count scrambled / untouched. |
| s1safe | 1.150 | BUG | OK | `sysctl(CTL_VFS, nfs, NFS_NFSSTATS)` into a buffer twice as big: oldlen = buffer size / sizeof(struct nfsstats). |
| s1safe | 1.94 | BUG | OK | DTIOCGPLIST: `vfs:bufcache_take` and `bufcache_rel` have 3 / 2 arguments. |
| s1safe | 1.05 | BUG | OK | O_SYNC write of one new block, write error underneath: returns 8192 / -1. |
| s1safe | 1.212 | BUG | OK | O_SYNC write at 8192 to a file with a 100 byte fragment that has to move: succeeds / fails with the size still 8192 (the extension write failed, not the data block). |
| s1safe | 1.11 | BUG | OK | `mount /dev/vnd0a` rw with the superblock write failing: succeeds / fails. |
| s1safe | 1.12 | BUG | OK | `mount -u -o rw` of a read-only mount, superblock write failing: succeeds and the mount is rw / fails and stays ro. |
| s1safe | 1.176 | BUG | OK | reload after the device was rewritten (a name renamed): the negative entry for the new name and the positive entry for the old name survive / are purged. |
| s1safe | 1.207 | BUG | OK | `mount -u -o ro` with dirty data that cannot be written: succeeds / fails, mount stays rw. |
| s1safe | 1.214 | BUG | OK | (a) `mount -u -o noatime` of a read-only mount rewrites the superblock (backing file mtime moves) / does not; (b) `mount -u -o ro` with the clean-marker write failing returns 0 / an error; (c) a failed `umount` leaves the mount rw / ro. One line, `(a) .. (b) .. (c) ..`; BUG if any part shows the stock behaviour. |
| s1safe | 1.208 | BUG | OK | reload of a read-only mount with a filesystem of another block size written over the device: accepted / EINVAL. |
| s1nfs | 1.25 | BUG | OK | NFSv3 loopback, as uid 65534: chmod 01644 of a regular file, unlink and rename in a sticky dir: EIO / EINVAL, EACCES, EACCES. |
| s1nfs | 1.83 | BUG | OK | NFSv3 CREATE GUARDED of an existing name sent by hand (answer NFS3ERR_EXIST on both); afterwards the exported filesystem cannot be unmounted (EBUSY) / can. |
| s1p1.100 | 1.100 | panic or hang | OK | `madvise(base+pagesize, 0, MADV_FREE)` at the end of an anonymous entry followed by a hole. S0: amap_lookup KASSERT in uvm_map_clean, or a kernel loop (upcrun HANG). S1: returns 0. |
| s1p1.97 | 1.97 | panic | OK | EVFILT_READ knote on an ffs file, `umount -f`, kevent re-add: S0 NULL pointer fault in `filt_ufsread`; S1 returns. |
| s1p1.84 | 1.84 | panic or silent | OK | NFSv2 `mkfifo` while the server is out of inodes: S0 frees the pathname twice (namei pool item check, or a vnode reference panic in `nfsrv_create`); S1: ENOSPC and the server carries on. |

## How the checks work and where they differ from the review

- The write-error group (1.05, 1.212, 1.11, 1.12, 1.207, 1.214) uses a vnd
  over a sparse file on a small FFS, as asked: the "host" FFS is 24M on vnd3,
  the sparse file on it is vnd0, the filesystem under test is the first 12M
  of vnd0. `werr_probe` writes raw 8k blocks to `/dev/rvnd0c` and demands the
  expected failures before a result is used (else SKIP).
  - `holes` mode (1.05, 1.212): the host filesystem is filled to the last
    fragment. Writes to blocks of the backing file that were never written
    fail (ENOSPC); blocks that exist still take writes. The probe checks a
    never-written block (fails) and a pre-written scratch block (works). This
    selectivity matters: the lower filesystem is FFS1, so newfs has written
    all its inode blocks, and the inode update at the end of an O_SYNC write
    succeeds. Without that, stock `ffs_write` would also return an error from
    `UFS_UPDATE` and 1.05 could not be told apart.
  - `all` mode (1.11, 1.12, 1.207, 1.214): the review notes say writes to
    blocks that already exist in the backing file succeed on a full host, so a
    fill cannot make the superblock write fail. These checks set `uappnd` on
    the backing file instead: `ffs_write` returns EPERM for every write that is
    not at the end of the file, existing blocks included. The probe checks
    that a scratch block write fails. It is switched on after the mount that
    must succeed and off again before the teardown.
- 1.212 cannot be isolated from 1.05 by the return value alone (on S1 the data
  write fails as well). The check uses the file size: `ffs1_balloc` sets the
  size to 8192 before the extension write, so size 8192 after a failed write
  means the extension write failed and was reported; 8292 means only the data
  block failed. The files are created six at a time so that their fragments
  share a block and cannot be extended in place.
- 1.88: the review's scenario (mlock, fork, parent writes) cannot leak:
  `uvm_mapent_forkcopy` calls `amap_cow_now` for a wired parent entry, so the
  parent never takes a COW fault. The check instead makes read-only PTEs inside
  a wired entry (mprotect RO then RW) and writes each page: stock takes a wire
  reference per fault, `munlock` drops one, `uvmexp.wired` stays up. The
  reading is taken before munmap, because freeing a page resets its wire count.
  The private-file and shared-mapping variants of the review are not done.
- 1.94 uses DTIOCGPLIST (the probe table btrace reads) instead of btrace:
  btrace prints `0` for an argument number past the end, so it cannot tell
  "no such argument" from a zero.
- 1.141 and 1.142 call VNDIOCSET directly (`s1_common.h`): `vnconfig -K` and
  `-k` ask for a passphrase on a tty. 1.141 also configures `/dev/vnd0c`
  (VBLK) and a plain file (control; a failure of the control counts as BUG).
- 1.83: the OpenBSD client looks a name up before it sends CREATE and
  `cache_lookup` refuses negative entries for the last component of a CREATE,
  so no client operation sends a CREATE for an existing file. `s1_nfs83.c`
  sends the NFSv3 CREATE GUARDED over TCP to nfsd by hand (directory file
  handle from `getfh(2)`, AUTH_UNIX uid 0). The verdict is the unmount: a
  control unmount of the exported filesystem first shows nothing else holds it.
  On S0 the leaked vnode stays locked: the suite ends with the filesystem still
  mounted and does not use `umount -f`, which would wait for the lock.
- 1.25 uses the real client (`mount_nfs -3 -T`), as uid 65534 after
  `setuid`. If the client rejects the sticky-dir operation itself the errors
  are neither EIO nor the mapped ones and the line is SKIP.
- 1.84 needs the server to run out of inodes: a 4M FFS1 with `-i 1048576` has
  about 60 free inodes, the suite creates files until it fails. A control
  `mkfifo` is made first. The S0 failure may be silent when the pool has no
  item checks: then S0 prints OK and the check does not separate the kernels;
  say so.
- 1.208 is last in s1safe. S0 accepts the new geometry (the second
  filesystem has the larger block size so that its summary area is not bigger
  than the first one's and the stock reload does not overrun `fs_csp`). The
  suite then leaves that mount alone: no umount of a mismatched filesystem.
- 1.207 and 1.214 are the checks most likely to upset a stock kernel (dirty
  buffers dropped on a read-only mount, `fs_fmod` state); they are in s1safe
  because the review says no panic is expected, but they come late so that a
  panic hides little.
- 1.100: a stock kernel may spin in `uvm_map_clean` with the map locked
  instead of panicking; upcrun then reports `UPCRUN HANG` after 900 s and
  breaks into ddb. That also counts as the BUG outcome.

## Dropped

Nothing was dropped. 1.88 and 1.94 differ from the review's recipe for the
reasons above; 1.83 needs a hand-made RPC.

---

# S2: runtime checks, second batch (wave V2)

## Why and what

The 22 ids with a `vm: yes` idea that S1/S1b did not cover: 1.06 1.10 1.78
1.80 1.81 1.86 1.93 1.110 1.111 1.125 1.126 1.147 1.148 1.149 1.174 1.183 1.186
1.188 1.191 1.203 1.209 1.230. Same harness, same two kernels as S1b (S0 =
stock `409832006bc`, S1 = `fc457eab940`, which has 1.147 with its fixup
`4ade3af6541`); no rebuild, `sys/` has not changed since. Same line format
`S1CHK <id> OK|BUG|SKIP detail`; BUG = stock behaviour, OK = fixed. Files are
all new (`s1lib.sh` is unchanged): `tests/suites/s2lib.sh s2safe.sh s2nfs.sh
s2p1.10.sh s2p1.125.sh s2p1.126.sh s2p1.188.sh s2p1.230.sh s2p1.80.sh s2p1.81.sh
s2user.sh`, `tests/progs/s2_*.c s2_rpc.h s2_178.c.txt`, `tests/batch-S2.sh`.
`s2_178.c.txt` is deliberately not `*.c`: it needs `-lfuse` and `buildprogs`
would fail on it; `s2user.sh` compiles it.

Run (about 50 minutes, 55 at worst; S0 steps that panic are shorter):

    cp -R upc/min/vm/tests/. upc/tests/
    tests/batch-S2.sh                # logs/summary-S2.txt
    tests/batch-S2.sh safe-S0 safe-S1       # or single steps

Steps: `safe-S0 safe-S1 nfs-S0 nfs-S1 p1.10-S0 p1.10-S1 p1.125-S0 p1.125-S1
p1.126-S0 p1.126-S1 p1.230-S0 p1.230-S1 p1.188-S0 p1.188-S1 p1.80-S0 p1.80-S1
p1.81-S0 p1.81-S1 user-S0`. `p1.80` and `p1.81` run with `--mem 256M --disk
700`; `p1.10` and `p1.125` relabel sd1 with RAID partitions and run with
`--no-fsck`. The race steps run for `S2LOOP` seconds (p1.10, p1.125: 150,
p1.126: 120) or `S2SECS` (p1.230: 90); override with `--env S2LOOP=60` in
`batch-S2.sh` (edit the `r` line) if the total is too long. A step on S0 may
end FAIL (panic/hang): read the S1CHK lines and the fault.

## Expected results

| suite | id | S0 | S1 | what is observed |
|---|---|---|---|---|
| s2safe | 1.174 | BUG | OK | two dirty shared pages, RLIMIT_FSIZE 0 so every pageout write gets EFBIG, then limit restored and `msync(MS_SYNC\|MS_INVALIDATE)`: pages were marked clean (data zero on disk) / stay dirty (data written). |
| s2safe | 1.93 | BUG | OK | (a) execve of an ELF open for writing: ETXTBSY on both (control); (b) execve of a `#!` script open for writing: runs / ETXTBSY; (c) file mapped read-only by the parent, a child execve()s it with 600 KB of arguments (E2BIG after the image was prepared), then open(O_WRONLY): ETXTBSY (VTEXT left set) / allowed. |
| s2safe | 1.186 | BUG | OK | quota.user cut in the middle of uid 100's record (ihardlimit 100 in the first half), quotaon, create a file as uid 100: succeeds (half record used) / EIO. |
| s2safe | 1.06 | BUG | OK | write-error FFS (uappnd on the backing file, as 1.11/1.207), `ftruncate(fd, 0)` of a 20K file: returns 0 / returns the write error. |
| s2safe | 1.183 | BUG | OK | same setup, `fchmod 0600` + `fsync` (fails on both), writes allowed again, sync, remount: mode 0644 (change lost) / 0600 (retried: IN_MODIFIED restored). |
| s2nfs | 1.147 | OK | OK | 3000 GETATTR calls with distinct xids from an unprivileged UDP port (dropped by nfsd), then a GETATTR from a reserved port: answered on both. A BUG would mean the fixup is missing (S1 without `4ade3af6541` fills the cache with in-progress entries and nfsd goes silent). Does NOT separate S0 from S1. |
| s2nfs | 1.148 | BUG | OK | one TCP write: NULL xid1, NULL xid2, empty last-fragment record, NULL xid3; stock answers only xid 3, patched all three (10 connections). |
| s2nfs | 1.149 | BUG | OK | 3000 TCP connections that send a 100 byte non-final fragment and close: `netstat -m` mbufs in use grows by about 3000 / stays flat. |
| s2nfs | 1.86 | BUG | OK | 100 NFSv3 RENAMEs with a valid source and a 16 byte target handle: pool `namei` in use grows by about 100 / stays flat. |
| s2nfs | 1.203 | BUG | OK | fake NFSv2 server (in the test program) answering MSG_DENIED to 1500 LOOKUPs of a real mounted client: mbufs in use grow by about 1500 / stay flat. |
| s2p1.10 | 1.10 | panic or hang, else OK | OK | softraid RAID1 on sd1a+sd1d, four dd writers on the raw volume, `bioctl -d` after 0.1-0.7 s, repeated. Stock: scsi_link_shutdown() DIAGNOSTIC panic or `bioctl -d` stuck in `pendxs`. S0 may survive (race). |
| s2p1.125 | 1.125 | panic, else OK | OK | degraded RAID1, BIOCSETSTATE(rebuild onto sd1e) and BIOCDELETERAID back to back from one process (`s2_125`). Stock: rebuild start/thread on the freed discipline. S0 may survive (race). |
| s2p1.126 | 1.126 | hang, else OK | OK | RAID1 of vnd0 (backing file on an FFS, marked uappnd while the writers run) and vnd1, four dd writers on the same range, then `bioctl -d`: stock may hang in vwaitforoutput (chunk v_numoutput stuck), reported as BUG after 30 s. S0 may survive (race, and the requeue path is not verified to be reachable). |
| s2p1.230 | 1.230 | BUG, else OK | OK | two process pairs doing `mv a/x b/y/x` / `mv b/y a/x/y` loops for 90 s, umount, `fsck_ffs -fn`: stock may leave an unreferenced loop. S0 may survive (race). |
| s2p1.188 | 1.188 | panic or pool corruption, else OK | OK | 300 failed NFSv2 mounts against a fake server that denies GETATTR, then ~2 x maxvnodes files read to recycle vnodes and 5 s of timers. Stock: use after free. S0 may survive. |
| s2p1.80 | 1.80 | BUG or SKIP | OK | swap file on FFS on sd1a, 256 MB guest, hog of 1.3 x RAM. Stock layout has the pool `swp vnd` (BUG if more than 8 items were ever in use, SKIP if the pressure did not build the queue); patched has no such pool and a `swfile` kthread (OK). Also BUG if the hog or `swapctl -d` stalls. |
| s2p1.81 | 1.81 | BUG (SKIP if the loopback NFS swap stalls) | OK | swap file on a loopback NFS mount, same hog; `vfs.generic.bcachestat` pendingreads/pendingwrites after quiesce: +8 or more / +0..1. |
| s2user | 1.78 | BUG | BUG | userland (see below) |
| s2user | 1.191 | BUG | not run | userland (see below) |

## How the checks work, and where they differ from the reviews

- **1.06, 1.183** use the `all` mode of the write-error setup (uappnd on the
  backing file, host FFS on sd1a), like 1.11/1.207. 1.06 relies on stock
  `ffs_truncate()` overwriting `allerror` with `vinvalbuf()`'s 0 (shrink to
  0, no V_SAVE); the review's "never-written block" variant is not needed.
  1.183 cannot look at `fs_fmod`/`IN_MODIFIED` directly: `fsync` forces the
  synchronous update (it fails on both kernels, the control), the program
  exits (ufs_inactive does `UFS_UPDATE(ip, 0)` only if `IN_MODIFIED` is
  set), then the mode is compared after sync and remount. An fsync of a file
  that stays open would write the in-core inode on stock too (waitfor != 0
  ignores the flag), which is why the file is closed first.
- **1.174** uses EFBIG from RLIMIT_FSIZE 0 so that `uvn_io` fails for a real
  reason, not the short write of 1.173 (that S1b check cannot tell 1.173 and
  1.174 apart, both are in S1). The review's ENOSPC idea needs a sparse
  mmap on a full FS and gives only async errors.
- **1.93**: the race itself (a writer opening the file while exec sleeps in
  the header/interpreter reads) has no observable that is different on S0:
  both exec a coherent image or the writer fails. It is not tested. The
  deterministic differences the patch also makes are: scripts now get the
  open-for-writing check (b), and a failed exec no longer marks the vnode
  VTEXT (c; the review's "failed exec leaves VTEXT on unrelated mmap-only
  vnodes"). `/bin/echo` copies and a two-line script on the guest's root
  filesystem are used; if /var/tmp is noexec the control (a) fails and the
  line is SKIP.
- **1.186**: the review's read-error double LIST_REMOVE and the concurrent
  dqget cannot be provoked (no read errors, no way to hold a dquot read);
  only the short record is checked. The quota file is switched on with
  quotactl(2) (no fstab entry needed).
- **1.147**: the original bug (an in-progress entry recycled) needs more than
  2048 requests while one request is still running in nfsd (a request that
  blocks for the length of 2048 others). No way was found to stall one nfsd
  request from userland, so it is not tested. What is tested is the fixup:
  the review's own DoS, which S1 must not have. S0 and S1 are both expected
  OK; BUG on S1 means `4ade3af6541` is not in the kernel.
- **1.148, 1.149, 1.86**: hand-made RPC from a loopback TCP socket to nfsd
  (`s2_rpc.h`, reserved port via bindresvport for 1.86 whose procedure is
  not exempt from the port check; 1.148/1.149 use NULL calls or no call at
  all). The verdicts are kernel counters (mbufs in use, pool `namei` in use),
  not unmount: the first two leak mbufs only, and counting works with the
  exported filesystem left mounted. The thresholds leave a wide gap
  (stock grows by about N, patched by a handful).
- **1.203**: a real nfsd never answers MSG_DENIED to a client it accepted (an
  unprivileged source port is dropped silently, and AUTH_TOOWEAK is only
  sent to TCP port 20), so the review's loopback recipe cannot reach the
  client leak. `s2_203` starts a fake NFSv2 server on a UDP port (child
  process of the program), mounts it with mount(2) (`MOUNT_NFS`, soft) and
  stats names that do not exist; every LOOKUP is answered MSG_DENIED.
- **1.188** uses the same fake server with every call denied, so
  `mountnfs()` fails after `nfs_nget()` (the review used an invalid file
  handle against a real server; the result is the same code path and needs
  no handle). A panic is the expected S0 outcome but not guaranteed within
  300 mounts.
- **1.10, 1.125, 1.126** are races. 1.10 and 1.125 use partitions of sd1 as
  softraid chunks (`raid_label`, `raid_zero`, `raid_create` in `s2lib.sh`;
  the first MB of each chunk is cleared before each volume). 1.125 uses
  ioctls (`s2_125.c`, structures from dev/biovar.h) because two bioctl(8)
  runs are far slower than the thread start. 1.126 needs a failing chunk:
  the chunk's backing file on the sd1a FFS is made uappnd after the volume
  exists (every write fails once, the chunk goes offline: one failure per
  volume, so the loop creates many volumes). Whether that makes writes
  collide and requeue (`sr_raid_recreate_wu`) was not verified: a clean S0
  run is not proof of anything. All three report OK with "race may not have
  been hit" when nothing happened; that is **not** a pass of the patch.
- **1.230** needs a window inside `ufs_checkpath`'s sleeps; cached
  ancestors do not sleep, so S0 may well survive 90 s. fsck is the only
  detector (a loop is unreachable from the root).
- **1.80**: the stall the patch removes needs extreme pressure; what a 256 MB
  guest can show is the unbounded queue (pool `swp vnd`, sampled every 0.3 s
  with `vmstat -m`) and the new layout. If the hog does not reach 8 queued
  transfers on S0 the line is SKIP.
- **1.81**: `vfs.generic.bcachestat` is not printable by sysctl(8) in this
  tree (`s2_bcs.c` reads it). Swap over NFS to the guest's own nfsd can
  deadlock under pressure on either kernel; that is SKIP ("stalled"), and an
  upcrun HANG is not a result for this id.

## Dropped, and userland-only

- **1.209**: dropped. The patch changes the state of `fs_fmod` after a failed
  summary/superblock write. Userland can fail `ffs_sbwrite()` only through
  `umount`/`mount -u`, and in S1 those paths clear `fs_fmod` themselves
  (1.214: failed umount makes the mount read-only), while `ffs_sync()` only
  needs the patch with `stall != 0` (reboot/suspend) or when the superblock
  write fails after the summary write succeeded, which needs a failure
  selective to the superblock block (uappnd and a full host fail every
  block). No observable differs on S0 and S1; the review itself says "prefer
  cbmc".
- **1.110, 1.111**: dropped. Both need SBIOCPROBE/SBIOCDETACH on a scsibus, but
  in this tree `bioioctl()` (sys/dev/bio.c) has no case for them, so
  `ioctl(/dev/bio, SBIOCPROBE)` returns ENOTTY, and `scsibusbioctl()` is only
  reached for the BIOC* commands listed there (none of which it handles).
  The scsibus has no other ioctl node, `atascsi_probe()` is only called with
  LUN > 0 for port-multiplier ports, and `atascsi_free()` needs a device
  unplug (qemu's ahci offers none to the guest). The `vm: yes` of both
  reviews is wrong for this tree.
- **1.78, 1.191** are userland patches (`lib/libfuse`, `usr.sbin/pstat`): the
  two kernels cannot change their result, which only shows whether the guest
  image's own libfuse/pstat has the fix (BUG expected). Kept in `s2user` as
  guards and run once, on S0: pstat reads `struct vnode` through kvm and
  series1 1.93 adds a field in the middle of it (the base `pstat` would
  print garbage on S1). To test the patches themselves, install userland built
  from the branch in the guest image and rerun `user-S0`.

# S2b: harness fixes after the S2 run

S2 results (worker, `d87218b76`): everything separated as expected except the
items below, which were harness problems. Same kernels (S0 `409832006bc`, S1
`fc457eab940`), no rebuild. Files (all under `upc/min/vm/tests/`): changed
`suites/s2lib.sh s2p1.10.sh s2p1.125.sh s2p1.80.sh s2p1.81.sh s2user.sh`,
`progs/s2_149.c`; new `suites/s2p1.149.sh`, `batch-S2b.sh`. Steps: `p1.10-S0
p1.10-S1 p1.125-S0 p1.125-S1 p1.149-S0 p1.149-S1 p1.80-S0 p1.80-S1 p1.81-S0
p1.81-S1 user-S0`, about 35 minutes, `logs/summary-S2b.txt`, logs `S2b-*`.
Paste text: `PASTE-S2b-to-upc-worker.txt`.

| id | what was wrong | fix | expected S0 / S1 |
|---|---|---|---|
| 1.10, 1.125 | `raid_label` used the default offset: partition a started at sector 0 on the fresh disk, so it contains the disklabel, and `raid_zero` (dd of the first MB of rsd1a) wiped it: `bioctl: could not open /dev/sd1a`. | partitions a, d, e start at sectors 2048, 26624, 51200 (12M each); `raid_zero` zeroes only those and `raid_label_ok` (awk over `disklabel sd1`: three RAID partitions, offset >= 64) is checked before and after, SKIP "disklabel gone" if not. | race: panic/hang or "race may not have been hit" / OK |
| 1.80 | `vmstat -m` lists a pool only after its first use: `swp vnd` was "absent" before the hog on S0 and the layout was decided from that (max in use was 75). | the layout is decided from the sampler: items > 8 BUG, 1..8 SKIP, never listed plus a `swfile` kthread OK. | BUG / OK |
| 1.78 | `fuse.h` is in `/usr/include/fuse`. | `cc -I/usr/include/fuse`. | userland: BUG if the image's libfuse is unpatched |
| 1.191 | parse found no lines (the pstat output was never logged, so the exact reason is unknown). The new parse is awk on fields: `ADDR TYP VFLAG USE HOLD FILEID IFLAG SIZE`, 8 fields with `-`/letters, 7 when IFLAG is empty, syncer vnodes (FILEID `-`) ignored. The log now carries the head of `pstat -v` and the first vnode lines, and the SKIP text says whether inode lines were seen. | | userland: BUG on an unpatched image |
| 1.81 | S0 hung 1200 s: hog in `flt_noram`, the shell and nfsd in `anonget`, nfsio in `netlock`: the guest deadlocked on its own NFS swap, so nothing in the guest can bound it afterwards. The counters had already gone wrong (`show bcstats`: pendingwrites -45292). | early verdict: a watcher polls the counters every second while the hog runs (`INFO bcs` lines straight to /dev/console every 10 s) and as soon as pendingreads or pendingwrites is 8 or more away from the start value (either sign) with at least 1 MB of swap used it prints the BUG line to the console, kills the hog and `swapctl -d`; hog 1.15 x RAM, `timed 150`; upcrun limit 600 s. The end-of-run test also counts a negative delta as BUG. | BUG / OK |
| 1.149 | S1 showed mbufs in use +2799 for 3000 connections (S0 +5829): probably sockets nfsd had not zapped yet (it zaps a closed connection only when it runs), or a second leak. | own suite `s2p1.149.sh`: counts taken after `mbufstable` (three equal readings 2 s apart, at most 90 s); control loop `s2_149 N full` (complete NULL call, last-fragment bit set) before and after the fragment loop; verdict on excess = delta(fragments) - mean(delta(control)): >= N/2 BUG, <= N/10 OK, else SKIP. | BUG / OK (if S1 is BUG with a clean control, the patch leaves a second leak: look at the INFO line with the stable counts) |
| 1.230 | race not hit on S0 in 90 s. The review (`1.230.md`) only suggests two shell loops of `mv` for minutes; nothing that widens the window. Left unchanged (S2LOOP/S2SECS can be raised with `--env`). | none | OK means "not hit" |

## 1.126 dropped

Both kernels panic `biodone already` in `vndstrategy` <- `sr_raid_startwu` <-
`sr_wu_done_callback` (S2-p1.126-S0/S1 logs, same trace). A softraid volume
whose chunks are vnd devices hits a stock bug of that stacking that has
nothing to do with the series1 patch, and the check never reaches the code
1.126 changes. It is not in S2b; 1.126 stays unverified at run time (the
review's own recipe needs a chunk that fails writes, which on this setup is
only possible through vnd).
