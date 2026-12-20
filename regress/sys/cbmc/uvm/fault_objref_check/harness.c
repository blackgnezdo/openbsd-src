/*
 * uvm/fault_objref_check: uvm/fault_objref_real with REAL_CHECK 1:
 * uvm_fault_check and uvmfault_lookup run their real code (protection
 * check and its EACCES return, wired entries and VM_FAULT_WIRE,
 * ufi->mapv, the unlock when the lookup fails, the range clipping).
 * The leaf under them, uvm_map_lookup_entry, is a model (see
 * uvm/fault_objref_real for it, the other models and the Not covered
 * list).  The entry's protection is arbitrary between read and
 * read/write, so the EACCES return is reached; with a wired entry
 * (WIRE_FAULT) its wired count is 0 or 1.
 */
#define REAL_CHECK	1
#include "../fault_objref_real/harness.c"
