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

# S3: third batch (wave V3, patches closest to being sent)

## Why and what

CBMC proved these patches but no VM run existed. Same kernels as S1/S2 (no
rebuild): S0 = stock `409832006bc`, S1 = `fc457eab940`. Same `S1CHK` line
format; expected BUG on S0 and OK on S1. Harness lessons from S2/S2b/S2c are
applied: no `: >` (touch/dd instead), cylinder-aligned partitions are not
needed here (no softraid), `sd1` is only used for the write-error host FS and
for 1.137, everything else lives on vnd files in `/var/tmp/s1` of the guest
root filesystem.

New files only (s1lib.sh, s2lib.sh and all S1/S2 files are unchanged):

- `tests/suites/s3lib.sh`: `plain_fs/plain_down`, `werr_setup2` (write-error
  setup with newfs options, used for UFS2), `nfsvnd_up/nfsvnd_down` (vnd over
  a file on a loopback NFS mount), `pfoff`, `physmem_mb`.
- `tests/suites/s3safe.sh`: 1.07, 1.211, 1.87 (no panic expected).
- `tests/suites/s3p1.24.sh`, `s3p1.143.sh`, `s3p1.144.sh`: vnd checks with a
  stalled NFS backing file. `s3p1.210.sh`: crafted UFS2 pointer.
  `s3p1.170.sh`, `s3p1.171.sh`: rename and link races (bounded, 60 s and 90 s).
  `s3p1.137.sh`, `s3p1.172.sh`: memory pressure (`--mem 256M --disk 256`
  and `--mem 128M`).
- `tests/progs/s3_pf.h` (shared), `s3_24.c s3_143.c s3_144.c s3_07.c s3_87.c
  s3_210.c s3_211.c s3_170.c s3_171.c s3_137.c s3_172.c`.
- `tests/batch-S3.sh`: steps `safe-S0 safe-S1 p1.24-S0 ... p1.172-S1` (18),
  writes `logs/summary-S3.txt` (status line, faults, every `S1CHK` line).

Run: `cp -R upc/min/vm/tests/. upc/tests/` then `tests/batch-S3.sh` (about 50
minutes; a single step can be given). See `PASTE-S3-to-upc-worker.txt`.

## Expected results

| suite | id | S0 | S1 | observable |
|---|---|---|---|---|
| s3safe | 1.07 | BUG | OK | ftruncate to 8M on a full FFS fails with ENOSPC on both; a mapping of the (0 byte) file read at 4M: no signal (stock told UVM the new size first) / signal |
| s3safe | 1.211 | BUG | OK | UFS2 on async mount, every write failing, one create that makes ffs_nodealloccg initialise the next inode block: ino NEXT in cg 0 succeeds / ENOSPC or an inode of another cg |
| s3safe | 1.87 | BUG | OK | ftruncate(0) of a 40 block file whose inode write fails: statfs free space grows by about 320 KB / unchanged |
| s3p1.24 | 1.24 | BUG | OK | VNDIOCCLR while a raw read sleeps in vndstrategy (NFS stalled): 0 / EBUSY, then 0 after the read ended |
| s3p1.143 | 1.143 | BUG | OK | VNDIOCGET sleeping in VOP_GETATTR (NFS stalled) while the vnd is cleared: empty file name / the configured name |
| s3p1.144 | 1.144 | BUG | OK | DIOCRLDINFO when reading the label fails (soft NFS timeout): 0 / error |
| s3p1.210 | 1.210 | BUG | OK | rm of a file whose db[0] is 2^32+k: no "bad block" line in dmesg / one |
| s3p1.170 | 1.170 | BUG if hit, else OK | OK | rename/create/unlink storm; stuck processes (leaked directory lock) / all finish |
| s3p1.171 | 1.171 | panic if hit (no line), else OK | OK | link storm with forced unmounts |
| s3p1.137 | 1.137 | panic if hit (no line), else OK | OK | pagedaemon vs truncate under pressure |
| s3p1.172 | 1.172 | BUG if hit, else OK | OK | no page read for 60 s on a mapped sparse file bigger than RAM |

