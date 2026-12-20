/*
 * uvm/fault_objref_restart3: uvm/fault_objref_real with MAXRESTART 3
 * (uvm_fault_check returns ERESTART up to three times, the default of
 * fault_objref_real is 2).  See uvm/fault_objref_real for the model and
 * its Not covered list.
 */
#define MAXRESTART	3
#include "../fault_objref_real/harness.c"
