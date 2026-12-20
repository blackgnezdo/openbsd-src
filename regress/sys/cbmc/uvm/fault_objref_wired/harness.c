/*
 * uvm/fault_objref_wired: uvm/fault_objref_real with WIRE_FAULT 1: the
 * fault may be a VM_FAULT_WIRE fault (uvm_fault_wire), which in
 * uvm_fault_lower wires the page and, for an aobj page, drops its swap
 * slot (uao_dropswap, real here) with the object locked.  See
 * uvm/fault_objref_real for the model and its Not covered list.
 */
#define WIRE_FAULT	1
#include "../fault_objref_real/harness.c"
