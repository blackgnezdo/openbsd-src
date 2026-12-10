#!/usr/bin/env python3
# make mutant override dirs: /home/user/scratch/wp/mutants/<name>/ holding a
# modified copy of the PATCHED uvm_vnode.c or ffs_vnops.c (+ links to the
# other patched files).  usage: mkmut.py
import os, sys
FIX = os.environ.get('FIXSYS', '/home/user/scratch/fix/sys')   # a tree with fix.diff applied (mkdirs.sh: OUTDIR/src/sys)
OUT = os.environ.get('MUTOUT', '/home/user/scratch/wp/mutants')
files = {'uvm_vnode.c': FIX+'/uvm/uvm_vnode.c', 'uvm_vnode.h': FIX+'/uvm/uvm_vnode.h',
         'ffs_vnops.c': FIX+'/ufs/ffs/ffs_vnops.c', 'vnode.h': FIX+'/sys/vnode.h'}
M = {}
# (file, old, new) ; old must occur exactly once
M['p1_nobusy'] = ('uvm_vnode.c',
  '(pp->pg_flags & (PG_BUSY|PG_CLEAN)) != PG_CLEAN ||', '(pp->pg_flags & PG_CLEAN) != PG_CLEAN ||')
M['p1_noclean'] = ('uvm_vnode.c',
  '(pp->pg_flags & (PG_BUSY|PG_CLEAN)) != PG_CLEAN ||', '(pp->pg_flags & PG_BUSY) != 0 ||')
M['p1_nowire'] = ('uvm_vnode.c',
  '''(PG_BUSY|PG_CLEAN)) != PG_CLEAN ||
		    pp->wire_count != 0)''', '''(PG_BUSY|PG_CLEAN)) != PG_CLEAN)''')
M['p1_nomod'] = ('uvm_vnode.c',
  '''		if (pmap_is_modified(pp)) {
			atomic_clearbits_int(&pp->pg_flags, PG_CLEAN);
			continue;
		}
''', '')
M['p1_noprotect'] = ('uvm_vnode.c',
  '		pmap_page_protect(pp, PROT_NONE);\n		if (pmap_is_modified(pp)) {', '		if (pmap_is_modified(pp)) {')
M['p1_nodequeue'] = ('uvm_vnode.c',
  '''		if (pp->pg_flags & (PQ_ACTIVE|PQ_INACTIVE))
			uvm_pagedequeue(pp);
		uvm_pagefree(pp);''', '''		uvm_pagefree(pp);''')
M['p1_nolockq'] = ('uvm_vnode.c',
  '''	uvm_lock_pageq();
	for (off = trunc_page(start);''', '''	for (off = trunc_page(start);''')
M['p1_notrunc'] = ('uvm_vnode.c', 'for (off = trunc_page(start); off < stop;', 'for (off = start; off < stop;')
M['p1_lengate'] = ('uvm_vnode.c', '		if (len > 0)\n			uvn_free_clean', '		if (len >= 0)\n			uvn_free_clean')
M['p1_stopshort'] = ('uvm_vnode.c', 'off < stop; off += PAGE_SIZE) {\n		if ((pp = uvm_pagelookup', 'off + PAGE_SIZE < stop; off += PAGE_SIZE) {\n		if ((pp = uvm_pagelookup')
M['p2_len_m1'] = ('ffs_vnops.c',
  '(void)uvm_vnp_uncache_range(vp, uio->uio_offset, xfersize);', '(void)uvm_vnp_uncache_range(vp, uio->uio_offset, xfersize - 1);')
M['p3_late'] = ('ffs_vnops.c', None, None)
M['p3_nomemset'] = ('ffs_vnops.c',
  '''		if (error != 0 && !(flags & B_CLRBUF))
			memset(bp->b_data + blkoffset, 0, xfersize);
''', '')
M['p4_wait'] = ('uvm_vnode.c',
  '''		if ((pp = uvm_pagelookup(uobj, off)) == NULL)
			continue;
		if ((pp->pg_flags & (PG_BUSY|PG_CLEAN)) != PG_CLEAN ||''',
  '''		if ((pp = uvm_pagelookup(uobj, off)) == NULL)
			continue;
		if ((pp->pg_flags & (PG_BUSY|PG_CLEAN)) == (PG_BUSY|PG_CLEAN) &&
		    pp->wire_count == 0) {
			/* a pagein in flight: wait for it, look again */
			uvm_unlock_pageq();
			uvm_pagewait(pp, uobj->vmobjlock, "uvnfc");
			rw_enter(uobj->vmobjlock, RW_WRITE);
			uvm_lock_pageq();
			off -= PAGE_SIZE;
			continue;
		}
		if ((pp->pg_flags & (PG_BUSY|PG_CLEAN)) != PG_CLEAN ||''')
if __name__ == '__main__':
    names = sys.argv[1:] or sorted(M)
    for n in names:
        f, old, new = M[n]
        d = os.path.join(OUT, n)
        if n == 'p3_late':
            src = open(files[f]).read()
            a = '\t\t(void)uvm_vnp_uncache_range(vp, uio->uio_offset, xfersize);\n'
            b = '\t\terror = uiomove(bp->b_data + blkoffset, xfersize, uio);\n'
            assert src.count(a) == 1 and src.count(b) == 2
            i = src.index(a)
            src = src[:i] + src[i:].replace(a, '', 1).replace(b, '\t\t{\n\t\t\toff_t uoff_ = uio->uio_offset;\n\t\t\terror = uiomove(bp->b_data + blkoffset, xfersize, uio);\n\t\t\t(void)uvm_vnp_uncache_range(vp, uoff_, xfersize);\n\t\t}\n', 1)
            os.makedirs(d, exist_ok=True)
            for b_, p in files.items():
                dst = os.path.join(d, b_)
                if os.path.lexists(dst): os.remove(dst)
                if b_ != f: os.symlink(p, dst)
            open(os.path.join(d, f), 'w').write(src)
            print('made', n); continue
        os.makedirs(d, exist_ok=True)
        for b, p in files.items():
            dst = os.path.join(d, b)
            if os.path.lexists(dst): os.remove(dst)
            if b != f: os.symlink(p, dst)
        s = open(files[f]).read()
        assert s.count(old) == 1, (n, s.count(old))
        open(os.path.join(d, f), 'w').write(s.replace(old, new))
        print('made', n)
