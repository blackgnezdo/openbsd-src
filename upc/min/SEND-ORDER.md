# Send order for unsent series1 patches (updated 2026-12-31)

Upstream base is now openbsd/src ca3d9a40de5 (2026-12-31). No series1 patch was committed upstream since 2026-12-26. Upstream bbba7427fe3 (gnezdo) removed the FFS/FFS2 options: 1.87 and 1.211 need the re-cuts in series1-recut/, 1.176 too (context only).
Committed upstream 2026-12-25 by chris: 1.06 (7f7356663ab) 1.12 (f371565bece) 1.207 (ca568be5fd9), man page hunks dropped.
Committed upstream: 1.05 (f7d17cbd232) 1.11 (73c20af359f) 1.25 (d9ee76feac0) 1.97 (75551bcbb1d), all by chris 2026-12-20; earlier 1.13 1.79 x.1.
Superseded upstream by a different fix: 1.78 (armani 0520e23ef98), 1.150 (mvs a7261d6a84e, sysctl made read-only).
Sent, not committed: 1.139 (2026-12-26, Greg's form; kettenis asked to mention MS_INVALIDATE and drop the parentheses, done in series1-fixed/1.139); 1.121 (adjusted version, 2026-12-19); 1.206 with the x.2 fix folded in (2026-12-23 19:11Z; the mailed ffs_checkrange matches this branch, so x.2 needs no separate mail).
Re-cut: 1.32 (e3d19f74cf7); upstream 3e8607b6798 (mvs, ok gnezdo) moved the VM_ANONMIN/VTEXTMIN/VNODEMIN code but kept the unchecked sum. Its CBMC target was re-targeted (4b5fa4d48e6): patched VERIFIED, upstream code and per-hunk/overcorrect mutants VIOLATED.
Ranking: tier A = CBMC (patched VERIFIED, pre-patch VIOLATED) + VM (BUG on stock S0, OK on S1) + no open review concern; inside A, patches in the UPC complete diff first.
Each applies alone to upstream ca3d9a40de5 unless a dependency is named (status.tsv column `applies`). Readability ideas are follow-ups, not blockers.

## Chris priority (hackers@ 2026-12-19 "core fixes from upc series0/series1")

Ready and on Chris's list, send first: 1.208 1.176 1.183 1.173 1.188 1.87 1.210 1.211 1.95 1.164 (1.87 applies alone now that 1.06 is upstream; 1.95 and 1.164 ready after VM S4).

Ready, not on his list: 1.31 1.83 1.84 1.86 1.203 1.148 1.149 1.186 1.94 1.125 1.143 1.24 1.142.

On his list, not ready yet:
- 1.07 ffs-update-the-vm-size-with-the-inode-size: VM: S3: no difference (S0 also faults beyond EOF after ENOSPC ftruncate)
- 1.14 vfs-handle-vfs-root-errors-on-a-new-mount: VM S1-only OK (S4); review concern open
- 1.28 vfs-release-the-kernel-lock-only-when-held-in-vfs-syncwait: VM: none
- 1.30 uvm-recheck-wiring-and-access-on-every-fault-lookup: VM: S3: dropped (wire leak not attributable apart from 1.88)
- 1.80 uvm-bound-outstanding-swap-file-transfers: review concern open
- 1.88 uvm-retain-wires-across-private-and-vnode-faults: review concern open
- 1.92 vfs-retain-the-mount-across-quota-operations: VM: S3: dropped
- 1.93 exec-exclude-writers-during-image-preparation: review concern open
- 1.96 ffs-lock-the-vnode-before-flushing-deferred-timestamps: VM: S3: dropped
- 1.98 vfs-honor-nowait-while-a-vnode-is-being-reclaimed: VM: S3: dropped
- 1.99 vfs-count-a-lock-attempt-through-its-rollback: VM: S3: dropped
- 1.100 uvm-reject-an-unmapped-start-in-map-cleaning: VM: S1b: no difference; no unmapped address without a map entry below it was found, first == NULL not reached from userland
- 1.137 uvm-dequeue-pages-before-clearing-their-object: VM: S3: both kernels hang in low memory at 256M (pagedaemon on uobjlk/inode); suite needs rethinking
- 1.138 uvm-populate-page-tables-before-reporting-full-swap: VM: none
- 1.170 ufs-release-the-parent-when-a-rename-source-disappears: VM: S3: race not hit
- 1.171 ufs-recheck-the-link-source-after-locking-it: VM: S3: race not hit
- 1.172 uvm-drop-the-object-lock-while-waiting-for-memory: VM: S3: not hit
- 1.174 uvm-keep-failed-vnode-output-dirty: review concern open
- 1.175 uvm-lock-the-vnode-for-a-concurrent-page-in: VM: none
- 1.180 vfs-restart-the-shutdown-scan-after-writing-a-buffer: VM: none; review concern open
- 1.194 vfs-reference-the-covered-vnode-before-releasing-the-root: VM: none
- 1.201 ufs-stop-rename-after-a-failed-parent-entry-write: VM: none; review concern open
- 1.202 unveil-retain-the-root-during-a-cover-lookup: VM: none
- 1.206 ffs-check-the-inode-range-before-releasing-the-buffer: VM: S3: dropped
- 1.209 ffs-retain-superblock-changes-after-output-errors: VM: no: no userland observable
- 1.212 ffs-return-fragment-extension-write-errors: VM: S1b: S0 all 6 writes succeed; S1 all fail but on the data block (1.05), so the extension path is not isolated
- 1.214 ffs-keep-failed-clean-transitions-read-only: review concern open
- 1.225 vfs-reject-negative-vnode-io-lengths: VM: none
- 1.230 ufs-serialize-directory-ancestry-checks-and-updates: VM: S2: race not hit on S0; review concern open
- 0.64 hppa-preserve-saved-reference-and-modify-state: series0, not started
- 0.65 hppa-test-access-rights-before-combining-aliases: series0, not started
- 0.79 hppa-serialize-pte-updates-with-tlb-miss-handlers: series0, not started
- 0.67 powerpc-retain-page-attributes-after-invalidation: series0, not started
- 0.71 m88k-preserve-pte-bits-collected-during-invalidation: series0, not started
- 0.89 alpha-retain-the-pmap-during-reference-fault-emulation: series0, not started
- 0.92 i386-recheck-saved-page-attributes-after-the-pv-walk: series0, not started
- 0.69 powerpc-preserve-requested-write-permission: series0, not started
- 0.93 powerpc64-complete-reentry-of-an-existing-mapping: series0, not started
- 0.54 mips64-correct-cache-alias-and-pv-cache-modes: series0, not started
- 0.72 m88k-prepare-replacement-mappings-before-removal: series0, not started
- 0.78 sparc64-complete-tsb-and-tlb-invalidation-on-mp: series0, not started

Not in upc-min.tgz (Chris numbers a newer series): 0.79a 0.54a 0.53a 0.56a 0.100 1.88a-g 1.231.

## Tier A: ready (20 at 2026-12-20; 1.150 since superseded)

1. **1.12** ffs-mark-the-filesystem-dirty-before-enabling-writes (in UPC) — applies alone now that 1.11 is upstream (73c20af359f)
   - diff: upc/min/series1/1.12-ffs-mark-the-filesystem-dirty-before-enabling-writes.diff
   - CBMC: regress/sys/cbmc/ffs/s1_1_12_ro_to_rw_marker patched=VERIFIED prepatch=VIOLATED
   - VM: S1b pass
   - follow-up idea: the ro->rw block now sits inside the common `success:` tail of ffs_mount next to the rw->ro handling; moving it into a helper such as ffs_mount_enable_writes(ump) with a comment "the dirty image goes to disk before fs_ronly is cleared" would make the ordering obvious.
2. **1.06** ffs-preserve-the-first-error-from-ffs-truncate (in UPC)
   - diff: upc/min/series1/1.06-ffs-preserve-the-first-error-from-ffs-truncate.diff
   - CBMC: regress/sys/cbmc/ffs/s1_1_06_truncate_first_error patched=VERIFIED prepatch=VIOLATED
   - VM: S2 pass
   - follow-up idea: the repeated "if (error && allerror == 0) allerror = error" could be a tiny helper or macro (e.g. keep_first_error(&allerror, error)) used in ffs_truncate and ffs_indirtrunc, with a comment saying the first failure is the one reported.
3. **1.207** ffs-stop-a-read-only-update-after-sync-failure (in UPC)
   - diff: upc/min/series1/1.207-ffs-stop-a-read-only-update-after-sync-failure.diff
   - CBMC: regress/sys/cbmc/ffs/s1_1_207_ro_update_sync patched=VERIFIED prepatch=VIOLATED
   - VM: S1b pass
4. **1.31** uvm-charge-only-anonymous-mappings-in-mprotect (in UPC)
   - diff: upc/min/series1/1.31-uvm-charge-only-anonymous-mappings-in-mprotect.diff
   - CBMC: regress/sys/cbmc/uvm/s1_1_31_mprotect_dused patched=VERIFIED prepatch=VIOLATED
   - VM: S1 pass (BUG on S0, OK on S1)
   - follow-up idea: the two uvm_obj == NULL tests (check loop and update loop) could be one helper such as uvm_mapent_charged(iter) shared with the unmap path (uvm_map.c:2015) so the three sites cannot drift apart.
5. **1.83** nfs-release-the-leaf-on-create-errors (in UPC)
   - diff: upc/min/series1/1.83-nfs-release-the-leaf-on-create-errors.diff
   - CBMC: regress/sys/cbmc/nfs/s1_1_83_create_leaf patched=VERIFIED prepatch=VIOLATED
   - VM: S1b pass
6. **1.84** nfs-avoid-freeing-the-path-twice-after-a-failed-mknod (in UPC)
   - diff: upc/min/series1/1.84-nfs-avoid-freeing-the-path-twice-after-a-failed-mknod.diff
   - CBMC: regress/sys/cbmc/nfs/s1_1_84_mknod_pnbuf patched=VERIFIED prepatch=VIOLATED
   - VM: S1b pass (S0 panics: namei double pool_put in nfsrv_create)
7. **1.86** nfs-release-the-source-lookup-on-rename-decode-errors (in UPC)
   - diff: upc/min/series1/1.86-nfs-release-the-source-lookup-on-rename-decode-errors.diff
   - CBMC: regress/sys/cbmc/nfs/s1_1_86_rename_decode patched=VERIFIED prepatch=VIOLATED
   - VM: S2 pass
8. **1.203** nfs-release-rejected-rpc-replies (in UPC)
   - diff: upc/min/series1/1.203-nfs-release-rejected-rpc-replies.diff
   - CBMC: regress/sys/cbmc/nfs/s1_1_203_reply_release patched=VERIFIED prepatch=VIOLATED
   - VM: S2 pass
9. **1.208** ffs-preserve-superblock-storage-during-reload (stock only)
   - diff: upc/min/series1/1.208-ffs-preserve-superblock-storage-during-reload.diff
   - CBMC: regress/sys/cbmc/ffs/s1_1_208_reload_geometry patched=VERIFIED prepatch=VIOLATED
   - VM: S1 pass; S1b S0: Data modified on freelist (size 0x310) after the reload, as CBMC predicted (fs_maxcluster overflow)
10. **1.176** ffs-purge-cached-names-after-reloading-an-inode (stock only)
   - diff: upc/min/series1/1.176-ffs-purge-cached-names-after-reloading-an-inode.diff
   - CBMC: regress/sys/cbmc/ffs/s1_1_176_reload_purge patched=VERIFIED prepatch=VIOLATED
   - VM: S1 pass (BUG on S0, OK on S1)
   - follow-up idea: add a one-line comment above cache_purge(vp) ("names cached from the old disk contents are stale").
11. **1.183** ffs-retain-pending-inode-updates-after-io-errors (stock only)
   - diff: upc/min/series1/1.183-ffs-retain-pending-inode-updates-after-io-errors.diff
   - CBMC: regress/sys/cbmc/ffs/s1_1_183_update_retry patched=VERIFIED prepatch=VIOLATED
   - VM: S2 pass
12. **1.173** uvm-reject-incomplete-vnode-page-writes (stock only)
   - diff: upc/min/series1/1.173-uvm-reject-incomplete-vnode-page-writes.diff
   - CBMC: regress/sys/cbmc/uvm/s1_1_173_short_write patched=VERIFIED prepatch=VIOLATED
   - VM: S1 pass (BUG on S0, OK on S1)
   - follow-up idea: the condition could be split into two named tests, e.g. `short_write = (rw == UIO_WRITE && uio.uio_resid != 0)` next to a comment saying a write must be complete because uvn_flush marks the whole cluster clean on VM_PAGER_OK.
13. **1.139** uvm-reject-invalidation-of-wired-mappings (stock only)
   - diff: upc/min/series1/1.139-uvm-reject-invalidation-of-wired-mappings.diff
   - CBMC: regress/sys/cbmc/uvm/s1_1_139_clean_wired patched=VERIFIED prepatch=VIOLATED
   - VM: S1 pass (BUG on S0, OK on S1)
   - follow-up idea: the new test could be a named local such as `invalidating = (flags & (PGO_CLEANIT|PGO_FREE)) == (PGO_CLEANIT|PGO_FREE)` with a comment citing msync(2) EBUSY, and the existing UVM_ET_ISSUBMAP test just above it is repeated in the following condition (redundant).
14. **1.148** nfs-queue-only-present-tcp-records (stock only)
   - diff: upc/min/series1/1.148-nfs-queue-only-present-tcp-records.diff
   - CBMC: regress/sys/cbmc/nfs/s1_1_148_empty_record patched=VERIFIED prepatch=VIOLATED
   - VM: S2 pass
15. **1.149** nfs-free-incomplete-tcp-records-on-close (stock only)
   - diff: upc/min/series1/1.149-nfs-free-incomplete-tcp-records-on-close.diff
   - CBMC: regress/sys/cbmc/nfs/s1_1_149_zapsock_frag patched=VERIFIED prepatch=VIOLATED
   - VM: S2b pass (fragment loop vs control: S0 +3049, S1 +53 mbufs for 3000 connections)
16. **1.188** nfs-drain-a-failed-mount-before-freeing-it (stock only)
   - diff: upc/min/series1/1.188-nfs-drain-a-failed-mount-before-freeing-it.diff
   - CBMC: regress/sys/cbmc/nfs/s1_1_188_failed_mount patched=VERIFIED prepatch=VIOLATED
   - VM: S2 pass (S0 faults in _rb_remove, OK on S1)
   - follow-up idea: the bad: tail now repeats nfs_unmount's last lines (m_freem nam, timeout_del, timeout_set_proc(nfs_reaper), timeout_add, mnt_data = NULL); a helper such as nfs_mount_free_deferred(mp, nmp) used by both would keep them in step, and a comment on why the reaper is needed (nfs_timer may still be running) belongs there.
17. ~~**1.150** nfs-report-the-statistics-sysctl-length~~ superseded upstream by a7261d6a84e (stock only)
   - diff: upc/min/series1/1.150-nfs-report-the-statistics-sysctl-length.diff
   - CBMC: regress/sys/cbmc/nfs/s1_1_150_stats_oldlen patched=VERIFIED prepatch=VIOLATED
   - VM: S1 pass (BUG on S0, OK on S1)
18. **1.186** ufs-reject-partial-quota-records (stock only)
   - diff: upc/min/series1/1.186-ufs-reject-partial-quota-records.diff
   - CBMC: regress/sys/cbmc/ufs/s1_1_186_dqget_partial patched=VERIFIED prepatch=VIOLATED
   - VM: S2 pass
19. **1.94** dt-correct-the-buffer-cache-probe-arguments (stock only)
   - diff: upc/min/series1/1.94-dt-correct-the-buffer-cache-probe-arguments.diff
   - CBMC: regress/sys/cbmc/dt/s1_1_94_bufcache_nargs patched=VERIFIED prepatch=VIOLATED
   - VM: S1b pass (kern.allowdt=1 in guest image)
   - follow-up idea: a compile-time check tying the DT_STATIC_PROBEn arity to TRACEPOINT call sites is not possible in C; instead, a comment next to the two probe declarations naming the vfs_bio.c call sites would make a future mismatch visible.
20. **1.125** softraid-rebuild-start (stock only)
   - diff: upc/min/series1/1.125-softraid-rebuild-start.diff
   - CBMC: regress/sys/cbmc/dev/s1_1_125_rebuild_active patched=VERIFIED prepatch=VIOLATED
   - VM: S2c pass (S0 uvm_fault in sd_buf_done after detach during rebuild; S1 OK after 141 rebuild-then-delete pairs)
   - follow-up idea: the flag is now set in two places far from where it is cleared (sr_rebuild_init, sr_ioctl_createraid set; sr_rebuild_start, sr_rebuild_thread clear). A helper sr_rebuild_schedule(sd) doing "sd_reb_abort = 0; sd_reb_active = 1; kthread_create_deferred(...)" used by both callers, with a comment "set before the deferral: shutdown waits on it", would keep the three lines together; createraid also should reset sd_reb_abort for symmetry.

## Tier A additions after VM batch S3 (2026-12-20)

21. **1.143** vnd-retain-the-backing-vnode-while-querying-attributes (in UPC)
   - diff: upc/min/series1/1.143-vnd-retain-the-backing-vnode-while-querying-attributes.diff
   - CBMC: regress/sys/cbmc/dev/s1_1_143_get_retain patched=VERIFIED prepatch=VIOLATED
   - VM: S3 pass
22. **1.87** ffs-retain-blocks-after-failed-truncate-pointer-updates (in UPC) — needs 1.06 (tier A #2)
   - diff: upc/min/series1/1.87-ffs-retain-blocks-after-failed-truncate-pointer-updates.diff
   - CBMC: regress/sys/cbmc/ffs/s1_1_87_truncate_release patched=VERIFIED prepatch=VIOLATED
   - VM: S3 pass
23. **1.24** vnd-count-active-transfers-before-clearing-configuration (stock only)
   - diff: upc/min/series1/1.24-vnd-count-active-transfers-before-clearing-configuration.diff
   - CBMC: regress/sys/cbmc/dev/s1_1_24_clr_active patched=VERIFIED prepatch=VIOLATED
   - VM: S3 pass
24. **1.142** vnd-decrypt-only-complete-sectors-after-a-short-read (stock only) — needs 1.24 (send together)
   - diff: upc/min/series1/1.142-vnd-decrypt-only-complete-sectors-after-a-short-read.diff
   - CBMC: regress/sys/cbmc/dev/s1_1_142_short_read patched=VERIFIED prepatch=VIOLATED
   - VM: S1 pass (BUG on S0, OK on S1)
25. **1.210** ffs-check-the-full-block-range-before-freeing (stock only)
   - diff: upc/min/series1/1.210-ffs-check-the-full-block-range-before-freeing.diff
   - CBMC: regress/sys/cbmc/ffs/s1_1_210_blkfree_range patched=VERIFIED prepatch=VIOLATED
   - VM: S3 pass
26. **1.211** ffs-complete-inode-block-initialization-before-allocation (stock only)
   - diff: upc/min/series1/1.211-ffs-complete-inode-block-initialization-before-allocation.diff
   - CBMC: regress/sys/cbmc/ffs/s1_1_211_nodealloc_write patched=VERIFIED prepatch=VIOLATED
   - VM: S3 pass

## Tier A-, one step from ready

- (1.142 moved to tier A with 1.24 after S3.)

## Tier B: CBMC + VM pass, review concern open

- **1.147** nfs-keep-active-requests-in-the-duplicate-cache: the patch makes RC_INPROG entries unrecyclable (nfs_srvcache.c:184-188), but several paths leave an entry INPROG forever: nfs_syscalls.c:401-405 (non-reserved source port, nfssvc_checknam == -1, drops without nfsrv_updatecache) and nfs_syscalls.c:408-413 (procedure returned mreq == NULL, break witho...
- **1.141** vnd-check-the-backing-block-device-for-recursion: vndcheckbacking (vnd.c:411-433) is right for VREG via VOP_BMAP and VBLK, and guards MFS's synthetic dev via nblkdev. Gaps: only VBLK is rejected, VCHR backing (/dev/rvnd0c) is not examined (vnd on a char device gets size 0 here anyway); filesystems whose VOP_BMAP returns the file itself (nfs) are no...
- **1.174** uvm-keep-failed-vnode-output-dirty: when result is an error and flags lacks PGO_FREE/DEACTIVATE the pages stay dirty and the vnode stays on the writable list, so a permanently failing device (ENOSPC, vanished NFS) makes every sync retry forever and the object can never be released; uvn_flush callers other than uvm_vnp_sync (uvn_detach...
- **1.214** ffs-keep-failed-clean-transitions-read-only (needs 1.12): adds public MNT_KEEPRDONLY 0x00400000 to sys/sys/mount.h (kernel-internal flag in MNT_OP_FLAGS); it is not in MNT_VISFLAGMASK(0x0400ffff) so userland never sees it, and it cannot be set from userland (vfs_syscalls masks flags), but upstream will ask for a different mechanism or a comment. ffs_unmoun...
- **1.93** exec-exclude-writers-during-image-preparation: the logic is plausible (v_exec_refs taken under vnode lock in vn_exec_hold, kern_exec.c:231 and exec_elf.c:381; each vmcmd with a vp takes its own ref in new_vmcmd; last rele clears VTEXT only if uvn has no refs, vfs_vnops.c:328-349). Items for review: (1) struct vnode gains v_exec_refs mid-structur...
- **1.80** uvm-bound-outstanding-swap-file-transfers: (1) large rewrite, no tests recorded; (2) sw_reg_start() distinguishes first start from completion by cbp->b_vp != NULL (uvm_swap.c:~1263); this relies on every previous use leaving child b_vp NULL (brelvp does) and on sw_reg_get memset only clearing the parent - OK today but fragile; (3) worker is ...
- **1.88** uvm-retain-wires-across-private-and-vnode-faults (needs 1.30): the commit message itself lists residual wire leaks (shared-amap replacement, lower shared/MP COW revoking aliases, uvm_vslock_device retry on timestamp change taking extra wires) and says no build/boot/test was done. Specific risks: uvm_fault_wire_count() (uvm_fault.c:636) samples the PTE with pmap...

Notes: 1.147 concern (INPROG leak) is fixed by 4ade3af6541, use upc/min/series1-fixed/; the review concern text predates the fixup.

## Tier C: CBMC only (58); VM not run or not feasible. Tier D: reachability unclear or concern, CBMC only (33). See status.tsv.

## Series0 vs upstream c6fc8f6951c (not tracked as rows)

- 0.35a riscv64-check-hart-ids-before-attachment: upstream (reverse-applies).
- 0.23 x86-skip-witness-for-the-ioapic-register-lock: amd64 half is upstream a8ad3348fed (armani); i386 half not.
- 0.34 powerpc64-riscv64-build-the-mp-interrupt-handler-without-ddb: riscv64 half upstream 11eaede4117 (kettenis, "with chris@", different shape); powerpc64 half not.
- 0.36 riscv64-initialize-interrupt-enables-on-secondary-harts: still applies; upstream 0ac69c4f01e (kettenis, "prompted by a diff from chris@") does csr_write(sie, SIE_SSIE) at the end of cpu_start_secondary instead. Check whether 0.36 is still wanted.

CBMC recheck after the merge (2026-12-23): the 15 s1 targets whose sources upstream changed (ffs_vfsops.c, ufs_vnops.c, nfs_subs.c) still report no failures.
