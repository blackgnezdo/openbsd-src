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
#include <sys/atomic.h>
#include <sys/systm.h>
#include <sys/pool.h>
#include <sys/smr.h>

#include <uvm/uvm.h>
#include <uvm/uvmexp.h>
#include <uvm/uvm_page_smr.h>
#include <uvm/uvm_vnode.h>

/*
 * The locked page tree contains every resident page. A second Patricia index
 * permits read-side SMR lookup. A failed nonblocking insertion omits the page
 * only from this second index. The object lock serializes both trees. SMR
 * protects the branch storage while readers traverse immutable bit positions
 * and load child pointers. A leaf points to a permanent vm_page record whose
 * frame can be reused. A caller takes a physical lifetime reference before
 * checking identity, then leaves SMR before using the bytes. A missing leaf
 * still requires lookup in the authoritative tree under the object lock.
 */
#define UVM_PSMR_BRANCH ((uintptr_t)1)
#define UVM_PSMR_BITS (sizeof(voff_t) * NBBY)

/*
 * Locks used to protect struct members:
 * [v] object lock for writers. Readers use SMR.
 * [I] fixed until the node is reclaimed after an SMR grace period.
 */
struct uvm_page_smr_node {
	struct smr_entry smr;	/* [] */
	void *child[2];		/* [v] child links read under SMR */
	u_int bit;		/* [I] bit tested by this branch */
};

static struct pool uvm_page_smr_pool;
static u_int uvm_page_smr_limit;

static inline struct uvm_page_smr_tree *
uvm_page_smr_index(struct uvm_object *uobj)
{
	if (!UVM_OBJ_IS_VNODE(uobj))
		return NULL;
	return &((struct uvm_vnode *)uobj)->u_memt_smr;
}

static inline int
uvm_page_smr_isbranch(const void *pointer)
{
	return (((uintptr_t)pointer & UVM_PSMR_BRANCH) != 0);
}

static inline struct uvm_page_smr_node *
uvm_page_smr_branch(const void *pointer)
{
	return ((struct uvm_page_smr_node *)
	    ((uintptr_t)pointer & ~UVM_PSMR_BRANCH));
}

static inline void *
uvm_page_smr_tag(struct uvm_page_smr_node *branch)
{
	KASSERT(((uintptr_t)branch & UVM_PSMR_BRANCH) == 0);
	return ((void *)((uintptr_t)branch | UVM_PSMR_BRANCH));
}

static inline u_int
uvm_page_smr_keybit(voff_t key, u_int bit)
{
	return ((key >> (UVM_PSMR_BITS - 1 - bit)) & 1);
}

/*
 * Bit i describes the branch direction of key + i, for 32 consecutive keys.
 * The five low key bits repeat within that span: rotate their fixed patterns.
 * A higher key bit has runs of at least 32, so the span crosses at most one
 * boundary. Unsigned key wrap has the same direction change at that boundary.
 * Intersecting this pattern with any traversal mask also handles sparse masks
 * left by concurrent branch replacements. No per-key scan is required.
 */
static inline uint32_t
uvm_page_smr_keymask(voff_t key, u_int bit)
{
	static const uint32_t lowbits[5] = {
		0xaaaaaaaaU, 0xccccccccU, 0xf0f0f0f0U,
		0xff00ff00U, 0xffff0000U
	};
	voff_t run, distance;
	uint32_t mask;
	u_int shift, rotate;

	KASSERT(bit < UVM_PSMR_BITS);
	shift = UVM_PSMR_BITS - 1 - bit;
	if (shift < 5) {
		mask = lowbits[shift];
		rotate = key & 31;
		return rotate == 0 ? mask :
		    (mask >> rotate) | (mask << (32 - rotate));
	}
	run = (voff_t)1 << shift;
	distance = run - (key & (run - 1));
	mask = (key & run) != 0 ? (uint32_t)-1 : 0;
	if (distance < 32)
		mask ^= (uint32_t)-1 << (u_int)distance;
	return mask;
}

static u_int
uvm_page_smr_difference(voff_t left, voff_t right)
{
	voff_t difference = left ^ right;
#ifndef __clang__
	uint32_t word;
	u_int bit;
#endif

	CTASSERT(sizeof(difference) <= sizeof(unsigned long long));
#ifndef __clang__
	CTASSERT(sizeof(difference) == sizeof(uint64_t));
#endif
	if (difference == 0)
		return (UVM_PSMR_BITS);
#ifdef __clang__
	return (__builtin_clzll(difference) -
	    (sizeof(unsigned long long) * NBBY - UVM_PSMR_BITS));
#else
	/* Base GCC may otherwise call a libgcc bit-scan helper. */
	word = (uint64_t)difference >> 32;
	bit = 0;
	if (word != 0)
		bit = 32;
	else
		word = (uint32_t)difference;
	if (word >> 16) {
		word >>= 16;
		bit += 16;
	}
	if (word >> 8) {
		word >>= 8;
		bit += 8;
	}
	if (word >> 4) {
		word >>= 4;
		bit += 4;
	}
	if (word >> 2) {
		word >>= 2;
		bit += 2;
	}
	return (UVM_PSMR_BITS - 1 - bit - (word >> 1));
#endif
}

