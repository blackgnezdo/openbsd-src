# Review pass for upc-min series1 (instructions for review agents)

Tree: /home/user/openbsd-src, branch claude/project-thread-5ho3vv. It is
upstream OpenBSD master 409832006bc with every series1 patch applied, one
commit per patch. The patches themselves are in upc/min/series1/<id>-*.diff.
To see the code before a patch: `git show <commit>^:<path>`; the commit of
each patch is column 8 of upc/min/status.tsv.

Do not run git commands that change anything (no commit, checkout, stash,
reset). Do not edit any file except your own review notes. Do not edit
upc/min/status.tsv.

For each patch id you are given, read the diff and enough of the
surrounding kernel code to answer the questions below, then write
upc/min/review/<id>.md in exactly this form:

    id: <id>
    title: <first line of the diff header>
    bug: <2-5 sentences: the failure on the unpatched stock kernel, the
         path that reaches it, and what the user would see (panic, UAF,
         leak, wrong error, data loss, hang)>
    stock_reachable: yes|no|unclear - <one line why; "no" if it needs UPC
         or another series1 patch to happen>
    depends_on: <other series1 ids this needs to be correct, or none>
    fix_correct: yes|concern - <one line; for concern, say exactly what>
    cbmc: candidate|no - <for candidate: the function(s) to model, the
         property (assertion) that fails before and holds after, and the
         closest existing target under regress/sys/cbmc to copy; for no:
         why (hardware timing, needs real device, pure accounting with no
         checkable property, etc.)>
    vm: yes|no - <for yes: a concrete test on an amd64 qemu VM (what to
         run, what shows the bug before and its absence after); qemu has
         virtio, ahci, nvme, but not mfii/mpii/mpi/xbf hardware>
    notes: <anything else a reviewer upstream would ask, or "-">

Be concrete and cite file:line in the patched tree. Say "unclear" rather
than guess. Keep each note under 40 lines. When done, reply with one line
per id: `<id> stock_reachable=<..> cbmc=<..> vm=<..> fix_correct=<..>`.
