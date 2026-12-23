# How NetBSD trunk handles the series1 bugs

Source: NetBSD/src trunk, fetched 2026-12-23 (ffs_inode.c rev 1.133).
Verdicts come from reading the code. Nothing was built or run on NetBSD.

Verdicts: `same-bug` (unfixed in NetBSD, possibly only in part),
`fixed-same`, `fixed-differently`, `n/a`.

## 1.06 ffs: first error from ffs_truncate: fixed-differently

The last partial block is zeroed through the page cache and the flush is
checked, and later errors do not overwrite earlier ones:

    error = VOP_PUTPAGES(ovp, round_page(length), round_page(eoz), ...);   /* ffs_truncate */
    if (error) return error;
    ...
    error = ffs_update(ovp, NULL, NULL, UPDATE_WAIT);
    if (error && !allerror) allerror = error;

Gap on their side: an ffs_indirtrunc() error does `goto out`, and `out:`
copies only EAGAIN into allerror, so `return (allerror)` can report success
after EIO. Our patch records it. The growth path also ignores the result of
its IO_SYNC VOP_PUTPAGES().

## 1.12 ffs: mark dirty before enabling writes: same-bug

ffs_mount() sets fs_ronly = 0 and then does
`(void) ffs_cgupdate(ump, MNT_WAIT);`.

## 1.24 vnd: count active transfers before clearing: fixed-differently

vndclear() does not reject a busy unit. It drains the queue and joins the
I/O thread before closing the vnode:

    bufq_drain(vnd->sc_tab);
    vnd->sc_flags |= VNF_VUNCONF;
    wakeup(&vnd->sc_tab);
    while (vnd->sc_flags & VNF_KTHREAD)
            tsleep(&vnd->sc_kthread, PRIBIO, "vnthr", 0);

The read/write path (handle_with_rdwr) runs synchronously on that thread, so
this covers it. Unsure: the handle_with_strategy path is asynchronous
(vnd->sc_active) and I saw no wait for sc_active == 0 before the thread
exits. Their way (drain and join) would make CLR succeed instead of EBUSY,
but needs a per-unit thread, which our vnd does not have. Not simpler for us.

## 1.31 uvm: charge only anonymous mappings in mprotect: n/a

uvm_map_protect() and sys_mprotect() do no data-limit accounting. There is no
dused counter or RLIMIT_DATA check in uvm_map.c or uvm_mmap.c.

## 1.83 nfs: release the leaf on CREATE errors: same-bug (part)

nfsrv_create(): the existing-file path now does `if (error) vput(vp);`, so
the guarded create is covered. The new-file path is not. A failed exclusive
verifier VOP_SETATTR leaves nd.ni_vp locked:

    error = VOP_SETATTR(nd.ni_vp, &va, cred);      /* after vn_lock(nd.ni_vp) */
    ...
    vp = nd.ni_vp;
    ...
    if (!error) {
            error = nfsrv_composefh(vp, &nsfh, v3);
            ...
            vput(vp);
    }

## 1.84 nfs: pathname freed twice after failed VOP_MKNOD: fixed-differently

