# UPC under KASAN: test tree (work in progress)

Base: openbsd master 455d0c2370c8 (2026-12-10 17:51 UTC, last commit at or
before cvs -D '2026-12-10 18:00:00 UTC'). UPC-complete.diff: 3285 hunks, no
rejects, no fuzz.

Kernels (amd64, KASAN = GENERIC + MULTIPROCESSOR + KASAN, -Og):
- C: base + KASAN delta (syzbot-kasan 8b8d9686d73 vs its upstream df682de40e5)
- B: base + UPC-complete.diff + KASAN delta, without option UPC
- A: B + option UPC
- AW: A built as KASAN_SYZKALLER (WITNESS, kcov)

The KASAN delta applied cleanly except sys/kern/vfs_biomem.c, merged by hand
(kasan-on-upc-vfs_biomem.diff: the buffer redzone hooks on UPC's buffer KVA
locking; kasan_enter_shad_multi() moved out from under the KVA mutexes since
it may sleep).

Gates (bin/kasan negtest = KASAN_TEST battery): logs/negtest-*.txt.

tests/: upcrun.py (runner), stage-image.py (headers and sources into the
private guest image), buildk.sh (kernel builds on home), suites/*.sh.
tests/progs/ (stress programs for plan items 3a-3g) comes in a later commit.
