/*
 * sysv/msg_wake with sys_msgctl(IPC_RMID) as the main call (see there).
 */
#define MAIN_OP	2
#include "../msg_wake/harness.c"
