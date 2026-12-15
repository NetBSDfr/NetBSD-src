/*	$NetBSD$	*/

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

/* i486 interpreter core; kernel glue in wasm_i486.c. */

/*
 * i486-class userland interpreter for the wasm port: runs unmodified
 * NetBSD/i386 binaries inside the wasm32 kernel (iSH model).
 * Portable C: no kernel or libc dependencies, host harness for tests.
 */

#ifndef	_EMUL_I486_H_
#define	_EMUL_I486_H_

#ifdef _KERNEL
#include <sys/types.h>
#include <sys/cdefs.h>
#include <sys/null.h>
#else
#include <stdint.h>
#include <stddef.h>
#endif

enum { R_EAX, R_ECX, R_EDX, R_EBX, R_ESP, R_EBP, R_ESI, R_EDI };

#define	I486_CF		0x0001u
#define	I486_PF		0x0004u
#define	I486_AF		0x0010u
#define	I486_DF		0x0400u
#define	I486_IF		0x0200u
#define	I486_SF		0x0080u
#define	I486_ZF		0x0040u
#define	I486_OF		0x0800u

/* Sentinel return address for a synchronously delivered signal handler:
 * the handler's ret lands here and i486_run restores the saved context.
 * Chosen well outside any guest region (0x08048000 + 28 MB). */
#define	I486_SIGRET	0xdead0000u

struct i486_mem {
	uint8_t *hbase;		/* host pointer of guest VA vbase */
	uintptr_t vbase;	/* guest VA of region start */
	uint32_t size;
};

/*
 * Translation model: guest VA g maps to hbase + (g - vbase) when in
 * bounds; i486_h() returns NULL otherwise.  The kernel glue allocates
 * one region per guest task and sets vbase to the ELF load base.
 */

struct i486_state {
	uint32_t regs[8];
	uint32_t eip;
	uint32_t eflags;
};

/* run results */
#define	I486_OK		0	/* stopped: callback asked (halt/exit) */
#define	I486_FAULT	1	/* bad guest address or unimplemented insn */
#define	I486_STEP	2	/* max_steps exhausted */

/*
 * wasm_user_svc() return sentinel: the guest blocked on an inter-process
 * event (poll timeout, pipe/socket read with no data).  The i486 dispatcher
 * rewinds EIP over the 2-byte int $0x80 and stops the slice, so the host can
 * run another child; re-entering the slice re-dispatches (retries) the
 * syscall.  Returned only when the host enabled wasm_concurrency; otherwise
 * the epoch suspends in the host (JSPI) as before.
 */
#define	WASM_BLOCK	1000000
#define	WASM_SIGDELIVERED 1000001	/* poll shim delivered SIGCHLD handler:
					 * svc must not complete; the handler
					 * returns via the SIGRET sentinel,
					 * which reports the svc as EINTR. */

/*
 * wasm_i486_exec() return sentinel: the slice exhausted its instruction
 * budget (cooperative preemption) without blocking or exiting.  The trampoline
 * ends the slice (like a block) so the host can run another child; re-entry
 * resumes the interpreter at the current EIP (no syscall retry).
 */
#define	WASM_YIELD	1000001

/*
 * Syscall bridge: guest executed int $0x80.  Handler reads the syscall
 * number from regs[R_EAX] and args from the guest stack at esp+4
 * (NetBSD/i386 stack-passing ABI), sets regs[R_EAX]/[R_EDX] and the
 * carry flag (CF = error).  Set *stop = 1 to end i486_run with I486_OK.
 */
/*
 * wasm_child_sigterm_check() return codes (wasm_loader.c): what a pending
 * Ctrl-C should do to the running child, decided by the guest's own SIGINT
 * disposition.  The i486 syscall boundary acts on these; the native-wasm
 * boundary only ever sees KILL, since its guest has no signal table.
 */
#define	WASM_SIGINT_NONE	0	/* nothing pending */
#define	WASM_SIGINT_KILL	1	/* SIG_DFL: terminate with SIGINT */
#define	WASM_SIGINT_IGNORE	2	/* SIG_IGN: drop it, resume syscall */
#define	WASM_SIGINT_HANDLER	3	/* real handler: deliver it now */
#define	WASM_SIGINT_STOP	4	/* SIGTSTP/SIGSTOP default: job stop */
#define	WASM_SIGINT_RESUME	5	/* SIGCONT: resume a stopped child */

int	wasm_child_native_intr(int *);	/* wasm_loader.c: drain a native
					 * tty/kill signal (SIGINT/SIGQUIT/
					 * SIGTSTP/SIGSTOP/SIGCONT/SIGTERM/
					 * SIGHUP) posted to the running child;
					 * returns the disposition action and
					 * *signo the signal to deliver */
struct i486_vm;
void	i486_restore_sigmask(struct i486_vm *);
					/* wasm_i486.c: POSIX temporary mask
					 * undo at the SIGRET sentinel */
