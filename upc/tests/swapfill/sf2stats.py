#!/usr/bin/env python3
"""Round-2 swap-fill metrics from vmlog2-<run>.csv + rss2-<run>.csv.
usage: sf2stats.py [-r N] DIR RUN...  (-r 3 reads vmlog3-/rss3-; default 2) (pages are 4 KB; deltas are from the first row)."""
import csv, sys, re
MB = 1 << 20
R = "2"
def load(d, run):
    v = list(csv.DictReader(open(f"{d}/vmlog{R}-{run}.csv")))
    rl = open(f"{d}/rss{R}-{run}.csv").read().splitlines()
    rows = [l.split(",") for l in rl[1:] if l and not l.startswith("#")]
    note = [l for l in rl if l.startswith("#")]
    return v, rows, note
def main():
    global R
    a = sys.argv[1:]
    if a[0] == "-r":
        R, a = a[1], a[2:]
    d = a[0]
    for run in a[1:]:
        v, rows, note = load(d, run)
        if not v:
            print(f"{run}: no data"); continue
        cols = v[0].keys()
        sw = [c[:-7] for c in cols if c.endswith("_wbytes")]
        sd, td = sw[0], sw[1]
        f, l = v[0], v[-1]
        D = lambda r, k: int(r[k]) - int(f[k])
        # reference row: test disk has 768 MB written, else the last row
        ref, hit = l, False
        for r in v:
            if D(r, f"{td}_wbytes") >= 768 * MB:
                ref, hit = r, True; break
        el = float(ref["t"]) - float(f["t"])
        t0 = int(rows[0][0]) if rows else 0
        # vmlog starts ~1 s before memhog: rss row at epoch t0 + el - 1
        rss = None
        for e, kb, *_ in rows:
            if kb and int(e) - t0 <= el - 1:
                rss = int(kb)
        fc = "filepages" if "filepages" in cols else "bufpages"
        q = lambda a, b: f"{a/b:.3f}" if b else ("inf" if a else "n/a")
        peak = max(int(r["swpginuse"]) for r in v) * 4096 / MB
        print(f"{run}: disks swap={sd} test={td}; {' '.join(note) or 'no fill/end mark'}; "
              f"peak swpginuse {peak:.0f} MB; peak {fc} {max(int(r[fc]) for r in v)*4096/MB:.0f} MB; rows {len(v)} ({float(l['t'])-float(f['t']):.0f} s)")
        prss = max((int(kb) for e, kb, *_ in rows if kb), default=0)
        extra = ""
        if "pdpolicyskips" in cols:
            extra = f"; dpdpolicyskips {D(l,'pdpolicyskips')}, dpdrelaxed {D(l,'pdrelaxed')}, dpdfilefreed {D(l,'pdfilefreed')}"
        print(f"  peak memhog rss {prss/1024:.0f} MB, last {int(rows[-1][1] or 0)/1024 if rows else 0:.0f} MB{extra}")
        print(f"  whole run: swap wbytes {D(l, sd+'_wbytes')/MB:.0f} MB / test wbytes "
              f"{D(l, td+'_wbytes')/MB:.0f} MB = {q(D(l, sd+'_wbytes'), D(l, td+'_wbytes'))}")
        print(f"  whole run: dpgswapout {D(l,'pgswapout')} / dpdfreed {D(l,'pdfreed')} = "
              f"{q(D(l,'pgswapout'), D(l,'pdfreed'))}; dpageins {D(l,'pageins')} / dpgswapout = "
              f"{q(D(l,'pageins'), D(l,'pgswapout'))}; pgswapout/pdpageouts = "
              f"{D(l,'pgswapout')}/{D(l,'pdpageouts')} = {q(D(l,'pgswapout'), D(l,'pdpageouts'))}")
        tag = "test disk 768 MB written" if hit else "end (test disk <768 MB)"
        print(f"  at {tag}, +{el:.0f} s: swpginuse {int(ref['swpginuse'])*4096/MB:.0f} MB, " +
              (f"filepages {int(ref['filepages'])*4096/MB:.0f} MB, " if fc == "filepages" else "")
              + f"bufpages {int(ref['bufpages'])*4096/MB:.0f} MB, "
              f"memhog rss {rss/1024 if rss else float('nan'):.0f} MB; swap wbytes "
              f"{D(ref, sd+'_wbytes')/MB:.0f} / test wbytes {D(ref, td+'_wbytes')/MB:.0f} MB = "
              f"{q(D(ref, sd+'_wbytes'), D(ref, td+'_wbytes'))}; dpgswapout/dpdfreed "
              f"{q(D(ref,'pgswapout'), D(ref,'pdfreed'))}; dpageins/dpgswapout "
              f"{q(D(ref,'pageins'), D(ref,'pgswapout'))}; pgswapout/pdpageouts "
              f"{q(D(ref,'pgswapout'), D(ref,'pdpageouts'))}")
main()
