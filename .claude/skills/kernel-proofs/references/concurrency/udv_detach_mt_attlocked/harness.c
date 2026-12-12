/*
 * uvm/udv_detach_mt for a uvm_device.c whose udv_attach increments under
 * the vmobjlock while udv_reference does not (the patch with its
 * udv_attach hunk reverted, fixb/): the probe cannot see udv_attach, so
 * the choice is fixed here.
 */
#define ATT_LOCKED 1
#include "../udv_detach_mt/harness.c"
