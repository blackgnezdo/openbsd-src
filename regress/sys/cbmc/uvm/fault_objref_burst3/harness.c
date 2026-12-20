/*
 * uvm/fault_objref_burst3: uvm/fault_objref_real with ENV_BURST 3 (up to
 * three steps by the other threads at each blocking point, the default
 * of fault_objref_real is 2).  See uvm/fault_objref_real for the model
 * and its Not covered list.
 */
#define ENV_BURST	3
#include "../fault_objref_real/harness.c"