void
uvm_page_smr_init(void)
{
	pool_init(&uvm_page_smr_pool, sizeof(struct uvm_page_smr_node),
	    0, IPL_VM, PR_WAITOK, "pgsmr", NULL);

	/* Deferred branches retain their pool charge until the SMR callback. */
	uvm_page_smr_limit = MAX(64, uvmexp.npages);
	if (pool_sethardlimit(&uvm_page_smr_pool, uvm_page_smr_limit) != 0)
		panic("uvm_page_smr_init: invalid branch limit");
}

void
uvm_page_smr_enable(struct uvm_object *uobj)
{
	struct uvm_page_smr_tree *tree = uvm_page_smr_index(uobj);

	KASSERT(tree != NULL);
	KASSERT(rw_write_held(uobj->vmobjlock));

	if (tree->enabled)
		return;

	KASSERT(uobj->uo_npages == 0);
	KASSERT(tree->root == NULL);
	WRITE_ONCE(tree->enabled, 1);
}

void
uvm_page_smr_insert(struct uvm_object *uobj, struct vm_page *page)
{
	struct uvm_page_smr_tree *tree = uvm_page_smr_index(uobj);
	struct uvm_page_smr_node *branch, *fresh;
	struct vm_page *other;
	void **link, *pointer;
	voff_t key = page->offset >> PAGE_SHIFT;
	u_int bit, direction;

	KASSERT(rw_write_held(uobj->vmobjlock));
	KASSERT(page->uobject == uobj && (page->pg_flags & PG_TABLED));

	if (tree == NULL || !tree->enabled)
		return;

	link = &tree->root;
	pointer = SMR_PTR_GET_LOCKED(link);
	if (pointer == NULL) {
		SMR_PTR_SET_LOCKED(link, page);
		return;
	}

	while (uvm_page_smr_isbranch(pointer)) {
		branch = uvm_page_smr_branch(pointer);
		direction = uvm_page_smr_keybit(key, branch->bit);
		pointer = SMR_PTR_GET_LOCKED(&branch->child[direction]);
	}
	other = pointer;
	bit = uvm_page_smr_difference(key, other->offset >> PAGE_SHIFT);
	KASSERT(bit != UVM_PSMR_BITS);

	fresh = pool_get(&uvm_page_smr_pool, PR_NOWAIT | PR_ZERO);
	if (fresh == NULL) {
		return;
	}

	smr_init(&fresh->smr);
	fresh->bit = bit;
	pointer = SMR_PTR_GET_LOCKED(link);
	while (uvm_page_smr_isbranch(pointer)) {
		branch = uvm_page_smr_branch(pointer);
		if (branch->bit >= bit)
			break;
		direction = uvm_page_smr_keybit(key, branch->bit);
		link = &branch->child[direction];
		pointer = SMR_PTR_GET_LOCKED(link);
	}

	direction = uvm_page_smr_keybit(key, bit);
	fresh->child[direction] = page;
	fresh->child[1 - direction] = pointer;
	SMR_PTR_SET_LOCKED(link, uvm_page_smr_tag(fresh));
}

static void
uvm_page_smr_free(void *arg)
{
	pool_put(&uvm_page_smr_pool, arg);
}

void
uvm_page_smr_remove(struct uvm_object *uobj, struct vm_page *page)
{
	struct uvm_page_smr_tree *tree = uvm_page_smr_index(uobj);
	struct uvm_page_smr_node *parent = NULL;
	void **link, **parent_link = NULL, *pointer;
	voff_t key = page->offset >> PAGE_SHIFT;
	u_int direction = 0;

	KASSERT(rw_write_held(uobj->vmobjlock));
	if (tree == NULL || !tree->enabled)
		return;
	link = &tree->root;
	pointer = SMR_PTR_GET_LOCKED(link);
	while (uvm_page_smr_isbranch(pointer)) {
		parent = uvm_page_smr_branch(pointer);
		parent_link = link;
		direction = uvm_page_smr_keybit(key, parent->bit);
		link = &parent->child[direction];
		pointer = SMR_PTR_GET_LOCKED(link);
	}
	/* A page whose insertion declined remains only in the locked tree. */
	if (pointer != page)
		return;
	if (parent == NULL)
		SMR_PTR_SET_LOCKED(&tree->root, NULL);
	else {
		SMR_PTR_SET_LOCKED(parent_link,
		    SMR_PTR_GET_LOCKED(&parent->child[1 - direction]));
		smr_call(&parent->smr, uvm_page_smr_free, parent);
	}
}

