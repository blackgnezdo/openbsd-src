/*
 * Copyright (c) 2026 Chris Cappuccio
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/namei.h>
#include <sys/namecache_smr.h>
#include <sys/pool.h>
#include <sys/smr.h>

/*
 * The parent shard serializes writers. SMR readers follow increasing critical
 * bit positions without using the red-black tree. Keys start with a length
 * byte and contain immutable name bytes. Branch bits never change. Update
 * child pointers with SMR and keep detached branches until readers have left.
 */
#define NCH_SMR_BRANCH ((uintptr_t)1)
#define NCH_SMR_BITS ((NAMECACHE_MAXLEN + 1) * NBBY)

/*
 * Locks used to protect struct members in struct namecache_smr_node:
 *	s	parent shard mutex for writers, SMR for readers
 */
struct namecache_smr_node {
	struct namecache_smr_node *gc_next;
	void *child[2];	/* [s] */
	u_int bit;
};

static struct pool cache_smr_pool;

static inline int
cache_smr_isbranch(const void *pointer)
{
	return (((uintptr_t)pointer & NCH_SMR_BRANCH) != 0);
}

static inline struct namecache_smr_node *
cache_smr_branch(const void *pointer)
{
	return ((struct namecache_smr_node *)
	    ((uintptr_t)pointer & ~NCH_SMR_BRANCH));
}

static inline void *
cache_smr_tag(struct namecache_smr_node *branch)
{
	KASSERT(((uintptr_t)branch & NCH_SMR_BRANCH) == 0);
	return ((void *)((uintptr_t)branch | NCH_SMR_BRANCH));
}

static inline u_int
cache_smr_keybyte(const char *name, u_int length, u_int byte)
{
	if (byte == 0)
		return (length);
	return (byte <= length ? (u_char)name[byte - 1] : 0);
}

static inline u_int
cache_smr_keybit(const char *name, u_int length, u_int bit)
{
	return ((cache_smr_keybyte(name, length, bit / NBBY) >>
	    (NBBY - 1 - bit % NBBY)) & 1);
}

/* Equal keys have no distinguishing bit and cannot add another leaf. */
static u_int
cache_smr_difference(const struct namecache *left,
    const struct namecache *right)
{
	u_int byte, difference, mask, bit;

	for (byte = 0; byte <= NAMECACHE_MAXLEN; byte++) {
		difference = cache_smr_keybyte(left->nc_name, left->nc_nlen,
		    byte) ^ cache_smr_keybyte(right->nc_name, right->nc_nlen,
		    byte);
		if (difference == 0)
			continue;
		for (bit = 0, mask = 1U << (NBBY - 1);
		    (difference & mask) == 0; bit++, mask >>= 1)
			continue;
		return (byte * NBBY + bit);
	}
	return (NCH_SMR_BITS);
}

void
cache_smr_bootstrap(void)
{
	pool_init(&cache_smr_pool, sizeof(struct namecache_smr_node),
	    0, IPL_NONE, PR_WAITOK, "nchradix", NULL);
}

/* Only a private tree or a fully emptied, invalidated tree may be reset. */
void
cache_smr_init(struct namecache_smr_tree *tree)
{
	tree->root = NULL;
}