VOPs do not free the name. The caller owns a `struct pathbuf`, and
nfsm_reply(0) on a v2 error does `goto nfsmout`, which has one cleanup:

    if (abort) {
            VOP_ABORTOP(nd.ni_dvp, &nd.ni_cnd);
            ... vput(nd.ni_dvp);
            pathbuf_destroy(nd.ni_pathbuf);

Lesson: single ownership of the name removes this class of bug. It is an
interface change, not something for this patch.

## 1.86 nfs: release the source lookup on RENAME decode errors: fixed-same

nfsrv_rename() nfsmout:

    if (fromnd.ni_cnd.cn_nameiop) {
            VOP_ABORTOP(fromnd.ni_dvp, &fromnd.ni_cnd);
            ... pathbuf_destroy(fromnd.ni_pathbuf);
            vrele(fromnd.ni_dvp);
            vrele(fvp);
    }

fdirp is released separately, as in our patch.

## 1.87 ffs: retain blocks after failed truncate pointer updates: same-bug

Without WAPBL, a failed pointer write is recorded and the blocks are freed
anyway:

    error = ffs_update(ovp, NULL, NULL, UPDATE_WAIT);   /* ffs_truncate */
    if (error && !allerror) allerror = error;
    ... ffs_blkfree(...)

    error = bwrite(bp);                                 /* ffs_indirtrunc */
    if (error) allerror = error;
    ... recursion and ffs_blkfree(fs, ip->i_devvp, nb, ...)

WAPBL mounts register deallocations in the journal instead.

## 1.94 dt: buffer cache probe arguments: n/a

The dt(4) provider and the bufcache_take/rel probes are OpenBSD code.

## 1.95 ffs: offset after short buffer I/O: same-bug (narrower reach)

ffs_bufrd() (ufs_readwrite.c) has the same arithmetic:

    size -= bp->b_resid;
    if (size < xfersize) {
            if (size == 0) break;
            xfersize = size;
    }
    error = uiomove((char *)bp->b_data + blkoffset, xfersize, uio);

ffs_bufwr() likewise uses `size = ufs_blksize(...) - bp->b_resid` without
blkoffset. Regular files go through the page cache, so only directory and
symlink I/O reaches these.

## 1.121 ahci: validate the NCQ error tag: fixed-differently

ata_recovery_resume() (shared ATA code) accepts the tag only if that slot has
a command outstanding:

    *slot = tb[0] & 0x1f;                          /* ata_read_log_ext_ncq */
    ...
    if ((ata_queue_active(chp) & (1U << eslot)) != 0) {
            xfer = ata_queue_hwslot_to_xfer(chp, eslot);

They also verify the log page checksum. Lesson: testing the active mask
rejects idle and out-of-range tags in one test. We get the same result from
the sc_ncmds bound plus the existing ATA_S_ONCHIP check in ahci_port_intr,
so no change is needed. The log page checksum is a possible separate
hardening.

## 1.125 softraid: count a rebuild before scheduling its thread: n/a

No softraid. The analogue, RAIDframe (rf_netbsdkintf.c), already uses our
pattern: set `raidPtr->recon_in_progress = 1;`, then RF_CREATE_THREAD(), and
clear it if creation fails.

## 1.139 uvm: reject invalidation of wired mappings: same-bug (part)

uvm_map_clean() has a check, but tests the first entry on every iteration:

    for (current = entry; current->start < end; current = current->next) {
            ...
            if ((flags & PGO_FREE) != 0 && VM_MAPENT_ISWIRED(entry)) {
                    vm_map_unlock(map);
                    return EBUSY;
            }

`entry` should be `current`. A wired entry after the first one in the range
is still invalidated.

## 1.142 vnd: decrypt only complete sectors: n/a

NetBSD vnd has no encryption (that is cgd).

## 1.143 vnd: retain the backing vnode in VNDIOCGET: same-bug

vnd_cget() takes neither vndlock() nor a reference:

    if ((vnd->sc_flags & VNF_INITED) == 0)
            return -1;
    vn_lock(vnd->sc_vp, LK_SHARED | LK_RETRY);      /* can sleep */
    error = VOP_GETATTR(vnd->sc_vp, va, l->l_cred);

vndclear() clears VNF_INITED before vn_close() (the ordering we added), but
can still run while this thread sleeps.

## 1.147 nfs: keep active requests in the duplicate cache: same-bug

nfsrv_getcache() recycles the LRU head unless it is momentarily locked,
whatever rc_state is:

    rp = TAILQ_FIRST(&nfsrvlruhead);
    while ((rp->rc_gflags & RC_G_LOCKED) != 0) { cv_wait(...); ... }

An RC_INPROG entry is unlocked while its procedure runs. The separate race of
sleeping between miss and insert is handled: they look up again after
pool_get() and discard their entry if another thread added one (rpdup). That
is an alternative to our M_NOWAIT plus drop. Ours is smaller. If they skipped
RC_INPROG entries they would need our fixup too: the `mreq == NULL` exit in
nfssvc_nfsd() does not call nfsrv_updatecache().

## 1.148 nfs: queue only present TCP records: same-bug

nfsrv_getstream() (nfs_srvsocket.c), whose comment notes that 0-length
records occur:

    if (slp->ns_sflags & SLP_S_LASTFRAG) {
            if (slp->ns_recend)
                    slp->ns_recend->m_nextpkt = slp->ns_frag;
            else
                    slp->ns_rec = slp->ns_frag;
            slp->ns_recend = slp->ns_frag;          /* may be NULL */

## 1.149 nfs: free incomplete TCP records on close: fixed-same

nfsrv_zapsock(): `m_freem(slp->ns_raw); m_freem(slp->ns_frag);`

## 1.164 ffs: reject a short inode block read: same-bug

ffs_init_vnode():

    error = bread(ump->um_devvp, ..., (int)fs->fs_bsize, 0, &bp);
    if (error) return error;
    ...
    ffs_load_inode(bp, ip, fs, ino);

biowait() returns only b_error, and NetBSD vnd can complete with b_error 0
and b_resid != 0. ffs_reload() is the same.

## 1.173 uvm: reject incomplete vnode page writes: fixed-differently

Pageout does not go through VOP_WRITE. genfs_do_io() sends buffers to
VOP_STRATEGY, and a split transfer turns a short piece into an error:

    if (bp->b_error == 0 &&                         /* nestiobuf_iodone */
        (bp->b_bcount < bp->b_bufsize || bp->b_resid > 0)) {
            error = SET_ERROR(EIO);

Gap: when the run fits in one buffer (bp == mbp), I found no b_resid check.
Lesson: rejecting short output where the transfer completes is the same rule
as ours. Our uvn_io() check is the right place for our pager.

## 1.176 ffs: purge cached names after reload: same-bug

ffs_reload() steps 4 to 6 recycle inactive vnodes and, for active ones, do
vinvalbuf() then ffs_load_inode(). There is no cache_purge(). NetBSD's name
cache also holds mode/uid/gid (cache_enter_id), which reload does not refresh
either (not traced further).

## 1.183 ffs: retain pending inode updates after I/O errors: same-bug (part)

ffs_update() clears the flags only after a successful read, so a read error
keeps the update pending:

    error = bread(ip->i_devvp, ..., B_MODIFY, &bp);
    if (error) return (error);
    ip->i_flag &= ~(IN_MODIFIED | IN_ACCESSED);

A failed `return (bwrite(bp));` still loses it, and there is no short-read
check. Their ordering would cover our read-error line without setting the flag
back, but we still need that for bwrite().

## 1.186 ufs: reject partial quota records: same-bug

dq1get() (ufs_quota1.c) handles only the fully absent record:

    error = VOP_READ(dqvp, &auio, 0, ump->um_cred[type]);
    if (auio.uio_resid == sizeof(struct dqblk) && error == 0)
            memset((void *)&dq->dq_un.dq1_dqb, 0, sizeof(struct dqblk));

A second problem seen in passing (ufs_quota.c): dqget()'s error path does
`LIST_REMOVE(dq, dq_hash)` and then dqrele(), whose last-reference path does
LIST_REMOVE on the same entry again. Our patch avoids the double removal by
leaving the entry on the chain.

## 1.188 nfs: drain a failed mount before freeing it: fixed-differently

mountnfs() ignores the root VOP_GETATTR() result, so nothing jumps to `bad`
once the root vnode exists:

    VOP_GETATTR(vp, attrs, l->l_cred);

The retransmit timer is global (nfs_timer), not a per-mount timeout in the
freed structure. Ignoring the error lets a mount succeed with a bad root, so
it is not a better fix for us.

## 1.203 nfs: release rejected RPC replies: fixed-same

nfs_request() (nfs_clntsocket.c), rpc_msgdenied: `m_freem(mrep); goto nfsmout;`.
The `if (error) goto nfsmout;` right after nfs_reply() does not free mrep; I
could not tell whether a reply can be present there.

## 1.207 ffs: rw->ro remount and write errors: fixed-differently

There is no separate VFS_SYNC before ffs_flushfiles(). vflush(WRITECLOSE)
does VOP_FSYNC(FSYNC_WAIT) on every regular file and returns the first error,
and ffs_flushfiles() returns the devvp fsync error before fs_ronly flips.

## 1.208 ffs: preserve superblock storage during reload: fixed-same

ffs_reload() rejects changed geometry and keeps the pointers:

    if ((newfs->fs_sbsize != fs_sbsize) ||
        (newfs->fs_cssize != fs->fs_cssize) ||
        (newfs->fs_contigsumsize != fs->fs_contigsumsize) ||
        (newfs->fs_ncg != fs->fs_ncg)) { ... return (EINVAL); }
    ...
    newfs->fs_contigdirs = fs->fs_contigdirs;

They do not compare cgsize, bsize, fsize or frag, and do not preserve
fs_fmod. Ours is stricter.

## 1.210 ffs: check the full block range before freeing: same-bug (part)

ffs_check_bad_allocation() runs before dtog() and compares the full daddr_t,
so the u_int truncation is gone:

    if (bno >= fs->fs_size) { ... return EINVAL; }

A negative bno still passes, and the end of the range is not checked.

## 1.211 ffs: initialize the inode block before allocating: same-bug (part)

ffs_nodealloccg() now writes the inode block synchronously before the
cylinder group, but ignores both results after updating bitmap and counters:

    if (ibp != NULL) {
            bwrite(ibp);
            bwrite(bp);
    } else
            bdwrite(bp);

Their bwrite() also becomes a delayed write on MNT_ASYNC, which our
B_NOCACHE prevents.

## 1.04 bufq: drain throttled writers before destroying a queue: n/a

subr_bufq.c has no hi/lo throttling and no bufq_wait(), so nobody can sleep
inside the queue. bufq_free() only does `KASSERT(bufq_peek(bufq) == NULL);`,
`bq_fini()` and `kmem_free()`.

## 1.07 ffs: update the VM size with the inode size: fixed-same

In ffs_truncate() the shrink path returns early if ufs_balloc_range() or the
page flush fails, and only then changes both sizes together:

    genfs_node_wrlock(ovp);
    oip->i_size = length;
    DIP_ASSIGN(oip, size, length);
    uvm_vnp_setsize(ovp, length);

The growth path calls uvm_vnp_setsize() only after allocation succeeds.

## 1.10 scsi: deactivate the child before draining its link: n/a

scsipi has no dying link state or xsh handlers that a child must withdraw.
scsipi_target_detach() calls config_detach() on the child first, and the child
drains itself (sddetach(): dk_drain(), then scsipi_kill_pending(periph)).

## 1.14 vfs: handle VFS_ROOT errors on a new mount: same-bug

mount_domount() publishes the mount (mountlist_append, vp->v_mountedhere = mp)
without calling VFS_ROOT(). mount_checkdirs() then does:

    if (vrefcnt(olddp) == 1) {
            return;
    }
    if (VFS_ROOT(olddp->v_mountedhere, LK_EXCLUSIVE, &newdp))
            panic("mount: lost mount");

So a VFS_ROOT error panics if the covered vnode has another user, and is
otherwise not reported.

## 1.21 nvme: bound the Identify transfer size calculation: same-bug

nvme_identify():

    if (sc->sc_identify.mdts > 0) {
            mdts = (1 << sc->sc_identify.mdts) * (1 << mps);
            if (mdts < sc->sc_mdts)
                    sc->sc_mdts = mdts;
    }

mps is NVME_CAP_MPSMIN(cap), a shift of 12 or more, so the int arithmetic
overflows for mdts around 20 and above, and mdts >= 32 is an invalid shift.

## 1.22 hibernate: wake devices after an aborted resume: n/a

NetBSD has no suspend-to-disk of this kind. In the nearest code (ACPI sleep),
pmf_system_suspend() ignores per-device failures
(`/* XXX joerg check return value and abort suspend */`), so there is no
partial-quiesce abort path.

## 1.27 dt: include every CPU in skipped-tick and recursion totals: n/a

NetBSD has no dt(4).

## 1.28 vfs: release the kernel lock only when held in vfs_syncwait: n/a

vfs_syncwait() (vfs_syscalls.c) does not touch the kernel lock. It only sleeps
with kpause().

## 1.30 uvm: recheck wiring and access on every fault lookup: same-bug

uvm_fault_internal() initialises flt once, outside the ERESTART loop.
uvm_fault_check() sets the flags for a wired entry and never clears them:

    if (VM_MAPENT_ISWIRED(ufi->entry)) {
            flt->wire_mapping = true;
            flt->wire_paging = true;
            flt->narrow = true;
    }
    if (flt->wire_mapping) {
            flt->access_type = flt->enter_prot; /* full access for wired */

The comment on the struct says wire_paging "does never change". A retry that
finds a different, unwired entry keeps the old access_type (which can give a
spurious EFAULT from the protection check) and still calls uvm_pagewire(),
leaving an unwired page wired. Read from code; the race was not reproduced.

## 1.32 uvm: bound reclaim percentages before adding them: fixed-same

uvm_sysctlpctparam() range-checks before min_check() adds the three values:

    if (t < 0 || t > 100)
            return EINVAL;
    error = uvm_pctparam_check(pct, t);

## 1.33 nfs: bound attribute cache age before conversion: same-bug

nfs_attrtimeo() (nfs_clntsubs.c):

    timeo = (time_second - np->n_mtime.tv_sec) / 10;
    timeo = uimax(timeo, NFS_MINATTRTIMO);
    timeo = uimin(timeo, NFS_MAXATTRTIMO);

The subtraction can overflow, and uimax() truncates the time_t to unsigned
int. A server mtime in the future gives a negative value, which becomes large
and selects the maximum timeout.

## 1.80 uvm: bound outstanding swap file transfers: same-bug (part)

sw_reg_strategy() still runs in the caller, including the pagedaemon, calls
VOP_BMAP() there, and queues children on an unbounded bufq. Only active I/O is
limited by swd_maxactive. The buffer allocation differs from stock OpenBSD:

    nbp = getiobuf(devvp, !uvm_lwp_is_pagedaemon(curlwp));
    if (nbp == NULL) {
            error = ENOMEM;

So the pagedaemon does not sleep for a buffer; the pageout fails instead. That
is a lighter alternative to our reservation for this one sleep, but it does
not cover the BMAP sleep, inline NFS I/O or queue growth.

## 1.81 nfs: omit raw I/O from buffer cache counters: n/a

nfs_bio.c has no buffer cache pending counters (no bcstats equivalent).

## 1.82 nfs: copy the anonymous credential before vnode lookup: fixed-differently

netexport_check() also returns the export table's own credential pointer and
nfsrv_fhtovp() uses it after VFS_FHTOVP(). But nfssvc_nfsd() (nfs_syscalls.c)
holds the export lock across the whole request:

    netexport_rdlock();
    ... error = (*(nfsrv3_procs[nd->nd_procnum]))(nd, slp, l, &mreq);
    netexport_rdunlock();

Replacing exports takes netexport_wrlock(), so the pointer stays valid. Their
way makes export updates wait for requests in flight. Copying early, as we do,
is smaller for us.

## 1.85 nfs: abort a create before releasing the directory: fixed-differently

nfsrv_create() calls VOP_ABORTOP() before any vput of the parent, and
VOP_MKNOD() returns the new vnode, so there is no second lookup (and no wrong
credential for one):

    VOP_ABORTOP(nd.ni_dvp, &nd.ni_cnd);
    vput(nd.ni_dvp);
    abort = 0;

No simpler fix for us; this comes from their VOP interface.

possible NetBSD bug (untested): nfsrv_mknod() releases the parent twice when
kauth refuses a device node. The refusal does `VOP_ABORTOP(...);
vput(nd.ni_dvp); goto out;` and `out:` does `vput(nd.ni_dvp)` again. An NFSv3
MKNOD of a device by a non-root (or squashed) user should reach it.

## 1.88 uvm: retain wires across private and vnode faults: same-bug (part)

Every fault in a wired entry still takes another page wire
(uvm_fault_upper_done(): `if (wire_paging) { ... uvm_pagewire(pg);`), while
uvm_fault_unwire_locked() drops one per mapped page and skips pages with no
PTE (`if (!pmap_extract(pmap, va, &pa)) continue;`). uvm_map_protect() only
pmap_protect()s a wired entry, so lowering and restoring protection should
refault and over-count.

Covered on their side: fork of a wired entry copies in the child at once
(amap_cow_now()) and does not write-protect the parent, so the mlock + fork +
write case does not arise there. Not tested.

## 1.90 mpii: remove completed commands from the timeout queue: same-bug

mpii_scsi_cmd_tmo() links the ccb on sc_ccb_tmos by ccb_link. mpii_intr()
reuses ccb_link for the completion list without removing it:

    ccb->ccb_state = MPII_CCB_READY;
    ccb->ccb_rcb = rcb;
    SIMPLEQ_INSERT_TAIL(&ccbs, ccb, ccb_link);

mpii_scsi_cmd_done() no longer unlinks it at all. mpii_scsi_cmd_tmo_handler()
takes the whole list and walks SIMPLEQ_NEXT, which completion can overwrite.

possible NetBSD bugs (untested): the handler does not check mpii_get_ccb() for
NULL; mpii_scsi_cmd_done() initialises `bool timeout = 1`, so XS_RESET is
never reported.

## 1.92 vfs: retain the mount across quota operations: fixed-differently

do_sys_quotactl() keeps the path vnode referenced across the operation and
does `vrele(vp);` only at the end. That is a smaller change and stops an
ordinary unmount. It is unclear whether it protects mp against a forced
unmount; our mount reference does, so keep ours.

## 1.93 exec: exclude writers during image preparation: fixed-differently

NetBSD marks text before reading the program headers, under the vnode lock
(exec_elf_makecmds() and elf_load_file()):

    vn_lock(epp->ep_vp, LK_EXCLUSIVE | LK_RETRY);
    error = vn_marktext(epp->ep_vp);

vn_marktext() returns ETXTBSY if v_writecount != 0 and sets VI_TEXT under the
interlock; vn_writechk() refuses writers while VI_TEXT is set. Smaller than our
reference count, with two gaps: check_exec() unlocks after reading the first
header and before the mark, and a failed exec leaves VI_TEXT set until the
vnode is reclaimed. Ours closes both.

## 1.96 ffs: lock the vnode before flushing deferred timestamps: fixed-same

ffs_sync() takes each vnode from the iterator, locks it, and only then writes
it (`error = vn_lock(vp, LK_EXCLUSIVE | ...)`, then ffs_update() or
VOP_FSYNC()). ffs_sync_selector() only inspects the inode flags.

## 1.98 vfs: honor LK_NOWAIT while a vnode is being reclaimed: fixed-differently

vn_lock() just calls VOP_LOCK(), which uses fstrans_start_nowait() for
LK_NOWAIT, and genfs_lock() uses rw_tryenter():

    if (ISSET(flags, LK_NOWAIT)) {
            if (!rw_tryenter(&vip->vi_lock, op))
                    return EBUSY;

This is a different locking design; no simpler change for us.

## 1.99 vfs: count a lock attempt through its rollback: n/a

vn_lock() has no v_lockcount and no lock-then-undo step. The vnode lock
(vi_lock) lives in the vnode itself, not in filesystem data that reclaim frees.

## 1.100 uvm: reject an unmapped start in map cleaning: fixed-same

uvm_map_clean():

    if (!uvm_map_lookup_entry(map, start, &entry)) {
            vm_map_unlock(map);
            return EFAULT;
    }

possible NetBSD bug (untested): the wiring check in the loop just below tests
`VM_MAPENT_ISWIRED(entry)` (the first entry) rather than `current`, so
PGO_FREE can pass over a wired entry later in the range.

## 1.102 nvme: unwind command allocation failures: same-bug

nvme_identify() returns without putting the ccb (nvme_ns_identify() does put
it):

    mem = nvme_dmamem_alloc(sc, sizeof(*identify));
    if (mem == NULL)
            return 1;

nvme_ccbs_alloc() uses the PRP allocation unchecked:

    q->q_ccb_prpls = nvme_dmamem_alloc(sc, ...);
    prpl = NVME_DMA_KVA(q->q_ccb_prpls);

possible NetBSD bug (untested): nvme_attach() also ignores the return of the
second nvme_ccbs_alloc() for the admin queue.

## 1.103 nvme: return runtime control commands through the SCSI pool: n/a

NetBSD's nvme is not a SCSI adapter and has no iopool. nvme_ccb_put() itself
wakes waiters (`cv_broadcast(&q->q_ccb_wait)`).

## 1.104 nvme: check the completion status type: same-bug

NVME_CQE_SC() masks only the status code, and these look at nothing else:
ld_nvme_biodone() (all disk I/O), nvme_ns_sync_done(), nvme_getcache_done()
and nvme_setcache_done().

    uint16_t status = NVME_CQE_SC(cmd_status);
    if (status != NVME_CQE_SC_SUCCESS) {

Callers that test nvme_poll()'s return are fine, since it returns all flags.

## 1.105 nvme: reject an inaccessible controller status register: same-bug

nvme_ready():

    while ((nvme_read4(sc, NVME_CSTS) & NVME_CSTS_RDY) != rdy) {

An all-ones read satisfies the wait for RDY set.

## 1.106 vioblk: honor the device maximum segment size: fixed-same

ld_virtio.c stores SIZE_MAX in sc_size_max and passes it as maxsegsz to
bus_dmamap_create() for the payload maps.

possible NetBSD bug (untested): if SIZE_MAX < MAXPHYS/seg_max it raises
sc_size_max to that quotient, above the limit the device gave.

## 1.107 mfii: save the PCI chipset and tag during attachment: same-bug

mfii_attach() never assigns sc_pc or sc_tag, yet calls:

    sc->sc_ih = pci_intr_establish_xname(sc->sc_pc, ihp[0], IPL_BIO,

It may be harmless on ports that ignore the chipset tag.

## 1.108 mfii: give the abort queue a separate command link: same-bug

struct mfii_ccb has only ccb_link. mfii_scsi_cmd_tmo() uses it for
sc_abort_list and mfii_postq() for the completion list:

    SIMPLEQ_INSERT_TAIL(&sc->sc_abort_list, ccb, ccb_link);   /* tmo */
    SIMPLEQ_INSERT_TAIL(&ccbs, ccb, ccb_link);                /* postq */

## 1.109 mfii: abort the device used by the original command: same-bug

LD commands are sent to `sc->sc_ld[periph->periph_target].ld_target_id`, but
mfii_abort_task() aborts with the SCSI target number and always the PD flag:

    mfii_abort(sc, accb, periph->periph_target, ccb->ccb_smid,
        MPII_SCSI_TASK_ABORT_TASK,
        htole32(MFII_TASK_MGMT_FLAGS_PD));

Only LD commands get there (the PD path's timeout is commented out).

## 1.110 atascsi: reject a LUN whose host port is absent: n/a

NetBSD has no atascsi; SATA disks and port multipliers attach through atabus.

## 1.111 atascsi: free the host-port LUN array: n/a

NetBSD has no atascsi.

## 1.112 atascsi: SCSI_NOSLEEP on ATA data commands: n/a

NetBSD has no atascsi; wd(4) drives ATA directly. ahci_dma_setup() always
loads with BUS_DMA_NOWAIT, so the sleeping load cannot happen there.

## 1.113 umass: keep the bus when child detach fails: same-bug

umass_detach() frees the bus before looking at the error:

    if (scbus->sc_child != NULL)
            rv = config_detach(scbus->sc_child, flags);
    ... umass_scsi_detach(sc);     /* kmem_free(scbus); sc->bus = NULL */
    ...
    if (rv) goto out;

## 1.114 mpath: cancel EMC/HDS status requests: n/a

No mpath driver (not in conf/files or files.scsipi).

## 1.115 mpii: return the target-reset reply: same-bug

    mpii_scsi_cmd_tmo_done(struct mpii_ccb *tccb)
    {
            mpii_put_ccb(tccb->ccb_sc, tccb);
    }

No mpii_push_reply() of tccb->ccb_rcb, and mpii_wait() adds none.

## 1.116 softraid: stop a write when encryption fails: n/a

No softraid.

## 1.117 scsi: detach adapter children first: same-bug (part)

mpii_detach() starts with config_detach_children() (fixed). arc_detach()
(arcmsr.c) does not detach the scsibus it attached:

    arc_stop_bkgrnd_rebuild(self);
    arc_flush_cache(self);
    arc_disable_all_intr(sc);
    ... sysmon_envsys_unregister(sc->sc_sme);
    return 0;

mpt_pci has no detach function (our mpi), and there is no qle.

Possible NetBSD bug (untested): with disks attached, arc detach should trip
config_detach()'s "detached device has children" panic (DIAGNOSTIC). It also
leaves the interrupt established and the pmf handler registered.

## 1.118 ahci: keep PCI resources if core detach fails: fixed-same

    if ((rv = ahci_detach(sc, flags)))      /* ahci_pci_detach */
            return rv;
    ... pci_intr_disestablish(); bus_space_unmap();

The attach-failure part has no analog: the `fail:` path runs before any
interrupt is established.

Possible NetBSD bug (untested): ahci_detach() frees all DMA memory and only
then does `if (adapt->adapt_refcnt != 0) return EBUSY;`, so the PCI layer
keeps the interrupt on a half torn down softc.

## 1.119 ahci: destroy every command's DMA map: fixed-same

Maps are indexed by slot, not taken from a free list:

    for (j = 0; j < sc->sc_ncmds; j++)                  /* ahci_detach */
            bus_dmamap_destroy(sc->sc_dmat, achp->ahcic_datad[j]);

## 1.120 ahci: unload only a loaded map on error: same-bug

NetBSD issues READ LOG EXT as an ordinary command, and the flaw is in the
generic command path. A failed load returns ATASTART_ABORT, then
ahci_cmd_abort() -> ahci_cmd_complete() -> ahci_cmd_done(), which does not
know the load failed:

    if (ata_c->flags & (AT_READ|AT_WRITE) && ata_c->bcount > 0) {
            bus_dmamap_sync(..., 0, map->dm_mapsize, POSTREAD/POSTWRITE);
            bus_dmamap_unload(sc->sc_dmat, map);
    }

Possible NetBSD bug (untested): on x86 with DIAGNOSTIC, that sync of a map
with dm_mapsize 0 should fail KASSERTMSG(offset < map->dm_mapsize). The bio
abort path looks alike (not traced as closely).

## 1.122 mfii: size the reply queue from allocated slots: same-bug

    sc->sc_max_cmds = uimin(sc->sc_max_fw_cmds, 1024) - 1;     /* mfii_attach */
    ...
    sc->sc_reply_postq_depth = roundup(sc->sc_max_fw_cmds, 16);

No lower bound, and the uncapped depth goes out through htole16().

## 1.123 mfii: topology events for unattached buses: n/a

NetBSD's mfii attaches no physical-disk SCSI bus. mfii_aen_pd_insert/remove
only printf(), and pd_state_change just returns.

Possible NetBSD bug (untested): mfii_create_sensors() indexes LD sensors by
list position, but mfii_aen_ld_update() attaches and detaches them by target
number.

## 1.124 mpii: sync request and reply storage: same-bug

All three parts. mpii_intr() calls ccb_done() with no POSTREAD of the request
frame. mpii_push_reply() writes the free queue with no sync of reply or queue:

    rfp[idx] = htole32(rcb->rcb_reply_dva);
    ... mpii_write_reply_free(sc, ...);

mpii_reply() still has the extra POSTREAD|POSTWRITE sync after
`memset(rdp, 0xff, sizeof(*rdp));`.

## 1.126 softraid: count member writes at submission: n/a

No softraid.

## 1.129 xbf: keep the ring until requests drain: n/a

NetBSD's Xen disk is xbd(4), a disk driver with no SCSI bus.
xbd_diskstart() holds sc_lock and loads with BUS_DMA_NOWAIT, so it has no
sleep-while-mapping window. Detach waits for disk_isbusy() and the ring grant
before freeing the ring.

## 1.130 nvme: unregister sensor task and bioctl: n/a

NetBSD's nvme.c registers no sensors and no bio(4) handler.

## 1.131 mfii: unregister sensors before freeing: fixed-same

mfii_detach() calls mfii_destroy_sensors() (sysmon_envsys_unregister(), then
free) and bio_unregister(). The sensors are refreshed by callback, not a task.

Possible NetBSD bug (untested): mfii_aen_unregister() is `/* XXX */`, so an
event can still run mfii_aen_ld_update() during or after detach and use the
freed sensors. The workqueues are never destroyed, and detach does not call
pmf_device_deregister().

## 1.132 mfii: tolerate failed sensor initialization: same-bug

The failure path differs but events still use the missing state:

    rv = sysmon_envsys_register(sc->sc_sme);    /* mfii_create_sensors */
    if (rv) { ... sysmon_envsys_destroy(sc->sc_sme); sc->sc_sme = NULL; }

mfii_aen_ld_update() then passes sc->sc_sme to sysmon_envsys_sensor_attach()
or _detach() unchecked, which would dereference NULL. The array is leaked
rather than freed, so there is no dangling pointer.

## 1.133 mfii: detach SCSI children before freeing: same-bug (part)

mfii_detach() calls config_detach_children() first. The attach unwind does
not, although mfii_rescan() has already attached the bus:

    intr_disestablish:
            pci_intr_disestablish(sc->sc_pc, sc->sc_ih);
    free_sgl:
            mfii_dmamem_free(sc, sc->sc_sgl);  ...

sc_ih also stays set, so a later mfii_detach() passes its `sc_ih == NULL`
test and would release everything again.

## 1.134 mfii: PREWRITE for the init request: same-bug

    bus_dmamap_sync(sc->sc_dmat, MFII_DMA_MAP(m),     /* initialise_firmware */
        0, sizeof(*iiq), BUS_DMASYNC_PREREAD);
    rv = mfii_mfa_poll(sc, ccb);
    ... BUS_DMASYNC_POSTREAD);

## 1.135 mfii: sync sense data and MFI frames: same-bug (part)

mfii_start_common() and mfii_done() sync the request, SGL and data maps only.
sc_mfi (the DCMD frame from mfii_do_mgmt()) is never synced, and
mfii_scsi_cmd_done() copies sense without a POSTREAD:

    memcpy(&xs->sense, ccb->ccb_sense, sizeof(xs->sense));

Only the event-wait frame, which lives in sense memory, is synced
(mfii_dcmd_sync()).

## 1.136 taskq: retain the queue through startup and exit: n/a

No taskq. workqueue(9) creates its threads synchronously with a fixed count,
and workqueue_exit() clears q_worker and signals under q_mutex.

## 1.137 uvm: dequeue before clearing the object: fixed-differently

uvm_pagefree() still clears uobject before dequeueing, but holds
pg->interlock across both:

    uvm_pagelock(pg);
    ... uvm_pageremove_object(pg->uobject, pg);
    ... uvm_pagedequeue(pg);
    uvm_pageunlock(pg);

The pagedaemon takes the interlock before reading the page's identity, and
uvmpd_trylockowner() returns NULL for an ownerless page. Lesson: that needs a
per-page lock we do not have. Reordering is the simpler fix for us.

## 1.138 uvm: do not fail page-table allocation on full swap: fixed-differently

No pmap_populate. After a failed pmap_enter() the fault gives up only if
nothing is reclaimable:

    if (!uvm_reclaimable()) return ENOMEM;       /* uvm_fault.c */
    uvm_wait("flt_pmfail1", ticket);

uvm_reclaimable() returns true with full or no swap while enough file pages
remain. Lesson: our patch leaves ports without pmap_populate on
uvm_swapisfull(); a reclaimability test would narrow the false kill there.
It does not replace pmap_populate.

## 1.141 vnd: detect a vnd backing device: n/a

NetBSD has no vnd-on-vnd restriction. VNDIOCSET requires a VREG file and
never compares it with the vnd driver.

## 1.144 vnd: keep the configuration during label ioctls: fixed-differently

There is no DIOCRLDINFO or DIOCGPDINFO re-read in vnd. The label is read in
vndopen() under vndlock(), and vnddoclear() takes the same lock and refuses a
unit with other partitions open (unless forced). vndgetdisklabel() returns
void and falls back to a default label. Lesson: nothing simpler for us.

Possible NetBSD bug (untested): DIOCSDINFO/DIOCWDINFO do not recheck
VNF_INITED or VNF_CLEARING after vndlock(), and vnddoclear() drops the lock
before vndclear().

## 1.145 nfs: reject incomplete server writes: same-bug

nfsrv_write() ignores uio_resid after VOP_WRITE() and replies with the
requested count:

    error = VOP_WRITE(vp, uiop, ioflags, cred);
    ... *tl++ = txdr_unsigned(retlen);     /* retlen = len from the request */

nfsrv_writegather() does not check it either.

## 1.151 nfs: hold the mount during file handle lookup: fixed-differently

No vfs_busy() in nfsrv_fhtovp(). nfsd holds the export table lock for the
whole request, and the unmount hook needs it as writer:

    netexport_rdlock();                  /* nfs_syscalls.c */
    error = (*(nfsrv3_procs[nd->nd_procnum]))(nd, slp, l, &mreq);
    netexport_rdunlock();

That keeps struct mount alive. Lesson: not simpler for us, and weaker: the
hook runs after VFS_UNMOUNT().

Possible NetBSD bug (untested, unsure): ffs_fhtovp() -> ffs_checkrange() reads
the filesystem's data before vcache_get() calls vfs_busy(), so an unmount may
be able to free it under nfsd.

## 1.156 nvme: finish DMA sync before resetting rings: same-bug

nvme_q_reset() clears both rings with no POSTREAD or POSTWRITE:

    memset(NVME_DMA_KVA(q->q_sq_dmamem), 0, NVME_DMA_LEN(q->q_sq_dmamem));
    memset(NVME_DMA_KVA(q->q_cq_dmamem), 0, NVME_DMA_LEN(q->q_cq_dmamem));

## 1.159 mpi: stop the controller before releasing failed attachment DMA: n/a

NetBSD drives this hardware with mpt(4), not mpi(4). mpt_pci_attach() frees
nothing when attach fails, so it cannot free DMA memory the IOC still uses:

    if (mpt_init(mpt, MPT_DB_INIT_HOST) != 0) {      /* mpt_pci_attach */
            /* Error message already printed. */
            return;
    }

The memory and the interrupt handler are leaked, and mpt_pci has no detach.

## 1.160 nvme: save the polling result before completion: fixed-differently

The completion gets the CQE as an argument, and nvme_poll() returns the flags
from its own stack copy, not from the ccb:

    flags = lemtoh16(&state.c.flags);                /* nvme_poll */
    return flags & ~NVME_CQE_PHASE;

The timeout problem that our fixup addresses is unfixed there, and their
comment says so ("Cross fingers and hope for best. XXX do controller reset?").
Possible NetBSD bug (untested): the timeout path calls
ccb->ccb_done (still nvme_poll_done) with a zeroed CQE, so the callback sees
success, and ccb_done stays nvme_poll_done while ccb_cookie is restored to
the caller's cookie. A late completion would treat that cookie as a
struct nvme_poll_state and call a function pointer read from it.

## 1.161 nvme: widen polling timeouts: n/a

nvme_poll() takes seconds, and every caller passes a constant (-1, 5, 10 or
60), so the int product cannot wrap:

    int maxloop = timo_sec * 1000000 / step;         /* nvme_poll */

Caller-supplied transfer timeouts never reach it.

## 1.162 ahci: report port initialization failures during resume: n/a

ahci_resume() has no per-port step that can fail. ahci_setup_port() only
writes the ring addresses, and ports are then reprobed as at attach. It does
ignore a failed controller reset:

    ahci_reset(sc);                                  /* ahci_resume */
    ahci_setup_ports(sc);
    ahci_reprobe_drives(sc);

Like our fixup, it never fails the resume of the rest of the tree
(ahci_pci_resume() always returns true).

## 1.170 ufs: release the parent when a rename source disappears: fixed-differently

There is no second source lookup. genfs_rename_enter() looks the source up
once with its directory locked and keeps the locks until
genfs_rename_exit(), so the name cannot disappear in between. Using their
design means replacing ufs_rename(), so it is not a simpler fix for us.

## 1.171 ufs: recheck the link source after locking it: fixed-differently

vn_lock() without LK_RETRY fails on a revoked vnode (genfs_deadlock()
returns ENOENT), and ufs_link() checks it:

    error = vn_lock(vp, LK_EXCLUSIVE);               /* ufs_link */
    if (error)
            goto out2;

Lesson: rejecting dead vnodes in the lock operation protects every caller.
Ours is the local check, which is the smaller change here.

## 1.172 uvm: drop the object lock while waiting for memory: fixed-same

uvn_findpage():

    rw_exit(uobj->vmobjlock);
    uvm_wait("uvnfp1", ticket);

## 1.174 uvm: keep failed vnode output dirty: same-bug (part)

genfs_do_putpages() marks pages clean before the write. On completion,
uvm_aio_aiodone_pages() redirties them only for swap or ENOMEM, on purpose:

    /* ... for all other write errors for non swap backed pages, we
       assume the error is permanent, thus the data in the page is lost. */
    if (swap || error == ENOMEM) {
            ...
            uvm_pagemarkdirty(pg, UVM_PAGE_STATUS_DIRTY);

A synchronous flush does return the error once, but the pages stay clean, so
a retry writes nothing.

## 1.175 uvm: lock the vnode for a concurrent page-in: n/a

NetBSD has no UVM_VNODE_VNISLOCKED flag or uvn_io(). genfs_getpages()
serializes against truncate with its own g_glock.

## 1.178 ext2fs: count indirect reads before submission: n/a

ext2fs_bmaparray() keeps no pending read count, only ru_inblock++.

## 1.179 uvm: count swap output once: fixed-same

getiobuf() does not count output, so uvm_swap_io() increments v_numoutput
once, and biodone2() decrements it.

Possible NetBSD bug (untested, latent): the synchronous write path calls
vwakeup() again after biowait(), although biodone2() already did, which
would drive v_numoutput negative (vwakeup() panics on that). The only
writer I found, the page daemon, is asynchronous.

## 1.180 vfs: restart the shutdown scan after writing a buffer: n/a

vfs_syncwait() does not walk the buffer list or write anything. It counts
vnodes with v_numoutput > 0 through vnode iterators.

## 1.182 sd: check for detach after waiting to close: fixed-differently

sdclose() is dk_close(), and forced detach runs the last close itself under
the same dk_openlock (disk_begindetach()), then revokes the vnodes before
destroying anything. A closer that waited for the lock finds SDF_DIRTY
already cleared, so it does not flush again. This is a different detach
framework, not a simpler fix for us.

Possible NetBSD bug (untested, unsure): disk_begindetach() leaves
dk_openmask set, so the close from vdevgone() runs sd_lastclose() a second
time, including scsipi_adapter_delref().

## 1.185 ufs: calculate quota file offsets with off_t: fixed-same

dq1get() and dq1sync() (ufs_quota1.c):

    auio.uio_offset = (off_t)id * sizeof (struct dqblk);

## 1.191 pstat: print a dash when no inode flags are displayed: same-bug

getflags() tests the whole word, not what it printed:

    if (flags == 0) {                                /* getflags */
            *p++ = '-';

ufs_flags[] omits some inode bits (for example IN_MODIFY), so an inode with
only those prints an empty field.

## 1.194 vfs: reference the covered vnode before releasing the root: fixed-same

getcwd_common() takes the reference first and returns ENOENT for NULL:

    vref(tvp);
    vput(lvp);

The ".." loop in vfs_lookup.c also does vref() before vrele(), without a NULL
check.

## 1.201 ufs: stop rename after a failed parent entry write: same-bug

ufs_gro_rename() disables the check and goes on to remove the source name:

    error = ufs_dirrewrite(VTOI(fvp), mastertemplate.dot_reclen, ...);
    #if 0           /* XXX This branch was not in ufs_rename! */
            if (error)
                    goto whymustithurtsomuch;
    #endif
    ...
    error = ufs_dirremove(fdvp, fulr, VTOI(fvp), fcnp->cn_flags, 0);

The later assignment also overwrites the error.

## 1.202 unveil: retain the root during a cover lookup: n/a

NetBSD has no unveil.

## 1.204 nfs: initialize uio offsets for mbuf copies: n/a

There is no nfsm_buftombuf() or nfsm_strtombuf() building a local uio.
nfsm_strtmbuf() copies with memcpy().

## 1.205 ypconnect: reject incomplete binding records: n/a

NetBSD has no ypconnect system call.

## 1.206 ffs: check the inode range before releasing the buffer: fixed-same

ffs_checkrange() copies the field first:

    int32_t initediblk = ufs_rw32(cgp->cg_initediblk, needswap);
    brelse(bp, 0);
    if (cg * fs->fs_ipg + initediblk < ino) {

Gap in both (untested): inodes 0 .. cg_initediblk - 1 of a group are
initialized, so the test should be <=. Both NetBSD and our patched
ffs_checkrange() accept the first uninitialized inode number.

## 1.209 ffs: retain superblock changes after output errors: same-bug

ffs_sync() clears the flag before the write and does not restore it:

    if (fs->fs_fmod != 0) {
            fs->fs_fmod = 0;
            ...
            if ((error = ffs_cgupdate(ump, waitfor)))
                    allerror = error;

## 1.212 ffs: return fragment extension write errors: same-bug

ffs_balloc_ufs1() and ffs_balloc_ufs2() ignore the result:

    if (bpp && *bpp) {
            if (flags & B_SYNC)
                    bwrite(*bpp);
            else
                    bawrite(*bpp);
    }

## 1.214 ffs: keep failed clean transitions read-only: same-bug (part)

A read-only to read-only update writes nothing, and a remount to read-only
ends read-only. But clean-marker errors are dropped, in ffs_mount() and in
ffs_unmount():

    if (ffs_cgupdate(ump, MNT_WAIT) == 0 &&
        fs->fs_clean & FS_WASCLEAN) {
            ...
            (void) ffs_sbupdate(ump, MNT_WAIT);
    }

## 1.221 ahci: preserve the controller when core detach fails: n/a

ahcisata_fdt has no detach function (CFATTACH_DECL_NEW with NULL). The PCI
front end, ahci_pci_detach(), does return the ahci_detach() error.

## 1.225 vfs: reject negative vnode I/O lengths: same-bug

vn_rdwr() assigns the int length unchecked:

    aiov.iov_len = len;
    auio.uio_resid = len;

## 1.227 mpii: copy the device handle while the device is protected: fixed-same

mpii_scsipi_request() copies it under an explicit mutex:

    mutex_enter(&sc->sc_devs_mtx);
    if ((dev = sc->sc_devs[target]) == NULL) { ... }
    dev_handle = dev->dev_handle;
    mutex_exit(&sc->sc_devs_mtx);

## 1.230 ufs: serialize directory ancestry checks and updates: fixed-differently

A per-mount rename mutex is taken above the filesystem, before any vnode
lock, and held across the whole VOP_RENAME(), in do_sys_renameat() and in
nfsrv_rename():

    error = VFS_RENAMELOCK_ENTER(mp);    /* genfs_renamelock_enter */

Because they hold no vnode locks yet, they need no unlock/relock dance or
vfs_busy(). The cost is that all renames on a mount are serialized, and each
caller of VOP_RENAME() must take the lock. Worth considering for us: taking
it in the callers before the target lookup would be simpler than dropping
tdvp inside ufs_rename(), but changes more layers. Not checked: whether our
callers can hold it across namei safely.
