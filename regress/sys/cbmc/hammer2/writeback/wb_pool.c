/* Exhaustive interleaving search: HAMMER2 writeback under page shortage, fix B
 * (k3-backing-pagereserve.diff + k3-h2-enomem-retry.diff, a59a0cc99).
 * Units: pages.  One DIO = COUNT pages (16).  RK = reserve_kernel (64), RPD = reserve_pagedaemon.
 * uvm_pmr_getpages rule (K3 spec): without USERESERVE fail iff free <= RK + count;
 * non-paging with USERESERVE fail iff free <= RPD + count; paging with USERESERVE fail iff free < count.
 * KP paging threads, KO ordinary threads, each writes back one dirty block and needs D DIOs
 * (data + indirect/freemap CoW) before the device write; DIOs are released after the write.
 * An environment actor takes ENVTAKE pages once (memhog).
 *   MODE_TODAY: ENOMEM is latched: write_error=1, UPC cleans the pages (block clean, not written).
 *   MODE_FIXB : PAGERESERVE for paging threads; ENOMEM -> EAGAIN, no latch, block stays dirty; retry R times.
 * Properties:  P4a no latch if every failure is an allocation failure;
 *              P4b block never clean without a device write;
 *              P4c rule check (paging with reserve succeeds iff free >= count; ordinary unchanged);
 *              P4d reserve not exhausted: a paging allocation with the reserve never fails.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#ifndef KP
#define KP 1
#endif
#ifndef KO
#define KO 0
#endif
#ifndef D
#define D 1
#endif
#ifndef F0
#define F0 65
#endif
#ifndef RK
#define RK 64
#endif
#ifndef RPD
#define RPD 16
#endif
#ifndef COUNT
#define COUNT 16
#endif
#ifndef ENVTAKE
#define ENVTAKE 0
#endif
#ifndef RETRY
#define RETRY 1
#endif
#ifndef CHECK_P4D
#define CHECK_P4D 0
#endif
#define NT (KP + KO)
#define NA (NT + 1)
enum { ALLOC, WRITE, FINISH, DONE };
struct th { int pc, held, tries; };
struct st { int free, dirty, written, write_error, wsync_err, env_done; struct th t[NT]; };
static struct st S;
static int paging(int a) { return a < KP; }
static const char *name = "";
#define FAIL(m) do { printf("VIOLATED %s\n", m); exit(1); } while (0)
static int rule_fail(int a)
{
#ifdef MODE_TODAY
	return S.free <= RK + COUNT;
#else
	if (paging(a)) return S.free < COUNT;		/* PAGERESERVE + paging/syncer: USERESERVE */
	return S.free <= RK + COUNT;			/* flag ignored in ordinary threads */
#endif
}
static int step(int a)
{
	if (a == NT) {
		if (S.env_done || !ENVTAKE) return 0;
		S.env_done = 1; S.free -= ENVTAKE; if (S.free < 0) S.free = 0; return 1;
	}
	struct th *t = &S.t[a];
	switch (t->pc) {
	case ALLOC: {
		int f = rule_fail(a);
		/* P4c: the rule as the diff implements it */
#ifndef MODE_TODAY
		if (paging(a) && ((S.free >= COUNT) == f)) FAIL("P4c paging+reserve must succeed iff free >= count");
		if (!paging(a) && ((S.free > RK + COUNT) == f)) FAIL("P4c ordinary thread unchanged");
#endif
		if (!f) { S.free -= COUNT; t->held++; t->pc = (t->held == D) ? WRITE : ALLOC; return 1; }
#ifndef MODE_TODAY
		if (CHECK_P4D && paging(a)) FAIL("P4d paging allocation with the reserve failed (reserve exhausted)");
#endif
		/* allocation failed: ENOMEM */
		S.free += t->held * COUNT; t->held = 0;
#ifdef MODE_TODAY
		S.write_error = 1; S.wsync_err = 1;		/* hammer2_pfs_record_error + wsync */
		if (S.dirty) { S.dirty = 0; if (!S.written) FAIL("P4b block cleaned without a device write (UPC records the error and drops the page)"); }
		t->pc = DONE; return 1;
#else
		/* EAGAIN: pages stay dirty; retry up to RETRY times */
		if (++t->tries <= RETRY) { t->pc = ALLOC; return 1; }
		t->pc = DONE; return 1;
#endif
	}
	case WRITE:
		if (S.dirty) { S.dirty = 0; S.written = 1; }
		t->pc = FINISH; return 1;
	case FINISH:
		S.free += t->held * COUNT; t->held = 0; t->pc = DONE; return 1;
	}
	return 0;
}
#define HS (1 << 22)
static uint64_t *seen; static long states, term;
static void check_terminal(void)
{
#ifndef MODE_TODAY
	if (S.write_error || S.wsync_err) FAIL("P4a latched error although every failure was an allocation failure");
#else
	if (S.write_error) FAIL("P4a latched error although every failure was an allocation failure");
#endif
	if (!S.dirty && !S.written) FAIL("P4b clean without write");
}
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
	if (!any) { term++; check_terminal(); }
}
int main(void)
{
	seen = calloc(HS, sizeof *seen);
	S.free = F0; S.dirty = 1; S.written = 0;
	dfs();
	printf("OK  %ld states, %ld terminal: no violation\n", states, term);
	return 0;
}
