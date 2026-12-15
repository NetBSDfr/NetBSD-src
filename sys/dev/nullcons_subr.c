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


/*-
 * Copyright (c) 2026 The smolBSD Project
 * All rights reserved.
 *
 * This code is derived from software contributed to The smolBSD Project
 * by the smolBSD project.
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
 * THIS SOFTWARE IS PROVIDED BY THE smolBSD PROJECT AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 * TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE PROJECT OR CONTRIBUTORS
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
#include <sys/poll.h>
#include <sys/vnode.h>
#include <sys/select.h>
#include <sys/event.h>

#include <dev/cons.h>

static struct tty *nulltty;		/* null console tty */

cons_decl(null);

dev_type_read(nullcndev_read);
dev_type_ioctl(nullcndev_ioctl);
dev_type_tty(nullcndev_tty);
dev_type_poll(nullcndev_poll);
#ifdef __WASM
dev_type_kqfilter(nullcndev_kqfilter);
#endif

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
#ifdef __WASM
	.d_poll = nullcndev_poll,
#else
	.d_poll = nopoll,
#endif
	.d_mmap = nommap,
#ifdef __WASM
	.d_kqfilter = nullcndev_kqfilter,
#else
	.d_kqfilter = ttykqfilter,
#endif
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

/* kqueue attachment points: input readiness lives in the ring above */
static struct selinfo nullcn_rsel;
static struct selinfo nullcn_wsel;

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

/*
 * Stateful console termios (44 bytes, the i386/wasm32 struct termios: 4
 * u32 flags + cc[20] + 2 u32 speeds; ABI-identical across the two, no 64-bit
 * fields).  The i486 shim's TIOCGETA/TIOCSETA read/write this via the
 * accessors below, and wasm_console_input() honours ICANON/ECHO/ISIG/ICRNL
 * from it.  Default is canonical+echo+isig, matching the line discipline's
 * behaviour so the rescue shell is unaffected; a program that sets raw mode
 * (ksh, tmux) now actually gets immediate, un-echoed bytes.
 */
#define	TIOS_IFLAG	0
#define	TIOS_OFLAG	4
#define	TIOS_CFLAG	8
#define	TIOS_LFLAG	12
static uint8_t nullcn_tios[44] = {
	0x00, 0x07, 0x00, 0x00,		/* c_iflag = ICRNL|IXON|IXANY */
	0x02, 0x00, 0x00, 0x00,		/* c_oflag */
	0x17, 0x01, 0x00, 0x00,		/* c_cflag */
	0x8e, 0x05, 0x00, 0x00,		/* c_lflag = ICANON|ISIG|ECHO|ECHOE|ECHOK|IEXTEN */
	/* cc[] in termios.h order (VEOF=0 ... VSTATUS=18), matching
	 * ttydefchars: ksh's line editor reads VINTR (cc[8]) to learn the
	 * interrupt char -- an earlier layout put ^C at cc[1] (VEOL), so
	 * ksh saw VINTR=0, kept ISIG off, and inserted ^C into the next
	 * command line instead of aborting it. */
	0x04, 0xff, 0xff, 0x7f, 0x17, 0x15, 0x12, 0x00,	/* VEOF VEOL VEOL2 VERASE VWERASE VKILL VREPRINT - */
	0x03, 0x1c, 0x1a, 0x19, 0x11, 0x13, 0x16, 0x0f,	/* VINTR VQUIT VSUSP VDSUSP VSTART VSTOP VLNEXT VDISCARD */
	0x01, 0x00, 0x14, 0x00,		/* VMIN VTIME VSTATUS - */
	0x11, 0x00, 0x00, 0x00,		/* c_ispeed = 17 */
	0x11, 0x00, 0x00, 0x00		/* c_ospeed = 17 */
};

/* termios get/set for the i486 shim (44-byte guest struct, ABI-identical) */
void	nullcn_get_termios(void *);
void	nullcn_set_termios(const void *);

void
nullcn_get_termios(void *dst)
{

	memcpy(dst, nullcn_tios, sizeof(nullcn_tios));
}

void
nullcn_set_termios(const void *src)
{

	memcpy(nullcn_tios, src, sizeof(nullcn_tios));
}

