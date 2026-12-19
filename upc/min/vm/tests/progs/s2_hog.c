/*
 * Memory hog for the swap file checks (1.80, 1.81).
 *
 * usage: s2_hog MB PASSES
 *
 * Maps MB megabytes, writes a pattern to every page and reads it back
 * PASSES times; exits 1 if the pattern is wrong.  A guest with less RAM than
 * MB pages the excess out.
 */
#include "s1_common.h"

int
main(int argc, char **argv)
{
	size_t mb, pg, i, ps = getpagesize();
	int passes, p, bad = 0;
	char *m;

	if (argc != 3)
		errx(1, "usage: s2_hog MB PASSES");
	mb = atoi(argv[1]);
	passes = atoi(argv[2]);
	pg = mb * 1024 * 1024 / ps;
	m = mmap(NULL, pg * ps, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE,
	    -1, 0);
	if (m == MAP_FAILED)
		err(1, "mmap %zu MB", mb);
	for (i = 0; i < pg; i++)
		m[i * ps] = (char)(i * 7 + 1);
	for (p = 0; p < passes; p++) {
		for (i = 0; i < pg; i++) {
			if (m[i * ps] != (char)(i * 7 + 1 + p)) {
				bad++;
				break;
			}
			m[i * ps]++;
		}
		if (bad)
			break;
	}
	printf("INFO hog: %zu MB, %d passes, %s\n", mb, passes,
	    bad ? "PATTERN WRONG" : "ok");
	return bad;
}
