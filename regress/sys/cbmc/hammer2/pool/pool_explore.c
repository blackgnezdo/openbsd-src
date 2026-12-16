/* Exhaustive interleaving search: HAMMER2 staging pool (hammer2_vnops.c:823-984).
 * Actors follow hammer2_upc_io: get(slot) -> upc_lock (rw: pageout writer ex, page-in reader shared)
 * -> I/O -> unlock -> put(slot). get(): reclaim workers scan slots from 0, others from 1.
 * Slots: NS (real: 6). Actors: NR reclaim writers (ex), NW non-reclaim readers (shared),
 * NX non-reclaim ex writers.
 * DEP=1: a reclaim worker's I/O (inside upc_lock) needs memory that only another reclaim worker's
 * completed pageout releases ("R1 needs R2"), modelling exhaustion of the pagedaemon reserve.
 * Property: every actor eventually completes (no state where all unfinished actors are blocked).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#ifndef NS
#define NS 3
#endif
#ifndef NR
#define NR 1
#endif
#ifndef NW
#define NW 2
#endif
#ifndef NX
#define NX 0
#endif
#ifndef DEP
#define DEP 0
#endif
#ifndef SLOT0_RESERVED
#define SLOT0_RESERVED 1
#endif
#define NA (NR + NW + NX)
enum { GET, LOCK, IO, UNLOCK_PUT, DONE };
struct st { int pc[NA]; int slot[NA]; int busy; int rw_ex[2]; int rw_sh[2]; int mem; int done_reclaim; };
static struct st S;
static int is_reclaim(int a) { return a < NR; }
static int lk(int a) { return (a >= 1 && a < NR) ? 1 : 0; }  /* R1.. pageout another inode */
static int is_ex(int a) { return a < NR || a >= NR + NW; }
static int step(int a)
{
	switch (S.pc[a]) {
	case GET: {
		int first = (SLOT0_RESERVED && !is_reclaim(a)) ? 1 : 0;
		for (int i = first; i < NS; i++) if (!(S.busy & (1 << i))) {
			S.busy |= 1 << i; S.slot[a] = i; S.pc[a] = LOCK; return 1;
		}
		return 0; }		/* msleep h2block */
	case LOCK:
		if (is_ex(a)) { if (S.rw_ex[lk(a)] || S.rw_sh[lk(a)]) return 0; S.rw_ex[lk(a)] = 1; }
		else { if (S.rw_ex[lk(a)]) return 0; S.rw_sh[lk(a)]++; }
		S.pc[a] = IO; return 1;
	case IO:
		if (DEP && a == 0) {		/* reclaim worker 0 needs memory that only another reclaim worker frees */
			if (S.mem == 0) return 0;
			S.mem--;
		}
		S.pc[a] = UNLOCK_PUT; return 1;
	case UNLOCK_PUT:
		if (is_ex(a)) S.rw_ex[lk(a)] = 0; else S.rw_sh[lk(a)]--;
		S.busy &= ~(1 << S.slot[a]);
		if (is_reclaim(a) && a != 0) S.mem++;	/* other reclaim workers' completed pageouts free memory */
		S.pc[a] = DONE; return 1;
	}
	return 0;
}
#define HS (1<<22)
static uint64_t *seen; static long states, term;
static void dfs(void)
{
	uint64_t h = 1469598103934665603ULL; unsigned char *p = (unsigned char *)&S;
	for (size_t i = 0; i < sizeof S; i++) { h ^= p[i]; h *= 1099511628211ULL; } h |= 1;
	size_t k = h & (HS - 1);
	while (seen[k]) { if (seen[k] == h) return; k = (k + 1) & (HS - 1); }
	seen[k] = h; states++;
	struct st s0 = S; int any = 0;
	for (int a = 0; a < NA; a++) { S = s0; if (step(a)) { any = 1; dfs(); } }
	S = s0;
	if (!any) {
		term++;
		for (int a = 0; a < NA; a++) if (S.pc[a] != DONE) {
			printf("DEADLOCK: actor %d (%s) stuck at pc %d; busy=%x ex=%d/%d mem=%d\n", a,
			    is_reclaim(a) ? "reclaim" : "other", S.pc[a], S.busy, S.rw_ex[0], S.rw_ex[1], S.mem);
			exit(1);
		}
	}
}
int main(void)
{
	seen = calloc(HS, sizeof *seen); S.mem = 0;
	dfs(); printf("EXPLORED %ld states, %ld terminal: all actors complete in every schedule\n", states, term);
	return 0;
}
