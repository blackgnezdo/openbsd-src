/*
 * Shim for dev/s1_1_141_backing_check: the kernel's sys/specdev.h, then
 * v_rdev as a plain vnode field (see harness.c).
 */
#include "../../../../../../../sys/sys/specdev.h"
#undef v_rdev
#define v_rdev	v_numoutput
