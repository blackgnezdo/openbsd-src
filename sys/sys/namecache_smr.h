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

#ifndef _SYS_NAMECACHE_SMR_H_
#define _SYS_NAMECACHE_SMR_H_

#include <sys/types.h>

struct namecache;
struct namecache_smr_node;

/*
 * Locks used to protect struct members in struct namecache_smr_tree:
 *	s	parent shard mutex for writers, SMR for readers
 */
struct namecache_smr_tree {
	/* [s] The parent shard protects insertion and removal. */
	void *root;
};

struct namecache_smr_gc {
	/* The caller frees the detached branches on this list. */
	struct namecache_smr_node *head;
};

#ifdef _KERNEL
void cache_smr_bootstrap(void);
void cache_smr_init(struct namecache_smr_tree *);
int cache_smr_insert(struct namecache_smr_tree *, struct namecache *);
int cache_smr_remove(struct namecache_smr_tree *, struct namecache *,
    struct namecache_smr_gc *);
struct namecache *cache_smr_lookup(const struct namecache_smr_tree *,
    const char *, u_int);
void cache_smr_free_retired(struct namecache_smr_gc *);
#endif

#endif
