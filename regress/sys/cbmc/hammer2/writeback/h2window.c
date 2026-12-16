/* P4e: the copy-on-write window in hammer2_compress_and_write / hammer2_write_block (K3 open item).
 * Chain state: data_off (OLD/NEW), check (OLD/NEW).  The chain is modified (new data_off, MODIFIED)
 * BEFORE hammer2_io_newnz() allocates the DIO; setcheck + device write come after.
 * Media: block at OLD holds old data (check OLD valid); block at NEW is garbage until written.
 * Actors: W = writeback (initial attempt, then one retry), F = flush (commits the chain's bref to media
 * if MODIFIED).  Crash may happen after any step: the committed bref must match the media block.
 * Variants: default = code as in the diff; -DOPT_ALLOC_FIRST = allocate the DIO before modifying the
 * chain; -DOPT_UNDO = restore the bref on ENOMEM.  The ENOMEM of the first attempt is nondeterministic. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
enum { OLD, NEW };
enum { W_START, W_MODIFIED, W_ALLOCATED, W_CHECKED, W_WRITTEN, W_DONE };
struct st { int off, check, modified; int media_new_written;
            int media_bref_off, media_bref_check; int wpc, attempt, fail1; int flushes; };
static struct st S;
#define FAIL(m) do { printf("VIOLATED P4e: %s\n", m); \
	printf("  chain off=%d check=%d | media bref off=%d check=%d, new block written=%d (attempt %d)\n", \
	    S.off, S.check, S.media_bref_off, S.media_bref_check, S.media_new_written, S.attempt); exit(1); } while (0)
static void invariant(void)
{
	/* what a crash (or a read after the next mount) sees */
	if (S.media_bref_off == OLD) { if (S.media_bref_check != OLD) FAIL("old block with wrong check"); }
	else {
		if (!S.media_new_written) FAIL("committed bref points at an unwritten block");
		if (S.media_bref_check != NEW) FAIL("committed bref has the old check for the new block (testcheck fails)");
	}
}
static int step(int a)
{
	if (a == 1) {		/* flush: commit chain bref */
		/* the writer holds the chain lock from chain_modify to the end of the write */
		if (S.wpc >= W_MODIFIED && S.wpc <= W_WRITTEN) return 0;
		if (!S.modified || S.flushes >= 2) return 0;
		S.flushes++;
		/* the flush writes out the dirty DIO before committing the bref: only data whose check was set exists */
		if (S.off == NEW && S.check == NEW) S.media_new_written = 1;
		S.media_bref_off = S.off; S.media_bref_check = S.check; S.modified = 0;
		return 1;
	}
	switch (S.wpc) {
	case W_START:
#ifdef OPT_ALLOC_FIRST
		/* hammer2_io_newnz before hammer2_chain_modify */
		if (S.attempt == 0 && S.fail1) { S.attempt = 1; return 1; }	/* ENOMEM: nothing modified, retry later */
		S.wpc = W_ALLOCATED; return 1;
#else
		S.off = NEW; S.modified = 1; S.wpc = W_MODIFIED; return 1;	/* chain_modify: new data_off, check unchanged */
#endif
	case W_MODIFIED:
		if (S.attempt == 0 && S.fail1) {			/* io_newnz fails: ENOMEM */
#ifdef OPT_UNDO
			S.off = OLD; S.modified = 0;			/* restore the bref */
#endif
			S.attempt = 1; S.wpc = W_START; return 1;	/* EAGAIN: pages stay dirty, retry later */
		}
		S.wpc = W_ALLOCATED; return 1;
	case W_ALLOCATED:
#ifdef OPT_ALLOC_FIRST
		S.off = NEW; S.modified = 1; S.wpc = W_CHECKED; return 1;
#else
		S.check = NEW; S.wpc = W_CHECKED; return 1;		/* hammer2_chain_setcheck */
#endif
	case W_CHECKED:
#ifdef OPT_ALLOC_FIRST
		S.check = NEW; S.wpc = W_WRITTEN; return 1;
#else
		S.media_new_written = 1; S.wpc = W_WRITTEN; return 1;	/* device write */
#endif
	case W_WRITTEN:
#ifdef OPT_ALLOC_FIRST
		S.media_new_written = 1;
#endif
		S.wpc = W_DONE; return 1;
	}
	return 0;
}
#define HS (1 << 20)
static uint64_t *seen; static long states;
static void dfs(void)
{
	invariant();
	uint64_t h = 1469598103934665603ULL; unsigned char *p = (unsigned char *)&S;
	for (size_t i = 0; i < sizeof S; i++) { h ^= p[i]; h *= 1099511628211ULL; } h |= 1;
	size_t k = h & (HS - 1);
	while (seen[k]) { if (seen[k] == h) return; k = (k + 1) & (HS - 1); }
	seen[k] = h; states++;
	struct st s0 = S;
	for (int a = 0; a < 2; a++) { S = s0; if (step(a)) dfs(); }
	S = s0;
}
int main(void)
{
	seen = calloc(HS, sizeof *seen);
	for (int f = 0; f < 2; f++) {
		memset(&S, 0, sizeof S); S.off = OLD; S.check = OLD; S.media_bref_off = OLD; S.media_bref_check = OLD;
		S.fail1 = f; dfs();
	}
	printf("OK  %ld states: committed bref always matches the media block\n", states);
	return 0;
}