/* termios flag accessors (little-endian u32 fields) */
#define	TIOS_FLAG(off)	(*(uint32_t *)&nullcn_tios[off])
#define	TCANON		(TIOS_FLAG(TIOS_LFLAG) & 0x00000100u)	/* ICANON */
#define	TECHO		(TIOS_FLAG(TIOS_LFLAG) & 0x00000008u)	/* ECHO */
#define	TISIG		(TIOS_FLAG(TIOS_LFLAG) & 0x00000080u)	/* ISIG */
#define	TICRNL		(TIOS_FLAG(TIOS_IFLAG) & 0x00000100u)	/* ICRNL */
#define	TCC(i)		nullcn_tios[16 + (i)]	/* cc[]: VEOF=0 VINTR=8 */
#define	TVINTR		TCC(8)
#define	TVSUSP		TCC(10)	/* VSUSP: ^Z, like tty.c's cc[VSUSP] */
#define	TVEOF		TCC(0)

void	nullcnputc(dev_t, int);		/* defined below */

int	wasm_console_input(int);
int	wasm_console_has_input(void);
void	wasm_console_eof(void);
void	wasm_fg_intr(void);		/* wasm_loader.c: interrupt fg command */
void	wasm_fg_tstp(void);		/* wasm_loader.c: stop fg command */
void	nullcn_get_termios(void *);	/* console termios for the i486 shim */
void	nullcn_set_termios(const void *);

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
	selnotify(&nullcn_rsel, 0, 0);
}