1.170, 1.171, 1.137 and 1.172 are races: OK on S0 is "window not hit", not a
pass of the patch (the line says so). The deterministic ones are 1.07, 1.211,
1.87, 1.24, 1.143, 1.144 and 1.210; a SKIP or OK on S0 for one of those, or
BUG on S1, is a finding: send the S1CHK line and the log name.
S0 may panic or hang after printing its BUG line in the vnd and 1.210
suites (use-after-free after the check): upcrun reports FAIL, the S1CHK line
is the result.

## How the checks work, and where they differ from the reviews

- **1.07**: the review calls it unobservable (compare `v_uvm.u_size` and
  `i_size` in ddb). It is observable: `uvn_io()` refuses an offset at or past
  `u_size` (`VM_PAGER_BAD`), so after the failed extension a read fault 4M into
  the 0 byte file is a signal when UVM has the right size and a zero page when
  stock ffs_truncate() has already called `uvm_vnp_setsize(vp, length)`. The FS
  is an 8M FFS1 on a vnd, filled with dd; ENOSPC comes from the missing
  indirect and data blocks, root's reserve does not help (nothing is free).
  SKIP if ftruncate succeeds or the size changed.
- **1.87**: uses the `all` write-error mode (uappnd) of S1/S2, like 1.06.
  The synchronous inode update fails; stock frees the blocks (`ffs_blkfree`
  updates `fs_cstotal`) anyway, so `statfs` free space jumps up by the size of
  the file. Patched keeps the blocks (and sets FS_UNCLEAN). The file has 40 x
  8k blocks so that an indirect block exists. The verdict is the size of the
  change (>= 64 KB BUG, <= 8 KB OK, in between SKIP). Stock ftruncate also
  returns 0 here (1.06); the return value is only logged.
- **1.211**: UFS2 FFS on the write-error host, mounted `-o async`: ordinary
  inode updates are then delayed and cannot fail, so the only synchronous
  write on the allocation path is the one 1.211 adds (B_NOCACHE keeps it
  synchronous on async mounts). `ffs_nodealloccg()` initialises a new inode
  block when `ipref + INOPB > cg_initediblk`, i.e. already 31 inodes before
  the end of the initialised range; `s3_211 prep` reads cg 0 from the raw
  device, creates files up to the last inode that does not trigger it and
  prints the next inode number. Then every write fails (uappnd, probe) and one
  more file is created: stock succeeds with exactly that inode (the lost
  bawrite of the new block is silent), patched cannot get a group 0 inode
  (ENOSPC on a one group FS, an inode >= ipg otherwise).
- **1.24, 1.143, 1.144** need a transfer, GETATTR or label read that sleeps
  inside the vnd code. A vnd over a file on a local FS never sleeps long, so
  the backing file is on a loopback NFS mount (server FS on vnd0, client on
  `$N1`, `vnconfig vnd1 $N1/img`) and the program (`s3_pf.h`) blocks port 2049
  with pf (`block drop quick proto { udp tcp } to port 2049`, `pfctl -e`) for
  5 s (12 s for 1.144); the NFS client retransmits (`-t 3`, 0.3 s initial
  timeout, UDP) and the call completes when pf is turned off. The attribute
  cache of the file (5 s minimum) is allowed to expire (8 s sleep) so that
  GETATTR and reads need an RPC. A control step checks that the operation
  really sleeps (child not finished after 0.8 s) and is SKIP otherwise.
  - 1.24: child `pread`s 64k at 4M of `/dev/rvnd1c`; parent `VNDIOCCLR` from
    another descriptor on the same partition (not refused by the open masks).
    Stock 0 (vn_close/crfree under the transfer), patched EBUSY, then 0.
  - 1.143: child `VNDIOCGET` (VOP_GETATTR needs an RPC); parent clears the
    vnd (0 on both kernels). Stock copies `sc_file` after the sleep and
    `vndclear()` zeroed it: empty name. Patched: the name copied before.
  - 1.144: the review's race (CLR during the label read) is the same
    observable as 1.24 on S1 because the strategy routine itself holds
    `sc_active` since 1.24, so it cannot separate 1.144's own hunk. The
    check uses the other hunk: `DIOCRLDINFO` ignored the readdisklabel error.
    The NFS mount is soft (`-s -x 2`), so the stalled read fails with a
    timeout; a control `pread` must fail first (else SKIP). Stock returns 0,
    patched the error. If `readdisklabel()` returned 0 for a failed read (it
    spoofs a label) both would print BUG: read that as a finding about the
    review's claim, not about the kernels. The HAVELABEL recheck after
    `disk_lock` is not tested (needs the lock order of two sleepers).
