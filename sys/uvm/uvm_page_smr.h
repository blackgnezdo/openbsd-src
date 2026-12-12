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

#ifndef _UVM_UVM_PAGE_SMR_H_
#define _UVM_UVM_PAGE_SMR_H_

struct vm_page;
struct uvm_object;

/*
 * Both page indexes are updated under the object lock. SMR readers may load the
 * root without it.
 *
 * Locks used to protect struct members:
 * [v] VM object lock.
 */
struct uvm_page_smr_tree {
	void *root;	/* [v] root pointer read under SMR */
	u_int enabled;	/* [v] enables SMR lookup, sampled with READ_ONCE */
};

#define UVM_PAGE_SMR_MAXPAGES	32

#ifdef _KERNEL
void uvm_page_smr_init(void);
void uvm_page_smr_enable(struct uvm_object *);
void uvm_page_smr_insert(struct uvm_object *, struct vm_page *);
void uvm_page_smr_remove(struct uvm_object *, struct vm_page *);
struct vm_page *uvm_page_smr_lookup(struct uvm_object *, voff_t);
/* Raw candidates only: retain and validate identity before using a frame. */
void uvm_page_smr_lookup_range(struct uvm_object *, voff_t, u_int,
    struct vm_page **);
#endif

#endif