int
wasm_console_input(int c)
{
	/* ICRNL: map the host terminal's Enter (\r) to \n. */
	if (c == '\r' && TICRNL)
		c = '\n';

	/* ISIG: VINTR interrupts the foreground command.  In raw mode (ISIG
	 * off) ^C is delivered to the reader as an ordinary byte instead. */
	if (TISIG && TVINTR != 0 && c == TVINTR) {
		if (TECHO) {
			nullcnputc(NODEV, '^');
			nullcnputc(NODEV, 'C');
			nullcnputc(NODEV, '\r');
			nullcnputc(NODEV, '\n');
		}
		nullcn_llen = 0;
		wasm_fg_intr();		/* terminate a running fg command */
		return 1;
	}

	/* ISIG: VSUSP suspends the foreground job.  The shell reports
	 * "[1]+ Stopped" when the stop surfaces through its WUNTRACED
	 * wait.  Echo ^Z with a newline, same shape as the ^C branch
	 * above.  Raw mode (tmux holding the console) reaches neither
	 * branch: the byte flows to the reader instead. */
	if (TISIG && TVSUSP != 0 && c == TVSUSP) {
		if (TECHO) {
			nullcnputc(NODEV, '^');
			nullcnputc(NODEV, 'Z');
			nullcnputc(NODEV, '\r');
			nullcnputc(NODEV, '\n');
		}
		nullcn_llen = 0;
		wasm_fg_tstp();		/* suspend a running fg command */
		return 1;
	}

	if (!TCANON) {
		/* Raw (non-canonical): hand every byte to the reader at once
		 * and echo only when ECHO is set.  This is what ksh, tmux and
		 * editline expect after TIOCSETA clears ICANON -- previously
		 * the input stayed line-buffered and echoed regardless, so a
		 * raw read(2) blocked until Enter and output was double-echoed. */
		u_int next = (nullcn_in_head + 1) % NULLCN_INQ;
		if (next != nullcn_in_tail) {
			nullcn_inq[nullcn_in_head] = (uint8_t)c;
			nullcn_in_head = next;
		}
		selnotify(&nullcn_rsel, 0, 0);
		if (TECHO && c >= 0x20 && c < 0x7f)
			nullcnputc(NODEV, c);
		return 1;
	}

	/* Canonical mode: line-buffer with erase, flush on newline. */
	if (c == '\n') {
		if (TECHO) {
			nullcnputc(NODEV, '\r');
			nullcnputc(NODEV, '\n');
		}
		nullcn_flush_line(1);
		return 1;
	}
	if (TVEOF != 0 && c == TVEOF) {	/* VEOF */
		if (nullcn_llen > 0)
			nullcn_flush_line(0);
		else {
			nullcn_eof_pending = 1;
			selnotify(&nullcn_rsel, 0, 0);
		}
		return 1;
	}
	if (c == '\b' || c == 0x7f) {	/* VERASE */
		if (nullcn_llen > 0) {
			nullcn_llen--;
			if (TECHO) {
				nullcnputc(NODEV, '\b');
				nullcnputc(NODEV, ' ');
				nullcnputc(NODEV, '\b');
			}
		}
		return 1;
	}
	if (c >= 0x20 && c < 0x7f) {	/* printable: echo + buffer */
		if (nullcn_llen < NULLCN_LINE - 1)
			nullcn_line[nullcn_llen++] = (uint8_t)c;
		if (TECHO)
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
	selnotify(&nullcn_rsel, 0, 0);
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

#ifdef __WASM
/*
 * kqueue for the console (push model).  Console input lives in the
 * nullcn_inq ring above, not in the tty rawq, so ttykqfilter's
 * filt_ttyread would never see it: attach our own filters to private
 * selinfos and have the input pushers (wasm_console_input,
 * nullcn_flush_line, VEOF, wasm_console_eof) fire selnotify(), which
 * KNOTE's the list.  kqueue_register() queries f_event at attach, so
 * input buffered before the kevent(EV_ADD) is reported too.
 */
static int
nullcnfilt_read(struct knote *kn, long hint)
{
	u_int cc = (nullcn_in_head - nullcn_in_tail + NULLCN_INQ) %
	    NULLCN_INQ;

	if (cc == 0 && (nullcn_eof || nullcn_eof_pending))
		cc = 1;			/* EOF is readable */
	kn->kn_data = cc;
	return cc > 0;
}

static void
nullcnfilt_rdetach(struct knote *kn)
{

	selremove_knote(&nullcn_rsel, kn);
}

static const struct filterops nullcnread_filtops = {
	.f_flags = FILTEROP_ISFD,
	.f_attach = NULL,
	.f_detach = nullcnfilt_rdetach,
	.f_event = nullcnfilt_read,
};

static int
nullcnfilt_write(struct knote *kn, long hint)
{

	kn->kn_data = 65536;		/* console writes never block */
	return 1;
}

static void
nullcnfilt_wdetach(struct knote *kn)
{

	selremove_knote(&nullcn_wsel, kn);
}

static const struct filterops nullcnwrite_filtops = {
	.f_flags = FILTEROP_ISFD,
	.f_attach = NULL,
	.f_detach = nullcnfilt_wdetach,
	.f_event = nullcnfilt_write,
};

int
nullcndev_kqfilter(dev_t dev, struct knote *kn)
{

	switch (kn->kn_filter) {
	case EVFILT_READ:
		kn->kn_fop = &nullcnread_filtops;
		selrecord_knote(&nullcn_rsel, kn);
		break;
	case EVFILT_WRITE:
		kn->kn_fop = &nullcnwrite_filtops;
		selrecord_knote(&nullcn_wsel, kn);
		break;
	default:
		return EINVAL;
	}
	return 0;
}
#endif /* __WASM */

int
nullcndev_poll(dev_t dev, int events, struct lwp *l)
{
#ifdef __WASM
	int revents = 0;

	/*
	 * Ring-aware poll.  The legacy nopoll/seltrue always claimed
	 * POLLIN|POLLOUT, so a poll() on the console reported it readable
	 * even with an empty input ring.  tmux's libevent then fired
	 * tty_read_callback on the passed client tty; evbuffer_read() saw
	 * EAGAIN, returned 0, and tmux treated that as EOF and tore the
	 * client down ("server exited unexpectedly").  Report POLLIN only
	 * when the ring actually holds bytes (or EOF is pending so a
	 * blocked reader wakes and sees 0).  POLLOUT is always set: console
	 * writes never block.  No selrecord -- the wasm svc layer suspends
	 * the epoch on a no-event poll (see SYS_poll in wasm_loader.c), so
	 * the tty selq is never woken from here.
	 */
	if (events & (POLLIN | POLLRDNORM))
		if (nullcn_in_head != nullcn_in_tail || nullcn_eof ||
		    nullcn_eof_pending)
			revents |= events & (POLLIN | POLLRDNORM);
	if (events & (POLLOUT | POLLWRNORM))
		revents |= events & (POLLOUT | POLLWRNORM);
	if ((events & POLLHUP) != 0 && nullcn_eof)
		revents |= POLLHUP;

	return revents;
#else
	return seltrue(dev, events, l);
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
