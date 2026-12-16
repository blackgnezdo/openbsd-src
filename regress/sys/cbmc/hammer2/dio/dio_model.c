/* CBMC model: HAMMER2 DIO lifecycle (hammer2_io.c: hammer2_io_alloc,
 * hammer2_io_putblk, hammer2_io_hash_cleanup, hammer2_io_free), one hash
 * bucket, one pbase. Sequentially consistent interleaving: every shared
 * access group between lock operations of the original is a step (one step
 * per line of the original that touches shared state). Lock hold intervals
 * follow the source: spin = hash->spin, mtx = dio->lock (sleeping).
 *
 *  alloc  (io.c:110-170):  A_SPIN A_FIND [A_NEW A_SPIN...] A_LOCK A_LOAD A_UNLOCK
 *  putblk (io.c:370-415):  P_MTX P_SPIN P_CHK [P_TEAR P_SPIN2] P_DEC P_REL P_CLEAN
 *  cleanup(io.c:480-505):  C_SPIN scan C_FREE
 *
 * Properties checked at each step and at the end:
 *   - no access to a freed DIO; free only with refs==0, data==NULL, unlocked
 *   - refs never underflows; iofree_count >= 0
 *   - at quiescence iofree_count == number of refs==0 DIOs in the hash
 *   - a DIO is idle (refs==0) => data==NULL (no pages held while idle)
 * MUT_* macros inject bugs that the properties must catch. */
#include <stddef.h>
#ifndef NT
#define NT 2		/* alloc/putblk threads */
#endif
#ifndef ROUNDS
#define ROUNDS 1
#endif
#ifndef STEPS
#define STEPS 40
#endif
#define MAXD 5
#ifndef CLEANS
#define CLEANS 3
#endif

enum { A_SPIN, A_FIND, A_NEW, A_LOCK, A_LOAD, A_UNLOCK, P_MTX, P_SPIN, P_CHK, P_TEAR,
       P_SPIN2, P_DEC, P_REL, P_CLEAN, DONE };

struct dio { int live, freed, inhash, refs, data, failed, mtx_owner; };
static struct dio D[MAXD];
static int nd;			/* allocated objects */
static int spin_owner = -1;	/* actor id or -1 */
static int iofree_count;
static int iohash_lock_owner = -1;

struct th { int pc, round, cur, newdio, idle; };
static struct th T[NT + 1];	/* T[NT] is the cleanup actor */
static int clist[MAXD], nclist;

static int nondet_int(void);
static void ck_live(int d) { __CPROVER_assert(d >= 0 && !D[d].freed, "no use after free"); }