- **1.210**: a UFS2 file's `di_db[0]` is moved by 2^32 on the unmounted
  image (`s3_210 patch`, inode located with `ino_to_fsba`/`ino_to_fsbo`).
  Removing the file runs `ffs_truncate()` -> `ffs_blkfree()`. Stock truncates
  the pointer to `u_int`, selects cg `(2^32+k)/fpg`, `ffs_cgread()` fails
  silently (block beyond the device); patched prints `bad block N, ino I`.
  The verdict is the number of such dmesg lines before and after.
- **1.170**: with `mount -o sync` every directory update sleeps on a disk
  write, which widens the window between the target update and the final
  `vfs_relookup()` of the source. Three processes per directory (rename a/b,
  create a, unlink a/b), four directories, 60 s. The failure on stock is a
  leaked locked directory vnode: processes stuck in vnode wait (not
  killable); after a 30 s grace they are counted and the BUG line printed.
  The mount is left in place when BUG.
- **1.171**: 4 processes link()/unlink() four files while the parent
  mounts and force-unmounts (MNT_FORCE) the FS every few milliseconds for 90
  s: a link() that holds the source vnode (namei done) but locks it after the
  forced reclaim dereferences the NULL inode. No line on S0 when it panics.
- **1.137**: 4 workers dirty and truncate a 24 MB shared mapping of a file on
  sd1a in a loop while a hog cycles through half of RAM, 120 s; the window is
  between `uvm_pageremove()` and `uvm_pagedequeue()` in `uvm_pageclean()`.
- **1.172**: 4 readers over one mapping of a 640 MB sparse file in a 128 MB
  guest; the program reports BUG when no page is read for 60 s. Only a total
  stall counts: the other pages the pagedaemon can reclaim keep the guest
  alive in most cases.

## Dropped

- **1.30**: the stale `access_type`/`wired` need a fault that restarts after
  the entry was unwired. The only visible effect is a wire count leak
  (`uvmexp.wired`), which 1.88's own mechanism (a wire reference per fault on
  a wired entry, S1b check) produces on S0 without any race, so an S0/S1
  difference cannot be attributed to 1.30. CBMC's other effect (EACCES for a
  read on an entry that became read-only) needs the same restart window.
  1.88 stays covered by `s1safe`.
- **1.96**: needs a sleep in `UFS_UPDATE()` (inode block read) racing the
  reclaim of the same vnode; the observable is a use after free with no
  deterministic difference (both orders flush the timestamps). A forced
  unmount storm like 1.171 would exercise `ffs_sync_vnode` only with
  `MNT_WAIT` after the reclaim, i.e. during the unmount itself.
- **1.206**: `ffs_checkrange()` is only reached from `ffs_fhtovp()` for NFS
  handles, and the bug needs the cg block `bread()` to fail (leaked busy
  buffer) or the buffer to be recycled between `brelse` and the read.
  A read error would need a second, stalled and soft NFS layer under the
  exported FS plus a hand-made file handle; not attempted.
- **1.82**: the freed `netcred` is read after `VFS_FHTOVP()` slept while
  mountd re-exports; seeing it needs a stalled `ffs_vget()` (inode read from a
  stalled NFS-backed vnd) on the same nfsd that serves the stall (pf blocks both),
  and a reused netcred slot to differ; no deterministic observable.