int	wasm_child_post_sig(pid_t, int);	/* wasm_loader.c: post a native signal
						 * to a kill(2)/_lwp_kill target
						 * (mark it pending on p_sigpend);
						 * returns 0 or an errno */

struct i486_vm {
	struct i486_state s;
	struct i486_mem m;
	void (*syscall)(struct i486_vm *);
	int stop;
	uint64_t steps;
	uint32_t fault_va;	/* last failed access (debug aid) */
#ifdef I486_WATCH
	uint32_t watch_lo, watch_hi;
#endif

	/* segment bases: %gs is the TLS block (0 = uninitialised),
	 * %fs unused; seg holds the active prefix base. */
	uint32_t tls_base;
	uint32_t seg;
	int	 dbg_steps;	/* debug: printf next N guest insns */

	/* guest-side bookkeeping used by the syscall bridge glue */
	uint32_t img_end;	/* page-aligned end of loaded image (gva) */
	uint32_t mmap_cur;	/* bump pointer for anonymous mmap (gva) */
	uint32_t mmap_end;	/* stack guard for the bump allocator */

	/*
	 * Signal delivery (epoch model).  There is no asynchronous
	 * signal: when a child exits, the parent's sigsuspend() call
	 * synchronously invokes the installed SIGCHLD handler so the
	 * shell's job state is updated and its wait loop can finish.
	 * sig_handler[] holds the disposition the guest installed per signum,
	 * as set: 0 = SIG_DFL, 1 = SIG_IGN, >1 = a handler address (valid
	 * guest handlers live far above 1, so the three cases are
	 * unambiguous).  Keeping SIG_IGN distinct from SIG_DFL lets the Ctrl-C
	 * path honour a job that ignores or handles SIGINT instead of forcing
	 * a death.  sig_save holds the context interrupted at delivery and
	 * sig_return_eip the sentinel address the handler returns to.
	 */
	uint32_t sig_handler[32];
	struct i486_state sig_save;
	uint32_t sig_return_eip;
	/*
	 * POSIX temporary signal mask.  A real kernel adds the delivered
	 * signal to the process mask for the duration of its handler, so a
	 * handler that raises its own signal (bash's WCE pattern: raise
	 * (SIGINT) from inside the SIGINT handler) defers that signal until
	 * sigreturn instead of re-entering the handler.  Without this the
	 * re-raise re-invoked readline's handler around a live read() and
	 * corrupted line state (dropped keys, "wait_for: No record").
	 * sig_mask_save holds the proc mask words (sigset_t is 4x u32) at
	 * the outermost delivery; single-slotted like sig_save, because the
	 * sentinel machinery serialises handler returns.
	 */
	uint32_t sig_mask_save[4];
	int	 sig_mask_armed;
	/*
	 * SA_RESTART support.  sig_restart has bit s set when the handler for
	 * signal s was installed with SA_RESTART (bash installs its SIGCHLD
	 * handler that way, so a child's death must not surface EINTR on the
	 * interrupted prompt read -- that is what let a SIGCHLD storm abort
	 * .bashoupi).  sig_restart_now is set at delivery to say the call being
	 * interrupted should be re-run on handler return rather than report
	 * EINTR; only a slow-device call interrupted at the syscall boundary
	 * qualifies (see i486_boundary_restart and the SIGRET sentinel).
	 */
	uint32_t sig_restart;
	int	 sig_restart_now;

	/*
	 * x87 FPU state, double-backed: ST(i) = fpreg[(fptop + i) & 7].
	 * wasm32 has no 80-bit long double, so extended-precision values
	 * are rounded to double on load and widened on store; this is
	 * enough to run stock i386 libm and shell math.  fpsw holds the
	 * condition codes (C0 bit8, C2 bit10, C3 bit14); the top-of-stack
	 * field (bits 11-13) is filled from fptop when FSTSW stores it.
	 */
	double	 fpreg[8];
	int	 fptop;		/* top-of-stack index 0..7 */
	uint16_t fpsw;
	uint16_t fpcw;		/* control word (default 0x037f) */

	/*
	 * SSE/SSE2 register file: 16 x 128-bit in little-endian byte
	 * order.  32-bit mode has no REX so only xmm0-7 are encodable,
	 * but the file is full width so snapshots stay uniform.  MMX is
	 * not modelled (its aliasing with xmm is ignored).
	 */
	uint8_t xmm[16][16];
};

uint8_t *i486_h(struct i486_mem *m, uint32_t va);	/* NULL if OOB */
int  i486_run(struct i486_vm *vm, uint64_t max_steps);

/*
 * Cross-module SIGCHLD synthesis for poll-loop reapers: the poll shim
 * (wasm_loader.c) calls wasm_i486_sigchld_before_block() before suspending
 * a guest; it consults wasm_current_i486() (the running child's vm, NULL
 * for init/native) and runs a registered SIGCHLD handler synchronously.
 */
int	wasm_i486_sigchld_before_block(int);	/* wasm_i486.c */
void	*wasm_current_i486(void);		/* wasm_loader.c */

#endif	/* _EMUL_I486_H_ */
