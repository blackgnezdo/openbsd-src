# F1c: can forkmount see a stale cwd? (run only if F1b's AF0b/GF0b show stale=0)

F1's old-GF0 showed stale=0 over 420k forks, and AF0 panicked before it
could count anything. Until an old-order kernel shows stale>0, the
new-order stale=0 results say nothing. There are two possible reasons:

- (a) In the old order, a fork rarely sleeps between copying the cwd and
  the allprocess insertion. The sleeps there are sigactsinit's pool_get
  and uvmspace_fork's map lock, and neither happens often.
- (b) The detection misses it. UPC's lockless lookup (cache_fplookup)
  handles `stat(".")`, and nobody has checked what it returns for a cwd
  that is a covered vnode.

F1c separates the two:

- `forkmount.c` now has a second check. It creates DIR/COVERED before the
  first mount, and each child also runs `access("COVERED")`. A component
  lookup in the covered directory finds that file; the new root has none.
  The summary reports `stale=N (stat S marker M)`.
- `f1c-window-sleep-{old,new}.diff` is test-only and must never land. It
  adds a 2 ms `tsleep_nsec` right after `sigactsinit()` in `process_new()`,
  only for forks whose parent is named forkmount. In the old order this
  sleep lies inside the window, so every mount should find children in
  flight. In the new order it lies before fdcopy(), so the copy still
  happens after it.

Expect:

- old-AF0c and old-GF0c: stale>0.
  - If marker>0 and stat=0, the `stat(".")` check is blind. Then reason (b)
    explains F1/F1b, and the earlier stale=0 results carry no weight.
  - If both are >0, detection works and reason (a) holds.
  - If both are 0, something else is wrong. Report it.
- new-AF1c and new-GF1c: stale=0, other=0 and no KASAN, even with the
  forced sleep.

## Steps

Pull this commit; it updates tests/progs/forkmount.c, which F1b also uses.

    B=$(awk '{print $1}' ~/upck/kern/AO5/COMMIT)
    git checkout -b f1cnew $B
    patch -p1 < upc/forkdir/f1b-checkdirs-exiting.diff
    patch -p1 < upc/forkdir/f1b-kernlock-asserts.diff
    patch -p1 < upc/forkdir/f1c-window-sleep-new.diff
    git commit -am 'F1c: fix + asserts + test-only window sleep (never land)'
    git checkout -b f1cold $B
    patch -p1 < upc/forkdir/f1b-checkdirs-exiting.diff
    patch -p1 < upc/forkdir/f1-revert-order.diff
    patch -p1 < upc/forkdir/f1c-window-sleep-old.diff
    git commit -am 'F1c: fix + old order + test-only window sleep (never land)'
    tests/buildk.sh AF1c <f1cnew> $(awk '{print $2}' ~/upck/kern/AO5/COMMIT)
    tests/buildk.sh GF1c <f1cnew> $(awk '{print $2}' ~/upck/kern/GU5/COMMIT)
    tests/buildk.sh AF0c <f1cold> $(awk '{print $2}' ~/upck/kern/AO5/COMMIT)
    tests/buildk.sh GF0c <f1cold> $(awk '{print $2}' ~/upck/kern/GU5/COMMIT)
    tests/batch-F1c.sh

Both patch chains apply with no fuzz on 6e38c8c67. Each window diff was
generated on its own chain.