- **1.98, 1.99**: `vn_lock(LK_NOWAIT)` on a VXLOCK vnode is reached from
  `uvn_io()` (PGO_NOWAIT) in the pagedaemon, and 1.99 needs `vclean()` to
  run between `VOP_LOCK` and the rollback. No syscall gives LK_NOWAIT to a
  chosen vnode and `revoke(2)` only works on devices.
- **1.92**: quotactl(2) vs umount: the window is `vrele()` of the path vnode;
  a loop of both gives no signal on stock (no panic from a freed `mount`
  unless malloc junking catches it), and the review itself does not recommend
  a VM run.
- **1.179**: `swapdev_vp->v_numoutput` has no userland reader (nothing waits
  on it, no sysctl); reading it needs kvm with the running kernel's symbols,
  which the guest does not have (the 1.191 SKIP in S2b: pstat cannot
  resolve symbols of the booted kernel).
- Already tested, not repeated: 1.88 (s1safe), 1.142 (s1safe).

# S4: fourth batch (wave V4, patches on Chris's priority list)

## Why and what

CBMC proved these patches (ids from the list Chris sent to hackers@ on
2026-12-19) but no VM run existed. Same kernels as S1/S2/S3 (no rebuild):
S0 = stock `409832006bc`, S1 = `fc457eab940`. Same `S1CHK` line format.

The reviews say 1.95, 1.164 (and so 1.14) cannot be reached ("no way to
produce a short bread without error on qemu or vnd"). They can: `vndstrategy()`
calls `vn_rdwr()` and passes its residual count on in `b_resid`; `B_ERROR` is
set only when `vn_rdwr()` returns an error, and reading beyond the end of a
file is not one. So if the backing file of a vnd is **truncated after the vnd
was configured** (the vnd keeps its size), every read of a block that crosses
the new end of the file succeeds with `b_resid != 0` and a buffer whose tail
was never filled. Nothing may write to such an image (a write at the end would
extend the file again), so the filesystem is mounted read-only (`mount -r`)
after the cut. `progs/s4_ffs.h` has the shared code: read the superblock and
the partition offset from `/dev/rvnd0a`, cut the backing file.

New files only (the S1-S3 files are unchanged):

- `tests/suites/s4lib.sh`: `short_img` (empty FFS on vnd0 over `$IMGD/short.img`,
  not mounted).
- `tests/suites/s4safe.sh`: 1.95 (no panic expected).
- `tests/suites/s4p1.164.sh`, `s4p1.14.sh`: may panic S0 / S1 respectively.
- `tests/progs/s4_ffs.h` (shared), `s4_95.c s4_164.c s4_14.c`.
- `tests/batch-S4.sh`: steps `safe-S0 safe-S1 p1.164-S0 p1.164-S1 p1.14-S0
  p1.14-S1`, writes `logs/summary-S4.txt` (status line, faults, every `S1CHK`
  line).

Run: `cp -R upc/min/vm/tests/. upc/tests/` then `tests/batch-S4.sh` (about 6
minutes, six boots, no stress step; a single step can be given). See
`PASTE-S4-to-upc-worker.txt`.

## Expected results

| suite | id | S0 | S1 | observable |
|---|---|---|---|---|
| s4safe | 1.95 | BUG | OK | `pread` of 100 bytes at offset 1024 of a block whose first 512 bytes are valid: 100 bytes of stale buffer / 0 |
| s4p1.164 | 1.164 | BUG | OK | `fhstat()` with a made-up handle for an inode in the unread half of an inode block: ESTALE (panic possible) / EIO |
| s4p1.14 | 1.14 | SKIP | OK | `mount(2)` of an FFS whose root inode block reads short: succeeds / EIO, mount undone, a process with its cwd on the mount point keeps it |

1.95 and 1.164 are deterministic: OK on S0 or BUG/SKIP on S1 is a finding.
**1.14 is not a BUG/OK pair**: on stock `ffs_root()` has no way to fail with
the image used (the root inode is in the valid first half of the block and
stock `ffs_vget()` does not look at `b_resid`), so S0 mounts the filesystem
and the check prints SKIP "mount succeeded". Only S1 (which has 1.164) can make
`VFS_ROOT()` fail, and then the check exercises 1.14's new path (`mount_abort()`,
unpublished mount, `checkdirs()` only after success). Without a kernel that has
1.164 but not 1.14 the stock behaviour of 1.14 (mount published before
`VFS_ROOT`, `panic("mount: lost mount")` with a process on the covered
directory) cannot be shown. A panic on S1 in `s4p1.14` is a real finding.

