/*
 * 1.93: exec must keep writers away from an image it prepares, and a failed
 * exec must not leave an unrelated mapping of the file marked as text.
 *
 * usage: s2_93 ELF1 ELF2 SCRIPT      (copies of an ELF binary and a #! script
 *                                     on one filesystem, none of them running)
 *
 *  (a) control: execve() of ELF1 while this process has it open for
 *      writing: ETXTBSY on both kernels.
 *  (b) execve() of SCRIPT while it is open for writing.  Stock only checked
 *      writers in exec_elf_makecmds(), so the script runs (the child exits
 *      0); patched check_exec() holds the vnode first: ETXTBSY.
 *  (c) ELF2 is mapped read-only (MAP_SHARED) by this process.  A child
 *      execve()s ELF2 with 600000 bytes of arguments: check_exec() and
 *      exec_elf_makecmds() succeed, then E2BIG.  Stock marked the vnode
 *      VTEXT (vn_marktext) and so a later open of ELF2 for writing fails
 *      ETXTBSY (the mapping keeps uvm_vnp_uncache() from succeeding);
 *      patched leaves VTEXT alone and the open works.
 * BUG when (b) ran the script or (c) refused the writer; OK when neither.
 */
#include "s1_common.h"

extern char **environ;

/* fork, execve path with argv; return the errno of execve or 0 when it ran
 * and exited 0 (the programs used exit 0) */
static int
tryexec(const char *path, char **argv)
{
	pid_t pid;
	int st;

	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		int nul = open("/dev/null", O_RDWR);

		dup2(nul, 0);
		dup2(nul, 1);
		dup2(nul, 2);
		execve(path, argv, environ);
		_exit(errno);
	}
	if (waitpid(pid, &st, 0) == -1)
		err(1, "waitpid");
	return WIFEXITED(st) ? WEXITSTATUS(st) : 255;
}

int
main(int argc, char **argv)
{
	char *a1[] = { argv[1], "ok", NULL };
	char *a3[] = { argv[3], NULL };
	char *big[4];
	int fd, ea, eb, ec, wr, we = 0, bug = 0;
	void *m;
	size_t sz = 300000;

	if (argc != 4)
		errx(1, "usage: s2_93 ELF1 ELF2 SCRIPT");

	/* (a) */
	if ((fd = open(argv[1], O_WRONLY)) == -1)
		err(1, "open %s", argv[1]);
	ea = tryexec(argv[1], a1);
	close(fd);

	/* (b) */
	if ((fd = open(argv[3], O_WRONLY | O_APPEND)) == -1)
		err(1, "open %s", argv[3]);
	eb = tryexec(argv[3], a3);
	close(fd);

	/* (c) */
	if ((fd = open(argv[2], O_RDONLY)) == -1)
		err(1, "open %s", argv[2]);
	m = mmap(NULL, getpagesize(), PROT_READ, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) {
		s1chk("1.93", "SKIP", "mmap: %s", strerror(errno));
		return 0;
	}
	big[0] = argv[2];
	big[1] = malloc(sz + 1);
	big[2] = malloc(sz + 1);
	big[3] = NULL;
	if (big[1] == NULL || big[2] == NULL)
		errx(1, "malloc");
	memset(big[1], 'a', sz);
	big[1][sz] = '\0';
	memset(big[2], 'b', sz);
	big[2][sz] = '\0';
	ec = tryexec(argv[2], big);
	errno = 0;
	wr = open(argv[2], O_WRONLY);
	if (wr == -1)
		we = errno;
	else
		close(wr);
	s1info("(a) elf with a writer: exit/errno %d (%s)", ea, ea ? strerror(ea) : "ran");
	s1info("(b) script with a writer: exit/errno %d (%s)", eb, eb ? strerror(eb) : "ran");
	s1info("(c) exec with E2BIG: %d (%s); then open for writing: %s", ec,
	    ec ? strerror(ec) : "ran", wr == -1 ? strerror(we) : "ok");
	if (ea != ETXTBSY) {
		s1chk("1.93", "SKIP", "control failed: exec of an ELF open for writing gave %d, not ETXTBSY", ea);
		return 0;
	}
	if (ec != E2BIG) {
		s1chk("1.93", "SKIP", "(c) did not fail with E2BIG (%d)", ec);
		return 0;
	}
	if (eb == 0)
		bug |= 1;
	else if (eb != ETXTBSY) {
		s1chk("1.93", "SKIP", "(b) script exec gave %d (%s)", eb, strerror(eb));
		return 0;
	}
	if (wr == -1 && we == ETXTBSY)
		bug |= 2;
	else if (wr == -1) {
		s1chk("1.93", "SKIP", "(c) open for writing failed with %s", strerror(we));
		return 0;
	}
	if (bug)
		s1chk("1.93", "BUG", "%s%s", (bug & 1) ?
		    "script with a writer was executed; " : "",
		    (bug & 2) ? "a failed exec left the mapped file unwritable (ETXTBSY)" : "");
	else
		s1chk("1.93", "OK", "script with a writer: ETXTBSY; after a failed exec the mapped file can be opened for writing");
	return 0;
}
