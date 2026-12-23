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
