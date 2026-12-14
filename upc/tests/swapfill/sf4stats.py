#!/usr/bin/env python3
"""Round-4 swap-fill metrics normalised by hog work.
usage: sf4stats.py DIR RUN...
Reads vmlog4-RUN.csv, rss4-RUN.csv and hogpages4-RUN.txt ("HOGPAGES <epoch> <count>").
The hog-page window is from memhog's start to the epoch the sampler stopped
(swap 99% full, or memhog's end); vmlog deltas are first row to last row,
which is the same window to within about a second."""
import csv, sys
MB = 1 << 20
def main():
    d = sys.argv[1]
    for run in sys.argv[2:]:
        v = list(csv.DictReader(open(f"{d}/vmlog4-{run}.csv")))
        rl = open(f"{d}/rss4-{run}.csv").read().splitlines()
        note = [l for l in rl if l.startswith("#")]
        rows = [l.split(",") for l in rl[1:] if l and not l.startswith("#")]
        hp = [tuple(map(int, l.split()[1:3])) for l in open(f"{d}/hogpages4-{run}.txt") if l.strip()]
        cols = v[0].keys()
        sd, td = [c[:-7] for c in cols if c.endswith("_wbytes")][:2]
        f, l = v[0], v[-1]
        D = lambda k: int(l[k]) - int(f[k])
        tend = int(rows[-1][0])
        hpw = [c for e, c in hp if e <= tend]
        H = hpw[-1] if hpw else 0
        q = lambda a, b: f"{a/b:.4f}" if b else "n/a"
        swb, twb = D(sd + "_wbytes"), D(td + "_wbytes")
        print(f"{run}: {' '.join(note)}; {len(v)} rows ({float(l['t'])-float(f['t']):.0f} s); "
              f"hog pages touched {H} ({H*4096/MB:.0f} MB) to epoch {tend}, {hp[-1][1]} at hog exit")
        print(f"  swap wbytes {swb/MB:.0f} MB, test wbytes {twb/MB:.0f} MB; swap bytes per hog page "
              f"{q(swb, H)} ({q(swb, H*4096)} per hog byte)")
        print(f"  dpageins {D('pageins')} per hog page {q(D('pageins'), H)}; "
              f"dpgswapout/dpdfreed {D('pgswapout')}/{D('pdfreed')} = {q(D('pgswapout'), D('pdfreed'))}; "
              f"d(pgswapout - pdfreed) {D('pgswapout') - D('pdfreed')} per hog page "
              f"{q(D('pgswapout') - D('pdfreed'), H)}")
        fc = "filepages" if "filepages" in cols else "bufpages"
        print(f"  peak {fc} {max(int(r[fc]) for r in v)*4096/MB:.0f} MB; peak memhog rss "
              f"{max((int(r[1]) for r in rows if r[1]), default=0)/1024:.0f} MB"
              + (f"; dpdpolicyskips {D('pdpolicyskips')}, dpdrelaxed {D('pdrelaxed')}, dpdfilefreed {D('pdfilefreed')}"
                 if "pdpolicyskips" in cols else ""))
main()
