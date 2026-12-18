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
