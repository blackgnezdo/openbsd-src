/*
 * Harness (series1 1.78): fuse_session_loop() of lib/libfuse/fuse_session.c
 * (#included; userland code built with small stand-in headers in shim/ in
 * place of /usr/include, which the framework's -nostdinc leaves out).
 * Property: fuse_session_loop() returns 0 when the loop ends because the
 * session exit flag was set (by a processed request, or by a receive that
 * returned -EINTR or -ENODEV after unmount, or already at entry) and -1
 * only after a receive error (a negative result other than -EINTR and
 * -ENODEV); the exit flag is cleared on return.
 * Model: fuse_chan_recv() gives up to 3 arbitrary results (positive byte
 * count, 0, -EINTR, -ENODEV, other negative) and then -ENODEV;
 * fuse_session_process() (replaced) may call fuse_session_exit(); max_write is one of
 * three sizes (below, in and above the buffer size clamps).  The
 * session exit flag at entry is arbitrary.
 * Not covered: the real fuse_chan_recv/read(2) and fuse_session_process,
 * request contents, the VM test; sequences longer than 3 receives (each
 * further iteration runs the same code from the same state).
 */
#undef _KERNEL		/* userland code: the userland view of struct fusebuf */
#include <sys/types.h>
#undef malloc
#undef free
#include "cbmc_harness.h"
#include "fuse_session.c"

char g_stderr_obj;	/* stderr, a non-NULL stream for the fprintf model */
static int g_nrecv, g_recv_error;

int
fuse_chan_recv(struct fuse_chan **chp, char *buf, size_t size)
{
	int r, c;

	__CPROVER_assert(size >= sizeof(struct fusebuf), "recv: buffer size");
	__CPROVER_assert(*chp != NULL, "recv: channel");
	if (g_nrecv++ >= 3)
		return (-ENODEV);
	c = nondet_int();
	if (c == 0)
		r = 1 + (nondet_int() & 0xff);
	else if (c == 1)
		r = 0;
	else if (c == 2)
		r = -EINTR;
	else if (c == 3)
		r = -ENODEV;
	else {
		r = -EIO;
		g_recv_error = 1;
	}
	return (r);
}

void
model_session_process(struct fuse_session *se, const char *buf, size_t len,
    struct fuse_chan *ch)
{
	if (nondet_int())
		fuse_session_exit(se);
}

int
main(void)
{
	struct fuse_session *se;
	struct fuse_chan *ch;
	int ret, c;

	se = CBMC_NEW(struct fuse_session);
	ch = CBMC_NEW(struct fuse_chan);
	se->chan = ch;
	ch->se = se;
	c = nondet_int();
	if (c == 0)
		se->fci.max_write = 0;
	else if (c == 1)
		se->fci.max_write = PATH_MAX + NAME_MAX + 1;
	else
		se->fci.max_write = FUSEBUFMAXSIZE + 1;
	se->exit = nondet_int() ? 1 : 0;

	ret = fuse_session_loop(se);

	__CPROVER_assert(ret == (g_recv_error ? -1 : 0),
	    "fuse_session_loop: returns 0 unless a receive failed");
	__CPROVER_assert(se->exit == 0, "fuse_session_loop: exit flag reset");
	return (0);
}
