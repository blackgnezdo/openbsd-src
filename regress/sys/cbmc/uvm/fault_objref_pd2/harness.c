/*
 * uvm/fault_objref_pd2: uvm/fault_objref_real with P_ROUNDS 2 (the page
 * daemon busies and releases the page up to two times, the default of
 * fault_objref_real is 1).  See uvm/fault_objref_real for the model and
 * its Not covered list.
 */
#define P_ROUNDS	2
#include "../fault_objref_real/harness.c"
