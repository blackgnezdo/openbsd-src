# upc-min series1: per-patch status

`status.tsv` has one row per series1 patch from upc-min.tgz (ORDER order),
plus our own additions (`x.N`). Update the row in the same commit as the work.

Board: BOARD.md, generated from this file by `python3 upc/min/mkboard.py`; rerun it after every status.tsv change.
Base: upstream openbsd/src master 409832006bc (2026-12-18), fetched from github.com/openbsd/src; merged up to 95f59ea3d01 (2026-12-26).
Each applied patch is one commit on this branch, message taken from the diff header.

Columns:
- `id`, `area`, `slug`: from the diff file name.
- `depends`: series1 patch that must come first (`-` = applies alone to the base).
  No series1 patch touches a file that series0 touches.
- `in_upc_complete`: `yes` if UPC-complete (fb0d995ff) already contains the change.
- `stock_reachable`: yes|no|unclear, from the review note (upc/min/review/<id>.md).
- `fix_correct`: yes|concern, from the review note; concern = read the note.
- `cbmc`: `candidate` / `no` after review; later the target and result, e.g. `ffs/foo VERIFIED`.
- `vm`: `yes` / `no` after review (test idea in the note); later the result.
- `commit`: commit on this branch.
- `applies`: against the current upstream base (95f59ea3d01): `yes` alone, `after <id>` (needs that patch first; `(context)` = only diff context overlaps), `re-cut <hash>`, `series0`, `-` (upstream).
- `state`: one of
  - `new`: not applied yet
  - `blocked`: cannot apply or build; reason in `depends`/notes
  - `applied`: committed here, nothing checked yet
  - `reviewed`: we read it and agree it fixes a stock bug
  - `cbmc-ok`: CBMC target VERIFIED on the patch and VIOLATED on the pre-patch file (upc/min/cbmc/<id>.md)
  - `cbmc-finding`: the CBMC target shows the patch itself is wrong
  - `needs-fix`: the patch is wrong by reading (see the review note)
  - `fixed`: a finding was fixed by a fixup commit on this branch (commit column);
    the corrected diff is in upc/min/series1-fixed/
  - `vm-queued` / `vm-pass` / `vm-fail`
  - `ready`: can be sent on its own
  - `sent`: mailed (date in `hackers_sent`)
  - `committed`: in upstream (commit column names the upstream commit)
  - `superseded`: upstream fixed the same bug differently; ours dropped
- `hackers_sent`: UTC date and time of Greg's first mail about the patch to hackers@ (from his sent mail), `-` if not sent.
- `files`: files the patch touches.

Review notes: upc/min/review/<id>.md, written by Sonnet agents from AGENTS-review.md (reading only, nothing run).
- `important`: `chris-2026-12-19: <reason>` for patches Chris named in his hackers@ mail "core fixes from upc series0/series1" (2026-12-19 21:36 -0800) as close to critical areas, `-` otherwise. Series0 rows he named were added with state `new` (series0 is not on this branch). Not in upc-min.tgz, so no row: 0.79a 0.54a 0.53a 0.56a 0.100 1.88a-g 1.231 (Chris's numbering is newer than the tarball).
- `netbsd`: how NetBSD trunk (2026-12-23) handles the same bug, from reading the code: `same-bug`, `fixed-same`, `fixed-differently`, `n/a`. Details in netbsd.md.
- `netbsd_note`: the key fact in one line.
- `netbsd_link`: NetBSD commit that added the fix (GitHub mirror), with date, author and subject, where easy to find; `-` otherwise. Picked by git log -S/blame, not reviewed in depth.
