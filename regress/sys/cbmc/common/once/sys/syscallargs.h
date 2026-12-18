/*
 * sys/syscallargs.h has no include guard; a target that #includes two
 * kernel files that both include it (kern_synch.c and kern_sig.c)
 * needs one.  Select with "common/once" in <target>/incdir.
 */
#ifndef CBMC_ONCE_SYSCALLARGS_H
#define CBMC_ONCE_SYSCALLARGS_H
#include_next <sys/syscallargs.h>
#endif