/* returns 1 if the actor made progress */
static int step(int t)
{
	struct th *s = &T[t];
	int d;
	if (t == NT) {		/* cleanup actor: C_SPIN scan, free */
		switch (s->pc) {
		case 0:		/* take iohash_lock (try) then spin */
			if (spin_owner != -1) return 0;
			spin_owner = t;
			for (d = 0; d < nd; d++) {
				if (!D[d].inhash) continue;
				if (
#ifndef MUT_CLEANREFS
 D[d].refs ||
#endif
 D[d].failed) continue;
				D[d].inhash = 0; clist[nclist++] = d;
				iofree_count--;
			}
			spin_owner = -1;	/* unex */
			s->pc = 1; return 1;
		case 1:		/* hammer2_io_free of each, outside the spin */
			while (nclist) {
				d = clist[--nclist];
				ck_live(d);
				__CPROVER_assert(D[d].refs == 0 && D[d].data == 0 && D[d].mtx_owner == -1,
				    "free only idle, unlocked, page-less DIO");
				D[d].freed = 1;
			}
			s->pc = (++s->round < CLEANS) ? 0 : 2; return 1;
		}
		return 0;
	}
	switch (s->pc) {
	case A_SPIN:
		if (spin_owner != -1) return 0;
		spin_owner = t; s->pc = A_FIND; return 1;
	case A_FIND:
		d = -1;
		for (int i = 0; i < nd; i++) if (D[i].inhash) d = i;
		if (d < 0 && s->newdio >= 0) {
			d = s->newdio; s->newdio = -1; D[d].inhash = 1;
			/* new: skips the iofree adjustment */
		} else if (d < 0) {
			spin_owner = -1; s->pc = A_NEW; return 1;
		} else if (D[d].refs == 0) {
#ifndef MUT_NOCOUNT
			iofree_count--;
#endif
		}
		D[d].refs++;
		s->cur = d;
		spin_owner = -1;
		if (s->newdio >= 0) { D[s->newdio].freed = 1; s->newdio = -1; }
		s->pc = A_LOCK; return 1;
	case A_NEW:		/* hmalloc newdio (can sleep: not under spin) */
		d = -1;
		for (int i = 0; i < nd; i++) if (D[i].freed) { d = i; break; }
		if (d >= 0) { D[d] = (struct dio){ 0 }; /* reuse of freed memory */ }
		else { if (nd >= MAXD) return 0; d = nd++; }
		D[d].live = 1; D[d].mtx_owner = -1;
		s->newdio = d; s->pc = A_SPIN; return 1;
	case A_LOCK:
		d = s->cur; ck_live(d);
		if (D[d].mtx_owner != -1) return 0;
		D[d].mtx_owner = t; s->pc = A_LOAD; return 1;
	case A_LOAD:
		d = s->cur; ck_live(d);
		__CPROVER_assert(D[d].refs >= 1, "ref held while loading");
		if (!D[d].data) D[d].data = 1;		/* io_load: pages held */
		if (nondet_int()) D[d].failed = 1;	/* I/O error left on the DIO */
		s->pc = A_UNLOCK; return 1;
	case A_UNLOCK:
		d = s->cur; D[d].mtx_owner = -1; s->pc = P_MTX; return 1;
	case P_MTX:
		d = s->cur; ck_live(d);
		if (D[d].mtx_owner != -1) return 0;
		D[d].mtx_owner = t; s->pc = P_SPIN; return 1;
	case P_SPIN:
		if (spin_owner != -1) return 0;
		spin_owner = t; s->pc = P_CHK; return 1;
	case P_CHK:
		d = s->cur; ck_live(d);
		__CPROVER_assert(D[d].refs > 0, "putblk refs > 0");
		if (D[d].refs == 1) {
			spin_owner = -1; s->pc = P_TEAR;
		} else s->pc = P_DEC;
		return 1;
	case P_TEAR:
		d = s->cur; ck_live(d);
		if (D[d].data) D[d].data = 0;		/* uvm_pc_backing_drop */
		s->pc = P_SPIN2; return 1;
	case P_SPIN2:
		if (spin_owner != -1) return 0;
		spin_owner = t; s->pc = P_DEC; return 1;
	case P_DEC:
		d = s->cur; ck_live(d);
		D[d].refs--;
		s->idle = D[d].refs == 0;
		if (s->idle) iofree_count++;
		D[d].mtx_owner = -1;
		s->pc = P_REL; return 1;
	case P_REL:
		spin_owner = -1;
		s->round++;
		s->pc = (s->round < ROUNDS) ? A_SPIN : DONE; return 1;
	}
	return 0;
}

static void invariants(int quiescent)
{
	int n = 0;
	__CPROVER_assert(iofree_count >= 0, "iofree_count non-negative");
	for (int i = 0; i < nd; i++) {
		__CPROVER_assert(D[i].refs >= 0, "refs non-negative");
		if (D[i].freed) { __CPROVER_assert(!D[i].inhash, "freed DIO not in hash"); continue; }
		if (D[i].inhash && D[i].refs == 0) n++;
		if (spin_owner == -1 && D[i].inhash && D[i].refs == 0)
			__CPROVER_assert(D[i].data == 0, "idle DIO holds no pages");
	}
	if (quiescent && spin_owner == -1)
		__CPROVER_assert(iofree_count == n, "iofree_count == idle DIOs in hash");
}

int main(void)
{
	for (int t = 0; t <= NT; t++) { T[t].newdio = -1; T[t].cur = -1; }
	for (int i = 0; i < MAXD; i++) D[i].mtx_owner = -1;
	for (int k = 0; k < STEPS; k++) {
		int t = nondet_int();
		__CPROVER_assume(t >= 0 && t <= NT);
		step(t);
		invariants(0);
	}
	/* quiescence: let every thread finish, then require the counters balance */
	int all = 1;
	for (int t = 0; t < NT; t++) if (T[t].pc != DONE) all = 0;
	if (all) {
		/* cleanup actor must not be mid-run */
		if (T[NT].pc == 0 || T[NT].pc == 2) invariants(1);
	}
	return 0;
}
