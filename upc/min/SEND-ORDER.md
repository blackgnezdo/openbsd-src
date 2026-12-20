# Send order for unsent series1 patches (2026-12-20)

Already sent to hackers@ (Greg's mail): 1.05 1.11 1.13 1.25 1.97 1.121 (adjusted). 1.13 1.79 and x.1 are upstream.
Ranking: tier A = CBMC (patched VERIFIED, pre-patch VIOLATED) + VM (BUG on stock S0, OK on S1) + no open review concern; inside A, patches in the UPC complete diff first.
Each applies alone to upstream 409832006bc unless a dependency is named. Readability ideas are follow-ups, not blockers.

## Tier A: ready (20)

1. **1.12** ffs-mark-the-filesystem-dirty-before-enabling-writes (in UPC) — needs 1.11 (sent 2026-12-19)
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
17. **1.150** nfs-report-the-statistics-sysctl-length (stock only)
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
