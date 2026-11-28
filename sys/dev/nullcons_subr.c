/*	$NetBSD: nullcons_subr.c,v 1.13 2014/07/25 08:10:35 dholland Exp $	*/

/*-
 * Copyright (c) 2003 The NetBSD Foundation, Inc.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE NETBSD FOUNDATION, INC. AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 * TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE FOUNDATION OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD: nullcons_subr.c,v 1.13 2014/07/25 08:10:35 dholland Exp $");

#include <sys/param.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/ioctl.h>
#include <sys/tty.h>
#include <sys/file.h>
#include <sys/conf.h>
#include <sys/vnode.h>

#include <dev/cons.h>

static struct tty *nulltty;		/* null console tty */

cons_decl(null);

dev_type_read(nullcndev_read);
dev_type_ioctl(nullcndev_ioctl);
dev_type_tty(nullcndev_tty);

static int	nullcons_newdev(struct consdev *);
#ifdef __WASM
static int	nullcndev_write(dev_t, struct uio *, int);
static int	nullcndev_open(dev_t, int, int, struct lwp *);
static int	nullcndev_close(dev_t, int, int, struct lwp *);
#endif

const struct cdevsw nullcn_devsw = {
#ifdef __WASM
	/*
	 * nullopen/nullclose are legacy nullop(void *) stubs: calling
	 * them through the 4-arg dev_open_t signature traps in wasm
	 * (call_indirect validates signatures strictly).  Use exact
	 * stubs instead.
	 */
	.d_open = nullcndev_open,
	.d_close = nullcndev_close,
#else
	.d_open = nullopen,
	.d_close = nullclose,
#endif
	.d_read = nullcndev_read,
#ifdef __WASM
	.d_write = nullcndev_write,
#else
	.d_write = nullwrite,
#endif
	.d_ioctl = nullcndev_ioctl,
	.d_stop = nullstop,
	.d_tty = nullcndev_tty,
	.d_poll = nopoll,
	.d_mmap = nommap,
	.d_kqfilter = ttykqfilter,
	.d_discard = nodiscard,
	.d_flag = D_TTY
};

/*
 * null console device. We need it because of the ioctl() it handles,
 * which in particular allows control terminal allocation through
 * TIOCSCTTY ioctl. Without the latter, system won't even boot past init(8)
 * invocation.
 */
#ifdef __WASM
/*
 * Console input ring.  The host pushes typed bytes through
 * wasm_console_input() (a re-entrant export call, safe while an
 * epoch is suspended in wasm_host_wait); nullcndev_read drains it
 * and reports EWOULDBLOCK when empty so the svc layer can suspend
 * the epoch until more input arrives.
 */
#define	NULLCN_INQ	1024
static uint8_t nullcn_inq[NULLCN_INQ];
static u_int nullcn_in_head;		/* host writes here */
static u_int nullcn_in_tail;		/* reads drain from here */
static int nullcn_eof;			/* host stdin closed: reads see EOF */
static int nullcn_eof_pending;		/* VEOF on empty line: one read sees EOF */

/*
 * Minimal canonical line discipline for the console.  nullcons has no tty
 * line discipline on the input side (nullcndev_read drains the raw ring),
 * so typed characters were neither echoed nor line-buffered and the host
 * terminal's Enter (\r) was never turned into \n -- the shell saw a stream
 * of un-echoed bytes with no line terminator and looked "dead" to a user.
 * We buffer one line here: echo printable bytes, erase on backspace, and
 * flush the completed line (plus \n) into the input ring on Enter.
 */
#define	NULLCN_LINE	256
static uint8_t nullcn_line[NULLCN_LINE];
static u_int nullcn_llen;

void	nullcnputc(dev_t, int);		/* defined below */

int	wasm_console_input(int);
int	wasm_console_has_input(void);
void	wasm_console_eof(void);
void	wasm_fg_intr(void);		/* wasm_loader.c: interrupt fg command */

/*
 * Flush the buffered line into the input ring.  With addnl, append a
 * newline so the reader sees a complete line; without it (VEOF on a
 * partial line) the reader gets the bytes typed so far.
 */
static void
nullcn_flush_line(int addnl)
{
	u_int next;

	for (u_int i = 0; i < nullcn_llen; i++) {
		next = (nullcn_in_head + 1) % NULLCN_INQ;
		if (next == nullcn_in_tail)
			break;			/* ring full: truncate */
		nullcn_inq[nullcn_in_head] = nullcn_line[i];
		nullcn_in_head = next;
	}
	nullcn_llen = 0;
	if (addnl) {
		next = (nullcn_in_head + 1) % NULLCN_INQ;
		if (next != nullcn_in_tail) {
			nullcn_inq[nullcn_in_head] = '\n';
			nullcn_in_head = next;
		}
	}
}