/* Allocation failure declines this private cache insertion. */
int
cache_smr_insert(struct namecache_smr_tree *tree, struct namecache *entry)
{
	struct namecache_smr_node *branch, *fresh;
	struct namecache *other;
	void **link, *pointer;
	u_int bit, direction;

	KASSERT(entry->nc_nlen > 0 && entry->nc_nlen <= NAMECACHE_MAXLEN);
	KASSERT(((uintptr_t)entry & NCH_SMR_BRANCH) == 0);

	link = &tree->root;
	pointer = SMR_PTR_GET_LOCKED(link);
	if (pointer == NULL) {
		SMR_PTR_SET_LOCKED(link, entry);
		return (1);
	}

	while (cache_smr_isbranch(pointer)) {
		branch = cache_smr_branch(pointer);
		direction = cache_smr_keybit(entry->nc_name, entry->nc_nlen,
		    branch->bit);
		pointer = SMR_PTR_GET_LOCKED(&branch->child[direction]);
	}
	other = pointer;
	bit = cache_smr_difference(entry, other);
	if (bit == NCH_SMR_BITS)
		return (0);

	fresh = pool_get(&cache_smr_pool, PR_NOWAIT | PR_ZERO);
	if (fresh == NULL)
		return (0);
	fresh->bit = bit;

	pointer = SMR_PTR_GET_LOCKED(link);
	while (cache_smr_isbranch(pointer)) {
		branch = cache_smr_branch(pointer);
		if (branch->bit >= bit)
			break;
		direction = cache_smr_keybit(entry->nc_name, entry->nc_nlen,
		    branch->bit);
		link = &branch->child[direction];
		pointer = SMR_PTR_GET_LOCKED(link);
	}

	direction = cache_smr_keybit(entry->nc_name, entry->nc_nlen, bit);
	fresh->child[direction] = entry;
	fresh->child[1 - direction] = pointer;
	SMR_PTR_SET_LOCKED(link, cache_smr_tag(fresh));
	return (1);
}

/* Detachment neither sleeps nor reuses a branch visible to an old reader. */
int
cache_smr_remove(struct namecache_smr_tree *tree, struct namecache *entry,
    struct namecache_smr_gc *garbage)
{
	struct namecache_smr_node *parent = NULL;
	void **link = &tree->root, **parent_link = NULL, *pointer;
	u_int direction = 0;

	pointer = SMR_PTR_GET_LOCKED(link);
	while (cache_smr_isbranch(pointer)) {
		parent = cache_smr_branch(pointer);
		parent_link = link;
		direction = cache_smr_keybit(entry->nc_name, entry->nc_nlen,
		    parent->bit);
		link = &parent->child[direction];
		pointer = SMR_PTR_GET_LOCKED(link);
	}
	if (pointer != entry)
		return (0);
	if (parent == NULL)
		SMR_PTR_SET_LOCKED(&tree->root, NULL);
	else {
		SMR_PTR_SET_LOCKED(parent_link,
		    SMR_PTR_GET_LOCKED(&parent->child[1 - direction]));
		parent->gc_next = garbage->head;
		garbage->head = parent;
	}
	return (1);
}

/* The caller validates the complete path before leaving its SMR section. */
struct namecache *
cache_smr_lookup(const struct namecache_smr_tree *tree, const char *name,
    u_int length)
{
	struct namecache_smr_node *branch;
	struct namecache *entry;
	void *pointer;
	u_int previous = 0, bit, direction, depth;

	SMR_ASSERT_CRITICAL();
	if (length == 0 || length > NAMECACHE_MAXLEN)
		return (NULL);
	pointer = SMR_PTR_GET(&tree->root);
	for (depth = 0; cache_smr_isbranch(pointer); depth++) {
		branch = cache_smr_branch(pointer);
		bit = branch->bit;
		if (bit >= NCH_SMR_BITS || depth >= NCH_SMR_BITS ||
		    (depth != 0 && bit <= previous))
			return (NULL);
		previous = bit;
		direction = cache_smr_keybit(name, length, bit);
		pointer = SMR_PTR_GET(&branch->child[direction]);
	}
	entry = pointer;
	if (entry == NULL || (u_int)entry->nc_nlen != length ||
	    memcmp(entry->nc_name, name, length) != 0)
		return (NULL);
	return (entry);
}

/* An enclosing leaf callback has already passed the branch grace period. */
void
cache_smr_free_retired(struct namecache_smr_gc *garbage)
{
	struct namecache_smr_node *branch;

	SMR_ASSERT_NONCRITICAL();

	while ((branch = garbage->head) != NULL) {
		garbage->head = branch->gc_next;
		pool_put(&cache_smr_pool, branch);
	}
}
