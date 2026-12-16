/* CBMC: the key range chosen for a new indirect block in
 * hammer2_chain_create_indirect (hammer2_chain.c) for directory/inode keys.
 * indkey_dir.inc = hammer2_chain_indkey_dir verbatim; clamp.inc = the fix 241533f0c
 * (compiled in with -DFIX); the final normalisation line is verbatim.
 * Parent: an INDIRECT chain with key range [pk, pk + 2^pkb).  Elements: K brefs inside it.
 * Property: the new block's range is inside the parent's range (otherwise a later fold of the
 * parent into its own parent overlaps a sibling: panic "collision"/"overlapping elements"). */
#include <stdint.h>
#include <stddef.h>
typedef uint64_t hammer2_key_t;
#define HAMMER2_KEY_MAX 0xFFFFFFFFFFFFFFFFULL
#define HAMMER2_BREF_TYPE_INDIRECT 10
#define HAMMER2_BREF_TYPE_INODE 1
#define rounddown2(x, y) ((x) & ~((y) - 1))
typedef struct { hammer2_key_t key; int keybits; int type; } hammer2_blockref_t;
struct pchain { hammer2_blockref_t bref; struct { int spin; } core; int flags; };
typedef struct pchain hammer2_chain_t;
#define hammer2_spin_ex(s) ((void)0)
#define hammer2_spin_unex(s) ((void)0)
#define hpanic(...) __CPROVER_assert(0, "hpanic reached")
#define HAMMER2_CHAIN_DELETED 1
#ifndef K
#define K 2
#endif
static hammer2_blockref_t elems[K];
/* lowest element whose range reaches key_beg (elements are sorted, disjoint) */
static hammer2_chain_t *hammer2_combined_find(hammer2_chain_t *p, hammer2_blockref_t *base, int count,
    hammer2_key_t *key_nextp, hammer2_key_t key_beg, hammer2_key_t key_end, hammer2_blockref_t **brefp)
{
	for (int i = 0; i < K; i++) {
		hammer2_key_t e = elems[i].key + ((hammer2_key_t)1 << elems[i].keybits);
		if (e == 0 || e > key_beg) { *brefp = &elems[i]; *key_nextp = e; return NULL; }
	}
	*brefp = NULL; return NULL;
}
#include "indkey_dir.inc"

int main(void)
{
	hammer2_chain_t parent_s, *parent = &parent_s;
	__CPROVER_havoc_object(elems);
	hammer2_key_t pk, create_key; int pkb, create_bits, ncount, count;
	/* parent: indirect block with an aligned key range */
#ifdef SMALL
	__CPROVER_assume(pkb >= 1 && pkb <= SMALL && pk < ((hammer2_key_t)1 << SMALL));
#endif
	__CPROVER_assume(pkb >= 1 && pkb <= 63);
	__CPROVER_assume((pk & (((hammer2_key_t)1 << pkb) - 1)) == 0);
	parent->bref.type = HAMMER2_BREF_TYPE_INDIRECT; parent->bref.key = pk; parent->bref.keybits = pkb;
	/* the key being created lies in the parent, with a smaller-or-equal range */
	__CPROVER_assume(create_bits >= 0 && create_bits <= pkb);
	__CPROVER_assume(rounddown2(create_key ^ pk, (hammer2_key_t)1 << pkb) == 0);
	/* elements: sorted, disjoint, aligned, inside the parent range, no overlap with each other */
	for (int i = 0; i < K; i++) {
		__CPROVER_assume(elems[i].keybits >= 0 && elems[i].keybits <= pkb);
		__CPROVER_assume((elems[i].key & (((hammer2_key_t)1 << elems[i].keybits) - 1)) == 0);
		__CPROVER_assume(rounddown2(elems[i].key ^ pk, (hammer2_key_t)1 << pkb) == 0);
		if (i) __CPROVER_assume(elems[i].key >= elems[i-1].key + ((hammer2_key_t)1 << elems[i-1].keybits)
		    && elems[i].key > elems[i-1].key);
	}
	/* parent's own block size gives ncount: 4KB parent holds 32 elements; new block >= 128 for NOM */
	__CPROVER_assume(ncount == 128 || ncount == 32 || ncount == 512);
	count = 32;
	hammer2_key_t key = create_key;
	int keybits = hammer2_chain_indkey_dir(parent, &key, create_bits, elems, count, ncount);
#ifdef FIX
#include "clamp.inc"
#endif
	/* hammer2_chain_create_indirect: normalise the key for the radix */
	key &= ~(((hammer2_key_t)1 << keybits) - 1);
	__CPROVER_assert(keybits <= pkb, "new block no wider than the parent");
	__CPROVER_assert(key >= pk && (key - pk) <= (((hammer2_key_t)1 << pkb) - 1) - (((hammer2_key_t)1 << keybits) - 1),
	    "new block range inside the parent range");
	/* every parent element is inside the new block or disjoint from it: none straddles its edge */
	for (int i = 0; i < K; i++) {
		hammer2_key_t lo = elems[i].key, hi = lo + (((hammer2_key_t)1 << elems[i].keybits) - 1);
		hammer2_key_t nlo = key, nhi = key + (((hammer2_key_t)1 << keybits) - 1);
		int inside = lo >= nlo && hi <= nhi, disjoint = hi < nlo || lo > nhi;
		__CPROVER_assert(inside || disjoint, "no element straddles the new block's edge");
	}
	return 0;
}
