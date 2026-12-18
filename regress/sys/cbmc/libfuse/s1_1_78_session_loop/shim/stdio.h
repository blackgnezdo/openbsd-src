#include <sys/types.h>
/* no body: the debug output goes nowhere (bodiless calls have no effect) */
extern char g_stderr_obj;
#define stderr ((void *)&g_stderr_obj)
int ifuse_fprintf(void *, const char *, ...);
void ifuse_perror(const char *);
#define fprintf ifuse_fprintf
#define perror ifuse_perror
#define NULL ((void *)0)