## How the checks work, and where they differ from the reviews

- **1.95**: an 8 MB UFS1 filesystem (8192/1024) on vnd0 is mounted, a file of
  5 blocks is written (every 512-byte sector tagged `S495` + its number), the
  filesystem unmounted. `s4_95 cut` reads `/dev/rvnd0a`, finds the sector tagged
  3*16=48 (first sector of logical block 3), checks the block is whole and
  aligned, and truncates the backing file after its first 512 bytes. After
  `mount -r`, `ffs_read()` for a 100 byte `pread()` at 3*8192+1024 does
  `bread(lbn 3)`: `b_resid` is 7680, the valid prefix `size` is 512.
  Stock compares 512 only with `xfersize` (100): no clamp, `uiomove()` copies
  100 bytes from `b_data + 1024` (never read, stale) and the read returns 100.
  Patched: `size <= blkoffset` (512 <= 1024) breaks out, the read returns 0.
  The read is sized to avoid the cluster-read path (`uio_resid == xfersize`,
  `lbn - 1 != ci_lastr`, not the last block), so a plain `bread()` is used. The
  write half of 1.95 (EIO) needs a writable image and is not exercised.
- **1.164**: an empty UFS1 filesystem, backing file cut in the middle of inode
  block 1 of group 0 (the first 32 inodes of that block remain, the last 32 are
  lost; inode numbers 64..127 for 8192 byte blocks). Mounted read-only,
  `s4_164 test` first does `fhstat()` of the mount point's own handle (must
  work), then builds a handle by copying it and replacing `ufid_ino` with an
  inode of the lost half (number 104) and `ufid_gen` with a constant:
  `ffs_fhtovp()` -> `ffs_checkrange()` (UFS1: only a range check) -> `ffs_vget()`.
  Stock builds the inode from the stale half and `ufs_fhtovp()` then rejects
  it (mode 0 or generation mismatch): ESTALE (BUG). Patched: EIO (OK). If
  the stale bytes made stock `ffs_vget()` crash, the S0 panic is the BUG outcome.
- **1.14**: as above, cut in the middle of inode block 0 (the root inode, number
  2, is in the first half). A control step cuts in block 1 and mounts read-only
  first, to show a short read of the cylinder group summary is harmless. `s4_14`
  forks a child that does `chdir()` into the mount point (the covered vnode then
  has a second reference, which is the case where stock `checkdirs()` called
  `VFS_ROOT()` and panicked), mounts read-only, and checks: `mount(2)` returns
  EIO, `statfs()` of the directory does not name it as a mount point, the child's
  `stat(".")` still gives the covered directory's device and inode.

## Dropped

- **1.28**: needs a panic (or ddb) on a CPU that does not hold the kernel lock
  while buffers are busy in `vfs_syncwait()`, and the result is a corrupted
  ticket lock in a system that is already dead. `sysctl ddb.trigger` and
  `panic` from a syscall run with the kernel lock held, where the old and new
  tests agree. No controllable path, no userland-visible signal.
- **1.138**: the changed code is under `__HAVE_PMAP_POPULATE`, which amd64
  does not define (arm64, riscv64 only); the guest kernels do not compile it.
