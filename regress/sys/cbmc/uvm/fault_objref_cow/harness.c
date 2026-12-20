/*
 * uvm/fault_objref_cow: uvm/fault_objref_real with COW 1: the entry is
 * copy-on-write and has an amap, so a write fault on an object page
 * promotes it into a new anon (uvmfault_promote, amap_add).  Real
 * besides fault_objref_real's code: uvm_anon.c (uvm_analloc, uvm_anfree,
 * uvm_anwait), uvmfault_promote, uvm_fault_upper_upgrade.  The amap is
 * a model with one slot (amap_lookup, amap_add, amap_populate); its
 * lock is a second lock in the lock models.  Threads, besides U and P:
 * U's detach step also drops the amap (its last reference: the amap,
 * its lock and anon are freed) and frees the map entry; F, at most
 * once, is another thread's fault that puts an anon in the slot (with
 * the entry mapped and the amap write-locked).  The anon fault itself
 * (uvm_fault_upper) is a model that unlocks.  See uvm/fault_objref_real
 * for the rest of the model and its Not covered list.
 */
#define COW	1
#include "../fault_objref_real/harness.c"
