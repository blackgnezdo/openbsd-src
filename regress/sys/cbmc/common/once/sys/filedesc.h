/*
 * sys/filedesc.h has no include guard; a target that #includes two
 * kernel files that both include it (kern_descrip.c and vfs_syscalls.c)
 * needs one.  Select with "common/once" in <target>/incdir.
 */
#ifndef CBMC_ONCE_FILEDESC_H
#define CBMC_ONCE_FILEDESC_H
#include_next <sys/filedesc.h>
#endif