- **1.175**: the race needs a `PGO_NOWAIT` page-in while `uvn_terminate()` holds
  `UVM_VNODE_VNISLOCKED` on the same vnode; no syscall sets `PGO_NOWAIT` for a
  chosen object, and the unlocked `VOP_READ` is only noticed by
  `VOP_ASSERT_LOCKED` (`VFSLCKDEBUG`, not in GENERIC.MP).
- **1.180**: shutdown-time; the freed buffer needs a completion on another CPU
  or a cache shrink while `bawrite()` sleeps in `vfs_syncwait()`. A normal
  `reboot` gives the same output on S0 and S1 (the patched scan only rescans
  more often).
- **1.194**: race of `umount -f` with the `vput()` of the mount root in `getcwd`
  or in the `..` crossing. The root vnode's `VOP_INACTIVE` only sleeps if the
  inode block must be read, and the walker's reference is normally not the last
  one; on stock the result is a `vref()` of a vnode with `v_usecount` 0
  (DIAGNOSTIC panic) in a window of microseconds, not forceable. The NULL
  covered vnode case is not reachable for a normal mount.
- **1.201**: needs the write of the moved directory's `..` block to fail while
  the write of the new parent's entry (immediately before it) succeeds. The
  vnd error injectors of S1 are all-or-nothing (`uappnd` fails every write, a
  full host fails writes to holes only, and both blocks are ordinary existing
  blocks); a zeroed hole for the moved directory fails the `ufs_rename()`
  `..` sanity check before the code of 1.201 is reached.
- **1.202**: needs another thread of the same process to `chroot()` while this
  one is inside `unveil_find_cover()` and the old root vnode to be recycled;
  the visible effect is a wrong unveil result only after the vnode was reused.
- **1.225**: no caller passes a negative `len` (callers truncate a `size_t` only
  in `coredump_write()`, where it is bounded by `MAXPHYS`, `vnd`, `exec` and
  `acct`); there is no syscall path to `vn_rdwr()` with a chosen length.
  Defensive only, like the review says.

# S5: x.2, ffs_checkrange() off-by-one (dbe3cebee8a)

## Why and what

ffs_checkrange() (called by ffs_fhtovp before ffs_vget) let through inode
cg * fs_ipg + cg_initediblk, the first inode that lazy UFS2 initialization
has not written yet.  CBMC target ffs/x_2_checkrange_initedi proves the fix.
This batch shows the runtime half.

KASAN does not see this bug: the inode is built from ordinary bytes in a
valid buffer.  On a fresh disk the slot is zeros (mode 0), which ufs_fhtovp
rejects with ESTALE on both kernels, so the test plants content: on a fresh
UFS2 (vnd0 over a file, `newfs -O 2`), one regular file `secret` is written;
with the filesystem unmounted, progs/s5_x2 copies its dinode into the
uninitialized slot cg_initediblk of group 0 with generation 0x5a5a1234.  The
filesystem is mounted read-only and `fhopen()` gets a handle for that slot
(file handle built from getfh() of the mount point).  The NFS server reaches
ffs_fhtovp the same way with a client-supplied handle; fhopen() avoids NFS.

## Kernels

S0 and S1 as before (no rebuild).  New: S5 from 2de6f768c34 (tip of
claude/project-thread-5ho3vv: upstream c6fc8f6951c + series1 + x.2):

    git -C $R fetch https://github.com/blackgnezdo/openbsd-src claude/project-thread-5ho3vv
    git -C $R cat-file -e 2de6f768c34 && tests/buildk.sh S5 2de6f768c34 GENERIC.MP

## Expected results

- x2-S0: `S1CHK x.2 BUG ... opened by file handle and read another file's data`
- x2-S1: the same BUG (series1 alone does not fix it; control)
- x2-S5: `S1CHK x.2 OK inode N (first uninitialized) rejected: ESTALE`

A SKIP prints why (e.g. initediblk already equal to ipg).  The INFO lines show
the cg 0 numbers and what fhopen() and read() returned.  Between S1 and S5
nothing else touches ffs_checkrange() or ffs_fhtovp().
