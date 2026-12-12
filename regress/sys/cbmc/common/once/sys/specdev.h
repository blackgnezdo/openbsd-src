/*
 * sys/specdev.h has no include guard; a target that #includes two
 * kernel files that both include it (uvm_pc.c and uvm_vnode.c) needs
 * one.  Select with "common/once" in <target>/incdir.
 */
#ifndef CBMC_ONCE_SPECDEV_H
#define CBMC_ONCE_SPECDEV_H
#include_next <sys/specdev.h>
#endif
