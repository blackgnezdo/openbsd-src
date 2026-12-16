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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#define __CPROVER_assert(c,m) do{ if(!(c)){ printf("VIOLATED: %s\n", m); exit(1);} }while(0)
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

struct th { int pc, round, cur, newdio, idle, tries, lastcause; };
#ifndef NOMEM_BUDGET
#define NOMEM_BUDGET 1
#endif
#ifndef MROUNDS
#define MROUNDS 2
#endif
enum { C_NONE, C_NOMEM, C_MAPLOCK };
static int map_owner = -1, nomem_used;
#ifdef PAGING
#define IS_PAGING(t) ((t) == 0)
#else
#define IS_PAGING(t) 0
#endif
static struct th T[NT + 2];	/* T[NT] is the cleanup actor */
static int clist[MAXD], nclist;

static int choice;  /* nondet: set by explorer */
static int nondet_int(void){ return choice; }
static void ck_live(int d) { __CPROVER_assert(d >= 0 && !D[d].freed, "no use after free"); }

/* returns 1 if the actor made progress */
static int step(int t)
{
	struct th *s = &T[t];
	if (t == NT + 1) {		/* kernel_map lock holder (km_alloc/uvm_map by any thread) */
		switch (s->pc) {
		case 0: if (map_owner != -1) return 0; map_owner = t; s->pc = 1; return 1;
		case 1:
#ifdef MAP_WAITS_DIO
			/* the claim to confirm is false: holder waits for a DIO lock */
			if (nd == 0 || D[0].freed || D[0].mtx_owner != -1) return 0;
#endif
			map_owner = -1; s->pc = (++s->round < MROUNDS) ? 0 : DONE; return 1;
		}
		return 0;
	}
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
				__CPROVER_assert(D[d].failed == 0, "P3: failed DIO never freed (skipped by cleanup)");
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
		if (!D[d].data) {		/* hammer2_io_alloc_pages -> uvm_pc_backing_alloc[_flags] */
			int paging = IS_PAGING(t), fail = 0, cause = C_NONE;
#ifdef MUT_TRYLOCK
			int waitva = 0;			/* today's code: kd_trylock everywhere */
#else
			int waitva = !paging;		/* fix A: WAITVA, ignored in paging threads */
#endif
			if (waitva) {
				if (map_owner != -1) return 0;	/* kd_nowait sleeps on the map lock */
			} else if (map_owner != -1) { fail = 1; cause = C_MAPLOCK; }
			if (!fail && nondet_int() && nomem_used < NOMEM_BUDGET) { nomem_used++; fail = 1; cause = C_NOMEM; }
			if (fail) {
				s->lastcause = cause;
				if (++s->tries < 2) return 1;	/* hammer2_io_load retries once */
				D[d].failed = 1;		/* DIO fails, error latched on the DIO */
				if (!paging)
					__CPROVER_assert(cause == C_NOMEM, "P1: load failure in a non-paging thread implies real nomem");
				s->tries = 0;
				s->pc = A_UNLOCK; return 1;
			}
			D[d].data = 1;
		}
		s->tries = 0;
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


struct snap { struct dio D[MAXD]; int nd, spin_owner, iofree_count, iohash_lock_owner; struct th T[NT+2]; int clist[MAXD], nclist, map_owner, nomem_used; };
static void save(struct snap *s){ memcpy(s->D,D,sizeof D); s->nd=nd; s->spin_owner=spin_owner; s->iofree_count=iofree_count; s->iohash_lock_owner=iohash_lock_owner; memcpy(s->T,T,sizeof T); memcpy(s->clist,clist,sizeof clist); s->nclist=nclist; s->map_owner=map_owner; s->nomem_used=nomem_used; }
static void load(struct snap *s){ memcpy(D,s->D,sizeof D); nd=s->nd; spin_owner=s->spin_owner; iofree_count=s->iofree_count; iohash_lock_owner=s->iohash_lock_owner; memcpy(T,s->T,sizeof T); memcpy(clist,s->clist,sizeof clist); nclist=s->nclist; map_owner=s->map_owner; nomem_used=s->nomem_used; }
#define HS (1<<24)
static uint64_t *seen;
static uint64_t hsnap(struct snap *s){ uint64_t h=1469598103934665603ULL; unsigned char *p=(unsigned char*)s; for(size_t i=0;i<sizeof *s;i++){h^=p[i];h*=1099511628211ULL;} return h|1; }
static long states, terminal;
static void dfs(int depth)
{
	struct snap s0; save(&s0);
	uint64_t h = hsnap(&s0); size_t k = h & (HS-1);
	while (seen[k]) { if (seen[k]==h) return; k=(k+1)&(HS-1); }
	seen[k]=h; states++;
	int progressed = 0;
	for (int t = 0; t <= NT + 1; t++) {
		for (int c = 0; c < 2; c++) {
			load(&s0); choice = c;
			if (t == NT && T[NT].pc >= 2) continue;   /* cleanup actor: one full run per pass */
			if (c == 1 && !(t < NT && T[t].pc == A_LOAD)) continue;
			if (t == NT + 1 && T[t].pc == DONE) continue;
			if (step(t)) { progressed = 1; invariants(0); dfs(depth+1); }
		}
	}
	load(&s0);
	if (!progressed) {
		terminal++;
		for (int t = 0; t < NT; t++)
			__CPROVER_assert(T[t].pc == DONE, "P2: deadlock: thread blocked forever");
		__CPROVER_assert(T[NT+1].pc == DONE, "P2: deadlock: map-lock holder blocked forever");
		if (T[NT].pc == 0 || T[NT].pc == 2) invariants(1);
	}
}
int main(void)
{
	seen = calloc(HS, sizeof *seen);
	for (int t = 0; t <= NT + 1; t++) { T[t].newdio = -1; T[t].cur = -1; }
	for (int i = 0; i < MAXD; i++) D[i].mtx_owner = -1;
	dfs(0);
	printf("EXPLORED %ld states, %ld terminal: no violation\n", states, terminal);
	return 0;
}
