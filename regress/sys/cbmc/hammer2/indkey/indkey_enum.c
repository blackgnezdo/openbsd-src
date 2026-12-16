/* CBMC: the key range chosen for a new indirect block in
 * hammer2_chain_create_indirect (hammer2_chain.c) for directory/inode keys.
 * indkey_dir.inc = hammer2_chain_indkey_dir verbatim; clamp.inc = the fix 241533f0c
 * (compiled in with -DFIX); the final normalisation line is verbatim.
 * Parent: an INDIRECT chain with key range [pk, pk + 2^pkb).  Elements: K brefs inside it.
 * Property: the new block's range is inside the parent's range (otherwise a later fold of the
 * parent into its own parent overlaps a sibling: panic "collision"/"overlapping elements"). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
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
#define hpanic(...) do{ puts("hpanic"); exit(2);}while(0)
#define HAMMER2_CHAIN_DELETED 1
#ifndef K
#define K 2
#endif
#define K 2
static hammer2_blockref_t elems[K]; static int nelems;
/* lowest element whose range reaches key_beg (elements are sorted, disjoint) */
static hammer2_chain_t *hammer2_combined_find(hammer2_chain_t *p, hammer2_blockref_t *base, int count,
    hammer2_key_t *key_nextp, hammer2_key_t key_beg, hammer2_key_t key_end, hammer2_blockref_t **brefp)
{
	for (int i = 0; i < nelems; i++) {
		hammer2_key_t e = elems[i].key + ((hammer2_key_t)1 << elems[i].keybits);
		if (e == 0 || e > key_beg) { *brefp = &elems[i]; *key_nextp = e; return NULL; }
	}
	*brefp = NULL; return NULL;
}
#include "indkey_dir.inc"


#include <string.h>
int main(void)
{
	long cases = 0, bad_range = 0, bad_straddle = 0, bad_width = 0;
	int ncounts[2] = { 32, 128 };
	for (int pkb = 1; pkb <= LIM; pkb++) {
	 hammer2_key_t pk = 0;			/* pk != 0 is a translation: add a high offset below */
	 for (int hi = 0; hi < 2; hi++) {
	  pk = hi ? ((hammer2_key_t)3 << (LIM + 2)) : 0;
	  hammer2_chain_t parent_s, *parent = &parent_s;
	  parent->bref.type = HAMMER2_BREF_TYPE_INDIRECT; parent->bref.key = pk; parent->bref.keybits = pkb;
	  for (int cb = 0; cb <= pkb; cb++)
	  for (hammer2_key_t ck = 0; ck < ((hammer2_key_t)1 << pkb); ck++) {
	   /* element sets: none, one, two sorted disjoint aligned elements inside the parent */
	   for (int ne = 2; ne <= 2; ne++)
	   for (int b0 = 0; b0 <= pkb; b0++)
	   for (hammer2_key_t k0 = 0; k0 < ((hammer2_key_t)1 << pkb); k0 += ((hammer2_key_t)1 << b0))
	   for (int b1 = 0; b1 <= pkb; b1++)
	   for (hammer2_key_t k1 = 0; k1 < ((hammer2_key_t)1 << pkb); k1 += ((hammer2_key_t)1 << b1)) {
		if (ne < 1 && (b0 || k0)) continue;
		if (ne < 2 && (b1 || k1)) continue;
		if (ne == 2 && k1 < k0 + ((hammer2_key_t)1 << b0)) continue;
		if (pkb > 4 && ne == 2 && (b0 > 1 || b1 > 1)) continue;	/* thin out the 2-element space for big parents */
		memset(elems, 0, sizeof elems);
		elems[0].key = pk + k0; elems[0].keybits = b0;
		elems[1].key = pk + k1; elems[1].keybits = b1;
		/* only the first ne elements are present */
		int saveK = 0; (void)saveK;
		for (int nci = 0; nci < 2; nci++) {
			nelems = ne;
			hammer2_key_t key = pk + ck;
			int keybits = hammer2_chain_indkey_dir(parent, &key, cb, elems, 32, ncounts[nci]);
#ifdef FIX
#include "clamp.inc"
#endif
			key &= ~(((hammer2_key_t)1 << keybits) - 1);
			cases++;
			if (keybits > pkb) bad_width++;
			if ((key < pk || (key - pk) > (((hammer2_key_t)1 << pkb) - 1) - (((hammer2_key_t)1 << keybits) - 1)) && bad_range < 3) printf("pk=%llx pkb=%d ck=%llx cb=%d ne=%d e0=%llx/%d e1=%llx/%d ncount=%d -> key=%llx keybits=%d\n", (unsigned long long)pk, pkb, (unsigned long long)ck, cb, ne, (unsigned long long)elems[0].key, elems[0].keybits, (unsigned long long)elems[1].key, elems[1].keybits, ncounts[nci], (unsigned long long)key, keybits);
			if (key < pk || (key - pk) > (((hammer2_key_t)1 << pkb) - 1) - (((hammer2_key_t)1 << keybits) - 1)) bad_range++;
			for (int i = 0; i < ne; i++) {
				hammer2_key_t lo = elems[i].key, h = lo + (((hammer2_key_t)1 << elems[i].keybits) - 1);
				hammer2_key_t nlo = key, nhi = key + (((hammer2_key_t)1 << keybits) - 1);
				if (!((lo >= nlo && h <= nhi) || h < nlo || lo > nhi)) bad_straddle++;
			}
		}
	   }
	  }
	 }
	}
	printf("cases=%ld new block wider than parent=%ld outside parent range=%ld straddling element=%ld\n", cases, bad_width, bad_range, bad_straddle);
	return bad_width || bad_range || bad_straddle;
}