/*
 * The caller uses the object lock or takes a physical lifetime reference
 * before checking identity. SMR protects the index, not the returned frame.
 */
struct vm_page *
uvm_page_smr_lookup(struct uvm_object *uobj, voff_t offset)
{
	struct uvm_page_smr_tree *tree = uvm_page_smr_index(uobj);
	struct uvm_page_smr_node *branch;
	void *pointer;
	voff_t key = offset >> PAGE_SHIFT;
	u_int previous = 0, bit, direction, depth;

	SMR_ASSERT_CRITICAL();
	if (tree == NULL)
		return NULL;
	pointer = SMR_PTR_GET(&tree->root);
	for (depth = 0; uvm_page_smr_isbranch(pointer); depth++) {
		branch = uvm_page_smr_branch(pointer);
		bit = branch->bit;
		if (depth == UVM_PSMR_BITS || bit >= UVM_PSMR_BITS ||
		    (depth != 0 && bit <= previous))
			return (NULL);
		direction = uvm_page_smr_keybit(key, bit);
		previous = bit;
		pointer = SMR_PTR_GET(&branch->child[direction]);
	}
	return (pointer);
}

/*
 * Route a bounded set of consecutive keys through one Patricia traversal.
 * A mask travels with each child, so every requested key follows at most
 * UVM_PSMR_BITS strictly increasing bit positions. Only a nonempty sibling
 * is stacked: the pending masks and current mask are disjoint, bounding the
 * stack by npages - 1 even if a writer replaces child links during traversal.
 * SMR retains old branches. No link in the authoritative RBT is read here.
 *
 * A missing or omitted leaf is only a cache miss. A stale leaf can name a
 * reused permanent vm_page record, and several keys can reach the same leaf.
 * The caller must take a physical reference and check object, offset and state
 * before accepting each candidate. None of these pointers alone
 * retains a physical frame.
 */
void
uvm_page_smr_lookup_range(struct uvm_object *uobj, voff_t offset, u_int npages,
    struct vm_page **pages)
{
	struct uvm_page_smr_tree *tree = uvm_page_smr_index(uobj);
	struct uvm_page_smr_node *branch;
	struct {
		void *pointer;
		uint32_t mask;
		u_int minbit;
	} pending[UVM_PAGE_SMR_MAXPAGES];
	void *pointer;
	voff_t key = offset >> PAGE_SHIFT;
	uint32_t mask, scan, left, right;
	u_int bit, i, minbit = 0, depth = 0;

	SMR_ASSERT_CRITICAL();
	KASSERT((offset & PAGE_MASK) == 0);
	KASSERT(npages > 0 && npages <= UVM_PAGE_SMR_MAXPAGES);

	memset(pages, 0, npages * sizeof(*pages));
	if (tree == NULL || !READ_ONCE(tree->enabled))
		return;

	mask = npages == UVM_PAGE_SMR_MAXPAGES ? (uint32_t)-1 :
	    (1U << npages) - 1;
	pointer = SMR_PTR_GET(&tree->root);
	for (;;) {
		if (uvm_page_smr_isbranch(pointer)) {
			branch = uvm_page_smr_branch(pointer);
			bit = branch->bit;
			if (bit < minbit || bit >= UVM_PSMR_BITS)
				goto next;
			minbit = bit + 1;
			right = mask & uvm_page_smr_keymask(key, bit);
			left = mask & ~right;
			if (left != 0 && right != 0) {
				KASSERT(depth < npages - 1);
				pending[depth].pointer =
				    SMR_PTR_GET(&branch->child[1]);
				pending[depth].mask = right;
				pending[depth++].minbit = minbit;
			}
			pointer = SMR_PTR_GET(&branch->child[left == 0]);
			mask = left != 0 ? left : right;
			continue;
		}
		for (scan = mask; scan != 0; scan &= scan - 1) {
			i = ffs(scan) - 1;
			pages[i] = pointer;
		}
next:
		if (depth == 0)
			return;
		depth--;
		pointer = pending[depth].pointer;
		mask = pending[depth].mask;
		minbit = pending[depth].minbit;
	}
}