int
wasm_console_input(int c)
{
	if (c == '\r')
		c = '\n';			/* ICRNL: Enter sends \r */

	if (c == '\n') {
		/* End of line: echo newline, then flush the buffered line
		 * plus the \n into the input ring so the reader gets a
		 * complete, newline-terminated line. */
		nullcnputc(NODEV, '\r');
		nullcnputc(NODEV, '\n');
		nullcn_flush_line(1);
		return 1;
	}

	if (c == 0x03) {
		/* VINTR (Ctrl-C): echo ^C and discard the line being typed.
		 * The half-typed line lives only in nullcn_line and has not
		 * been handed to the reader, so discarding it is invisible to
		 * a blocked reader -- the next line is read fresh.  (Actually
		 * interrupting a *running* command needs SIGINT delivery to
		 * the guest, which the wasm epoch model does not yet do.) */
		nullcnputc(NODEV, '^');
		nullcnputc(NODEV, 'C');
		nullcnputc(NODEV, '\r');
		nullcnputc(NODEV, '\n');
		nullcn_llen = 0;
		wasm_fg_intr();		/* terminate a running fg command */
		return 1;
	}

	if (c == 0x04) {
		/* VEOF (Ctrl-D): on an empty line, make exactly one blocked
		 * read return 0 (EOF) so shells exit; on a partial line,
		 * flush the bytes typed so far without a newline.  Neither
		 * echoes anything, matching a real tty. */
		if (nullcn_llen > 0)
			nullcn_flush_line(0);
		else
			nullcn_eof_pending = 1;
		return 1;
	}

	if (c == '\b' || c == 0x7f) {		/* VERASE */
		if (nullcn_llen > 0) {
			nullcn_llen--;
			nullcnputc(NODEV, '\b');
			nullcnputc(NODEV, ' ');
			nullcnputc(NODEV, '\b');
		}
		return 1;
	}

	if (c >= 0x20 && c < 0x7f) {		/* printable: echo + buffer */
		if (nullcn_llen < NULLCN_LINE - 1)
			nullcn_line[nullcn_llen++] = (uint8_t)c;
		nullcnputc(NODEV, c);
	}
	return 1;
}

int
wasm_console_has_input(void)
{

	return nullcn_in_head != nullcn_in_tail;
}

/*
 * wasm_console_eof: host stdin closed.  Drained reads then return 0
 * (EOF) instead of EWOULDBLOCK, so shells exit like on a real tty.
 */
void
wasm_console_eof(void)
{

	nullcn_eof = 1;
}
#endif /* __WASM */

int
nullcndev_read(dev_t dev, struct uio *uio, int flag)
{
#ifdef __WASM
	uint8_t c;
	int error;

	while (uio->uio_resid > 0) {
		if (nullcn_in_tail == nullcn_in_head) {
			if (nullcn_eof_pending) {
				nullcn_eof_pending = 0;
				return 0;	/* VEOF: this read sees EOF */
			}
			return nullcn_eof ? 0 : EWOULDBLOCK;
		}
		c = nullcn_inq[nullcn_in_tail];
		nullcn_in_tail = (nullcn_in_tail + 1) % NULLCN_INQ;
		error = uiomove(&c, sizeof(c), uio);
		if (error != 0)
			return error;
	}
	return 0;
#else
	return EIO;
#endif
}

int
nullcndev_ioctl(dev_t dev, u_long cmd, void *data, int flag, struct lwp *l)
{
	int error;

	error = (*nulltty->t_linesw->l_ioctl)(nulltty, cmd, data, flag, l);
	if (error != EPASSTHROUGH)
		return error;

	error = ttioctl(nulltty, cmd, data, flag, l);
	if (error != EPASSTHROUGH)
		return error;

	return 0;
}

struct tty*
nullcndev_tty(dev_t dev)
{

	return nulltty;
}

/*
 * Mark console as no-op (null) console. Proper initialization is deferred
 * to nullconsattach().
 */
void
nullcnprobe(struct consdev *cn)
{

	cn->cn_pri = CN_NULL;
	cn->cn_dev = NODEV;
}

/*
 * null console initialization. This includes allocation of a new device and
 * a new tty.
 */
void
nullcninit(struct consdev *cn)
{
	static struct consdev nullcn = cons_init(null);

	nullcnprobe(&nullcn);
	cn_tab = &nullcn;
}

#ifdef __WASM
static int
nullcndev_open(dev_t dev, int flag, int type, struct lwp *l)
{

	return 0;
}

static int
nullcndev_close(dev_t dev, int flag, int type, struct lwp *l)
{

	return 0;
}

/*
 * Console write: echo every byte through the console putc, which on
 * wasm reaches the host terminal (see nullcnputc below).  Without
 * this, write(2) to /dev/console lands in nullwrite and vanishes.
 */
static int
nullcndev_write(dev_t dev, struct uio *uio, int flag)
{
	uint8_t c;
	int error;

	while (uio->uio_resid > 0) {
		error = uiomove(&c, sizeof(c), uio);
		if (error != 0)
			return error;
		nullcnputc(dev, c);
	}
	return 0;
}
#endif /* __WASM */

/*
 * Dumb getc() implementation. Simply blocks on call.
 */
int
nullcngetc(dev_t dev)
{

	for (;;)
		;
	return 0;
}

/*
 * Dumb putc() implementation.
 */
void
nullcnputc(dev_t dev, int c)
{
#ifdef __WASM
	extern void wasm_console_write(int)
	    __attribute__((import_module("host"), import_name("console_write")));

	wasm_console_write(c);
#endif
}

/*
 * Allocate a new console device and a tty to handle console ioctls.
 */
int
nullcons_newdev(struct consdev *cn)
{
	int error;
	int bmajor = -1, cmajor = -1;

	if ((cn == NULL) || (cn->cn_pri != CN_NULL) || (cn->cn_dev != NODEV))
		return 0;

	/*
	 * Attach no-op device to the device list.
	 */
	error = devsw_attach("nullcn", NULL, &bmajor, &nullcn_devsw, &cmajor);
	if (error != 0)
		return error;

	/*
	 * Allocate tty (mostly to have sane ioctl()).
	 */
	nulltty = tty_alloc();
	nulltty->t_dev = makedev(cmajor, 0);
	tty_attach(nulltty);
	cn->cn_dev = nulltty->t_dev;
#ifdef __WASM
	printf("nullcons: major %d\n", cmajor);
#endif

	return 0;
}

/*
 * Pseudo-device attach function -- it's the right time to do the rest of
 * initialization.
 */
void
nullconsattach(int pdev_count)
{

	nullcons_newdev(cn_tab);
}
