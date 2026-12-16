/*	$NetBSD$ */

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
 * 3. Neither the name of the University nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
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

/*
 * wasm_i486: run unmodified NetBSD/i386 binaries under the in-kernel
 * i486 interpreter (emul_i486.c), iSH-style.
 *
 * E2/E3: real ELF32 EM_386 executables (including static-pie rescue
 * binaries) load into a kmem-allocated guest region at the standard
 * i386 link base (0x08048000): guest VA is region-relative (i486_h
 * maps hbase + va - vbase), so it is not a kernel address.  The
 * syscall bridge translates pointer slots to host addresses
 * (per-syscall mask table) before handing them to wasm_user_svc():
 * the svc path and uiomove() assume identity pointers (init's
 * vmspace is the kernel's, so copyin_vmspace() takes the kcopy
 * branch), and this keeps that true for guests.
 * int $0x80 ABI (lib/libc/arch/i386/sys/__syscall.S): number in eax
 * and also pushed at [esp]; args at esp+4 in the sys_*_args layout
 * (syscallarg_t == wasm32 word, syscall numbers are arch-common).
 *
 * Guest memory management: the region carries the image at the bottom,
 * a brk heap (break_cur) and a bump anonymous-mmap arena above it;
 * the initial stack and ps_strings sit at the top.  fork snapshots
 * the task (wasm_i486_snapshot) and execve reloads it in place.
 *
 * Register ABI on svc return (lib/libc/arch/i386/sys asm): EAX =
 * rval[0] or errno with CF, and EDX = rval[1] on every success
 * (sys/arch/x86/x86/syscall.c sets RDX = rval[1] unconditionally).
 * fork.S computes pid = EAX & (EDX - 1): parent must see EDX=0,
 * child EDX=1; pipe returns fd0/fd1 in EAX/EDX.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/types.h>
#include <sys/errno.h>
#include <sys/signal.h>
#include <sys/exec_elf.h>
#include <sys/kmem.h>
#include <uvm/uvm_extern.h>
#include <lib/libkern/libkern.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/syscall.h>
#include <sys/syscallargs.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/timevar.h>
#include <sys/exec.h>
#include <sys/lwp.h>
#include <sys/module.h>
#include <sys/uio.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <net/if.h>
#include <sys/vnode.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/syscallvar.h>
#include <sys/fcntl.h>
#include <sys/mman.h>
#include <sys/namei.h>
#include <sys/mount.h>
#include <sys/kauth.h>
#include <sys/conf.h>
#include <sys/ttycom.h>
#include <sys/rnd.h>
#include <fs/ptyfs/ptyfs.h>
#include <ufs/ufs/ufsmount.h>
#include <sys/stat.h>
#include <sys/vfs_syscalls.h>
#include <dev/cons.h>
#include <fs/tmpfs/tmpfs_args.h>

#include <arch/wasm/wasm/emul_i486.h>

/* Per-process guest region (text+data+bss + brk reserve + the
 * anonymous-mmap/stack arena up to the top).  NetBSD's libc malloc is
 * mmap-based, so a dynamic guest grows almost entirely through anonymous
 * mmap, not brk; the brk reserve is kept small and the region is sized for
 * the guest's anonymous-mmap peak (anon arena = region - image -
 * brk_reserve - 2 MB stack guard).  vim 9 measures a ~43 MB anon peak, so
 * 64 MB leaves ~54 MB of arena for it with headroom.  The region lives in
 * the kmem carve-out -- three quarters of the 1472 MB kernel arena (see
 * pmap_bootstrap, ~1 GB) -- so even at 64 MB many processes coexist
 * (init + login + a tmux server + client + a shell per pane + commands).
 * A guest needing more address space than the arena can be served by
 * raising this, at the cost of one more image-sized memcpy per fork. */
#define	I486_REGION_SIZE	(64u << 20)
#define	I486_GUEST_BASE		0x08048000u	/* TEXTBASE, ld(1) i386 */
#define	I486_BRK_RESERVE	(2u << 20)
#define	I486_TLS_MAX		4096
#define	I486_ARGC_MAX		16
#define	I486_ENVC_MAX		16

/* keep in sync with wasm_loader.c */
#define	WASM_SYS_spawn		512
#define	WASM_SPAWN_ARGC_MAX	16

struct wasm_i486_task {
	struct i486_vm vm;		/* first member */
	uint32_t break_cur;		/* brk heap top (gva) */
	uint32_t break_max;
	uint32_t lwpctl_va;		/* guest lwpctl block */
	uint8_t	 tls_tmpl[I486_TLS_MAX];
	uint32_t tls_tmpl_sz;		/* filesz */
	uint32_t tls_static_sz;		/* round_up(memsz, 8) */
	int	 tls_copied;
};

extern int wasm_user_svc(int, int);
extern int wasm_in_child_slice(void);
extern int wasm_sigsuspend_block(void);
extern int wasm_sleep_block(uint64_t);
extern int wasm_child_spawn(const char *, char *const *);
extern int wasm_child_post_sig(pid_t, int);
extern int wasm_i486_fork(struct i486_vm *);
extern sigset_t *wasm_mask_home(struct proc *);
extern int wasm_read_file(const char *, void **, size_t *);
extern void wasm_clock_tick(void);
extern int wasm_child_sigterm_check(void);
extern pid_t wasm_tty_fg_pgid;
extern void wasm_child_run_pending(void);
extern int wasm_child_exited_count(void);
extern void nullcn_get_termios(void *);
extern void nullcn_set_termios(const void *);

void	*wasm_i486_load(const void *, size_t, char *const *, char *const *,
	    const char *);
int	wasm_i486_exec(void *);
void	wasm_i486_free(void *);
int	wasm_i486_reload(struct wasm_i486_task *, const void *, size_t,
	    char *const *, char *const *, const char *);
void	wasm_i486_snapshot(struct i486_vm *, struct i486_vm *);
void	*wasm_i486_task_alloc(void);

/* bounds-checked guest memory helpers */
static int
i486_rd32(struct i486_vm *vm, uint32_t va, uint32_t *out)
{
	uint8_t *p = i486_h(&vm->m, va);

	if (p == NULL)
		return EFAULT;
	memcpy(out, p, 4);
	return 0;
}

static int
i486_wr32(struct i486_vm *vm, uint32_t va, uint32_t v)
{
	uint8_t *p = i486_h(&vm->m, va);

	if (p == NULL)
		return EFAULT;
	memcpy(p, &v, 4);
	return 0;
}

/*
 * Guest sigaction for the three svc variants (46 compat_13 sigaction13,
 * 291 compat_16 sigaction14, 340 the sigtramp flavour): record the
 * disposition from nsa and copy the current one out to osa.
 * flags_off/oact_sz describe the variant's struct layout: struct
 * sigaction13 is {handler, mask[4], flags@8}; the later layouts are
 * {handler, mask[16], flags@20}.
 *
 * The osa copy-out is load-bearing: libc's read-modify-write helpers
 * (siginterrupt, sigset, sighold, sigrelse) and app-level query-then-
 * install loops build the next registration from the returned struct.
 * Leaving it untouched made them install stack junk as the signal
 * handler, which the synchronous delivery path then jumped into (the
 * sshd/shell faults under nbakery).
 */
static int
i486_sigaction_gva(struct i486_vm *vm, uint32_t sig, uint32_t nsa,
    uint32_t osa, uint32_t flags_off, uint32_t oact_sz)
{
	uint32_t handler = 0, flags = 0, i;
	uint32_t ohandler, orestart;

	if (sig == 0 || sig >= 32)
		return (-EINVAL);

	/*
	 * Snapshot the OLD disposition *before* nsa overwrites it: oldact
	 * must report the disposition in effect on entry, not the one we are
	 * about to install.  Reading vm->sig_handler[sig] after the store
	 * below hands back the new handler, so libc's signal() wrapper --
	 * which passes both nsa and osa -- returns the value it just set.
	 * login captured that bogus SIG_IGN as its "original" and restored
	 * it into the login shell, so every child was born with SIGINT
	 * ignored and ^C never reached the foreground job.
	 */
	ohandler = vm->sig_handler[sig];
	orestart = (vm->sig_restart >> sig) & 1u;

	if (nsa != 0) {
		if (i486_rd32(vm, nsa, &handler) != 0 ||
		    i486_rd32(vm, nsa + flags_off, &flags) != 0)
			return (-EFAULT);
		vm->sig_handler[sig] = handler; /* raw: 0 DFL, 1 IGN, addr */
		if (handler > 1 && (flags & 0x0002 /* SA_RESTART */))
			vm->sig_restart |= 1u << sig;
		else
			vm->sig_restart &= ~(1u << sig);
	}
	if (osa != 0) {
		/*
		 * Copy out the disposition captured on entry: the raw
		 * word, an empty mask, and the SA_RESTART bit of sa_flags;
		 * nothing else is honoured on delivery.
		 */
		if (i486_wr32(vm, osa, ohandler) != 0)
			return (-EFAULT);
		for (i = 4; i < oact_sz; i += 4) {
			uint32_t v = (i == flags_off && orestart) ? 0x0002u : 0u;

			if (i486_wr32(vm, osa + i, v) != 0)
				return (-EFAULT);
		}
	}
	return (0);
}

static bool
i486_str(struct i486_vm *vm, uint32_t va, char *buf, size_t len)
{
	size_t i;

	for (i = 0; i < len - 1; i++) {
		uint8_t *p = i486_h(&vm->m, va + i);

		if (p == NULL)
			return false;
		buf[i] = (char)*p;
		if (buf[i] == 0)
			return true;
	}
	buf[0] = 0;
	return false;
}

/*
 * Pointer slots per syscall (bit i = arg slot i is a guest pointer),
 * from sys/sys/syscallargs.h.  Syscalls absent here take no pointers;
 * WASM_SYS_spawn is special-cased (argv is a pointer array).
 */
#define	I486_PTR(n)	(1u << (n))
static const uint8_t i486_ptrmask[513] = {
	[SYS_read]		= I486_PTR(1),
	[SYS_write]		= I486_PTR(1),
	[SYS_open]		= I486_PTR(0),
	[SYS_unlink]		= I486_PTR(0),
	[SYS_chdir]		= I486_PTR(0),
	[SYS_mkdir]		= I486_PTR(0),
	[SYS_rmdir]		= I486_PTR(0),
	/* rename/link/symlink carry two path pointers; without translation
	 * the kernel reads them as host addresses (garbage) and the source
	 * lookup returns ENOENT -- same i486 guest!=host rule as __mount50. */
	[SYS_rename]		= I486_PTR(0) | I486_PTR(1),
	[SYS_link]		= I486_PTR(0) | I486_PTR(1),
	[SYS_symlink]		= I486_PTR(0) | I486_PTR(1),
	/* The *at family (modern userspace: ln uses linkat, rm uses
	 * unlinkat, ...).  Same guest!=host pointer rule; the fd args are
	 * scalars (AT_FDCWD) and must NOT be translated, so only the path
	 * slots carry I486_PTR. */
	[SYS_linkat]		= I486_PTR(1) | I486_PTR(3),
	[SYS_symlinkat]		= I486_PTR(0) | I486_PTR(2),
	[SYS_renameat]		= I486_PTR(1) | I486_PTR(3),
	[SYS_unlinkat]		= I486_PTR(1),
	[SYS_mkdirat]		= I486_PTR(1),
	[SYS_faccessat]		= I486_PTR(1),
	[SYS_access]		= I486_PTR(0),
	[SYS_readlink]		= I486_PTR(0) | I486_PTR(1),
	[SYS___getcwd]		= I486_PTR(0),
	[SYS___getdents30]	= I486_PTR(1),
	[SYS___stat50]		= I486_PTR(0) | I486_PTR(1),
	[SYS___lstat50]		= I486_PTR(0) | I486_PTR(1),
	[SYS___fstat50]		= I486_PTR(1),
	[SYS___statvfs190]	= I486_PTR(0) | I486_PTR(1),
	[SYS___fstatvfs190]	= I486_PTR(1),
	/*
	 * Path-form syscalls that are already routed to the kernel's
	 * sys_* in wasm_user_svc() but whose path slot was never listed
	 * here: the kernel namei()'s an untranslated guest address, reads
	 * garbage and fails ENOENT.  Visible at boot as chmod's "chmod:
	 * /dev/null: No such file or directory" and as the MAKEDEV/pax
	 * flood for /dev/fd ("Cannot create", "Cannot set file uid/gid
	 * of", "Access/modification time set failed" -- mknod, chown and
	 * lutimes respectively).
	 *
	 * Only namei'd path slots belong here.  A slot the kernel hands
	 * to copyin()/copyout() must NOT be listed: those already resolve
	 * a guest address (which is why getgroups() reports the right
	 * groups with no entry), so translating one gives the kernel an
	 * address it resolves a second time, and it then reads or writes
	 * hbase-vbase bytes away from the intended object -- seen as a
	 * freshly exec'd binary dying in ld.elf_so with %ebx = 0 while
	 * jumping through its PLT.  A struct the kernel dereferences
	 * (fcntl's struct flock, whose off_t also differs in alignment
	 * between i386 and wasm32) needs a real marshal, not an entry
	 * here.
	 */
	[SYS_chmod]		= I486_PTR(0),
	[SYS_lchmod]		= I486_PTR(0),
	[SYS_chown]		= I486_PTR(0),
	[SYS_lchown]		= I486_PTR(0),
	[SYS___mknod50]		= I486_PTR(0),
	[SYS_mknodat]		= I486_PTR(1),	/* slot 0 is the dirfd */
	[SYS___lutimes50]	= I486_PTR(0),	/* slot 1 is the timeval:
						 * copyin, already resolved */
	/* wait6(idtype, id, status, options, rusage, rusage_info) */
	[SYS_wait6]		= I486_PTR(2) | I486_PTR(4) | I486_PTR(5),
	[SYS___wait450]		= I486_PTR(1) | I486_PTR(3),
	[SYS___sysctl]		= I486_PTR(0) | I486_PTR(2) |
				  I486_PTR(3) | I486_PTR(4),
	[SYS_getrlimit]		= I486_PTR(1),
	[SYS_setrlimit]		= I486_PTR(1),
	[SYS___sigprocmask14]	= I486_PTR(1) | I486_PTR(2),
	[SYS___clock_gettime50]	= I486_PTR(1),
	[SYS___gettimeofday50]	= I486_PTR(0) | I486_PTR(1),
	[SYS___nanosleep50]	= I486_PTR(0) | I486_PTR(1),
	[SYS_lpathconf]		= I486_PTR(0),
	[SYS_pread]		= I486_PTR(1),
	[SYS___acl_get_link]	= I486_PTR(0) | I486_PTR(2),
	/* __mount50(name, path, flags, data): the fstype name, mount point and
	 * fs-specific data are guest pointers; without translation the kernel
	 * reads them as host addresses and returns EINVAL (mount_tmpfs et al.
	 * are i486 binaries, unlike the wasm32 svc path where guest==host). */
	[SYS___mount50]		= I486_PTR(0) | I486_PTR(1) | I486_PTR(3),
	[SYS_unmount]		= I486_PTR(0),
	/*
	 * Unix-domain sockets + pipe2 + getvfsstat, routed to the kernel's
	 * sys_* in wasm_user_svc().  sockaddr/iovec/optval/statvfs are guest
	 * pointers (translated here); the structs are ABI-identical between
	 * i386 and wasm32 (no 64-bit fields), so the kernel's copyin/copyout
	 * (plain memcpy) reads them directly.  socket30/listen/kqueue take no
	 * pointer args and need no entry.  kevent (svc 345) is NOT here: its
	 * struct kevent100 ABI differs from the kernel's and needs marshalling.
	 */
	[SYS_bind]		= I486_PTR(1),
	[SYS_connect]		= I486_PTR(1),
	[SYS_accept]		= I486_PTR(1) | I486_PTR(2),
	[SYS_paccept]		= I486_PTR(1) | I486_PTR(2) | I486_PTR(3),
	[SYS_sendto]		= I486_PTR(1) | I486_PTR(4),
	[SYS_recvfrom]		= I486_PTR(1) | I486_PTR(4) | I486_PTR(5),
	[SYS_getsockname]	= I486_PTR(1) | I486_PTR(2),
	[SYS_getpeername]	= I486_PTR(1) | I486_PTR(2),
	[SYS_setsockopt]	= I486_PTR(3),
	[SYS_getsockopt]	= I486_PTR(3) | I486_PTR(4),
	[SYS_socketpair]	= I486_PTR(3),
	[SYS_pipe2]		= I486_PTR(0),
	[SYS___getvfsstat90]	= I486_PTR(0),
	[SYS_poll]		= I486_PTR(0),
	/* __pollts50(fds, nfds, ts, mask): pollfd array and timespec are
	 * guest pointers; without this ssh's KEX-timeout poll reads a bogus
	 * fd array and never sees readable socket data.  Slot 3 (sigset) is
	 * deliberately NOT listed: it reaches copyin(), which already
	 * resolves guest addresses (see the note above the path entries). */
	[SYS___pollts50]	= I486_PTR(0) | I486_PTR(2),
	/* __kevent100(fd, changelist, nchanges, eventlist, nevents, timeout):
	 * struct kevent and timespec are byte-identical i386<->wasm32
	 * (32-bit pointers, 64-bit time_t) and the kernel's copyin/copyout
	 * are plain memcpy, so the lists pass through untranslated apart
	 * from the guest->host pointer translation this mask performs. */
	[SYS___kevent100]	= I486_PTR(1) | I486_PTR(3) | I486_PTR(5),
	[SYS_pathconf]		= I486_PTR(0),
	/* __pselect50(nd, in, ou, ex, ts, mask): the three fd_sets and the
	 * timespec are guest pointers.  The fd_set words are 32-bit
	 * fd_mask on i386, same as this kernel, so the pselect case in
	 * wasm_loader.c scans them directly.  Slot 5 (mask) is dropped. */
	[SYS___pselect50]	= I486_PTR(1) | I486_PTR(2) | I486_PTR(3) |
				    I486_PTR(4),
	/* __select50(nd, in, ou, ex, tv): same guest-pointer shape as
	 * __pselect50 (three fd_sets and a timeout).  Handled by the
	 * shared fd_set<->pollfd path (wasm_fdset_poll) in wasm_loader.c. */
	[SYS___select50]	= I486_PTR(1) | I486_PTR(2) | I486_PTR(3) |
				    I486_PTR(4),
	/* POSIX per-process interval timers, stubbed in wasm_loader.c
	 * (see SYS_timer_create there).  Translate only the slot each
	 * writes through: timer_create's &timerid out param, settime's
	 * ovalue, gettime's value.  timer_delete's id is a plain int. */
	[SYS_timer_create]	= I486_PTR(2),
	[SYS___timer_settime50]	= I486_PTR(3),
	[SYS___timer_gettime50]	= I486_PTR(1),
};

/*
 * Cooperative slice budget: i486_run stops after this many guest
 * instructions so a compute-bound or busy-retrying child yields the slice
 * (WASM_YIELD) and the host round-robin can run others.  Large enough that
 * ordinary commands finish in a few slices; small enough to bound a spin.
 */
#define	WASM_SLICE_STEPS	200000u

static int i486_trace_nr;
static int i486_trace_budget = 0;	/* >0: trace next N syscalls (debug aid) */
static int i486_trace_on;

static void
wasm_i486_ret2(struct i486_vm *vm, int rv, uint32_t rv1)
{

	if (i486_trace_on)
		printf("[svc %d pid %d] -> %d ebx=%08x\n", i486_trace_nr,
		    curlwp->l_proc->p_pid, rv,
		    vm->s.regs[R_EBX]);
	if (rv < 0) {
		vm->s.regs[R_EAX] = (uint32_t)(-rv);
		vm->s.eflags |= I486_CF;
		return;
	}
	vm->s.regs[R_EAX] = (uint32_t)rv;
	vm->s.regs[R_EDX] = rv1;	/* kernel sets RDX = rval[1] */
	vm->s.eflags &= ~I486_CF;
}

static void
wasm_i486_ret(struct i486_vm *vm, int rv)
{

	wasm_i486_ret2(vm, rv, 0);
}

/*
 * Deliver signo to the running guest by synchronously calling its
 * installed handler.  The epoch model has no asynchronous signal
 * delivery, so a shell that blocks SIGCHLD, forks, then sigsuspends
 * to await the child would otherwise spin forever: instead we save the
 * interrupted context and jump to the handler with a cdecl frame
 * (signo arg + sentinel return address).  When the handler returns to
 * the sentinel, i486_run restores the saved context and reports the
 * interrupted syscall as EINTR.  Only plain (non SA_SIGINFO) handlers
 * are supported, which is what the shell installs.
 */
/*
 * What an interrupted call does after its handler returns, decided at the
 * guest syscall boundary -- the epoch model's stand-in for the kernel's
 * ERESTART-vs-EINTR split.  The reference turns a signal into EINTR only for a
 * call that actually reached a sig-sleep; here that call has not run yet, so:
 *   - the poll/select/kevent/sigsuspend multiplexors and the wait syscalls are
 *     never restarted (POSIX and sys_select.c): they report EINTR so the
 *     caller re-checks.  For wait4/wait6 this is what lets a shell whose
 *     asynchronous SIGCHLD reaper already consumed a child's job-stop still
 *     notice it: the reaper handler runs first at this boundary (it is woken by
 *     the CLD_STOPPED post) and steals the stop from the blocking foreground
 *     wait, so the wait can no longer return it.  Reporting EINTR makes bash's
 *     waitchld see the interruption, find the status its handler recorded, and
 *     walk to the prompt to print [1]+Stopped.  Restarting the wait instead
 *     re-runs it, finds the stop already reported, and re-blocks into an
 *     un-wakeable state -- the ^Z notice never prints without a further key.
 *   - a restartable slow-I/O call restarts iff its handler set SA_RESTART
 *     (bash sets it for SIGCHLD, not for SIGINT, so ^C still aborts a read);
 *   - every other (fast) call simply runs after the handler -- a non-sleeping
 *     syscall is never interrupted, so delivering on return must not destroy
 *     its result (this is what let a SIGCHLD storm EINTR open()/glob() and
 *     abort .bashoupi).
 */
static int
i486_boundary_restart(int nr, int sig, uint32_t sig_restart)
{

	switch (nr) {
	case SYS_poll: case SYS___pollts50:
	case SYS___select50: case SYS___pselect50: case SYS___kevent100:
	case SYS___sigsuspend14:
	case SYS___wait450: case SYS_wait6:
		return 0;
	case SYS_read: case SYS_write:
	case SYS_readv: case SYS_writev:
	case SYS_ioctl:
	case SYS_recvmsg: case SYS_sendmsg:
	case SYS_recvfrom: case SYS_sendto:
		return (sig_restart & (1u << sig)) ? 1 : 0;
	default:
		return 1;
	}
}

static void
i486_deliver_signal(struct i486_vm *vm, int signo, int restart)
{
	uint32_t sp = vm->s.regs[R_ESP];

	vm->sig_save = vm->s;
	vm->sig_restart_now = restart;
	if (i486_wr32(vm, sp - 4, (uint32_t)signo) != 0 ||
	    i486_wr32(vm, sp - 8, I486_SIGRET) != 0) {
		/* no stack room: drop the signal, resume as EINTR */
		wasm_i486_ret(vm, -EINTR);
		return;
	}
	vm->s.regs[R_ESP] = sp - 8;
	vm->s.eip = vm->sig_handler[signo];
	vm->sig_return_eip = I486_SIGRET;

	/*
	 * POSIX: the delivered signal is blocked for the duration of its
	 * handler.  Save the proc's authoritative mask once (nested
	 * deliveries keep the outer save, mirroring the single-slot sig_save
	 * the sentinel serialises) and add signo, so a handler that raises
	 * its own signal -- bash's WCE kill-self from inside the SIGINT
	 * handler -- defers to after the sentinel restore instead of
	 * re-entering the handler mid-readline.  The drain and the runnable
	 * gate both read this same mask home.
	 */
	_Static_assert(sizeof(sigset_t) == sizeof(vm->sig_mask_save),
	    "sig_mask_save must cover sigset_t");
	{
		sigset_t *home = wasm_mask_home(curlwp->l_proc);
		sigset_t *m = home != NULL ? home : &curlwp->l_sigmask;

		if (!vm->sig_mask_armed) {
			memcpy(vm->sig_mask_save, (const uint32_t *)m,
			    sizeof(vm->sig_mask_save));
			vm->sig_mask_armed = 1;
		}
		sigaddset(m, signo);
	}
}

void
i486_restore_sigmask(struct i486_vm *vm)
{
	sigset_t *home;
	sigset_t *m;

	if (!vm->sig_mask_armed)
		return;
	home = wasm_mask_home(curlwp->l_proc);
	m = home != NULL ? home : &curlwp->l_sigmask;
	memcpy((uint32_t *)m, vm->sig_mask_save, sizeof(vm->sig_mask_save));
	vm->sig_mask_armed = 0;
}

/*
 * wasm_i486_sigchld_before_block: poll-shim hook (wasm_loader.c).  The
 * epoch model only hands out SIGCHLD on the sigsuspend service, but a
 * server that reaps from its poll loop (tmux, sshd) never sigsuspends:
 * without synthesis here its dead children are never reaped and the
 * clients they were serving hang in poll forever.  If the running child
 * is an i486 guest with a real (non-IGN, non-DFL) SIGCHLD handler and
 * an unreaped child death, run the handler synchronously and return 1:
 * the caller (the poll shim) must then abandon the svc with
 * WASM_SIGDELIVERED so no register write clobbers the handler jump; the
 * handler's return via the SIGRET sentinel reports the svc as EINTR, the
 * guest re-polls, and by then the reap has answered the blocked peer.
 */
int
wasm_i486_sigchld_before_block(int restartable)
{
	struct i486_vm *vm = wasm_current_i486();

	if (vm == NULL || vm->sig_handler[SIGCHLD] <= 1 ||
	    wasm_child_exited_count() <= 0)
		return (0);
	/*
	 * Run the guest's SIGCHLD handler synchronously.  Whether the blocked
	 * call restarts on handler return is decided here, by the caller's own
	 * class: read/write pass restartable=1, the poll/kevent/select
	 * multiplexors pass 0 (POSIX: never restarted, always EINTR so the
	 * reaper's loop re-checks).  Even a restartable call only restarts if
	 * its SIGCHLD handler was installed with SA_RESTART (bash does), so a
	 * child's death no longer surfaces EINTR on a prompt or
	 * command-substitution read -- the bug that bricked the powerline pane.
	 */
	i486_deliver_signal(vm, SIGCHLD,
	    restartable && (vm->sig_restart & (1u << SIGCHLD)));
	return (1);
}

/*
 * Guest brk heap: image end .. image end + reserve.
 */
static int
i486_brk(struct wasm_i486_task *t, uint32_t nb)
{

	nb = (nb + 0xfff) & ~0xfff;
	if (nb == 0)
		return (int)t->break_cur;
	if (nb < t->vm.img_end || nb > t->break_max)
		return -ENOMEM;
	if (nb > t->break_cur)
		memset(i486_h(&t->vm.m, t->break_cur), 0, nb - t->break_cur);
	t->break_cur = nb;
	return (int)nb;
}

/*
 * Guest mmap.  Anonymous mappings (fd < 0) bump-allocate from the arena
 * between the brk reserve and the stack guard.  File mappings (fd >= 0,
 * used by ld.elf_so to load shared libraries) read the file's bytes
 * straight into the guest region with vn_rdwr.  MAP_FIXED maps at a
 * caller-chosen address: ld.elf_so first reserves an anonymous span, then
 * MAP_FIXED-maps each PT_LOAD into it and a final anonymous span for bss.
 * Protection is advisory here (there is no MMU): every page is RWX and
 * mprotect is a no-op, so ld.elf_so's GOT-writable / RELRO mprotect calls
 * are harmless.  MAP_ALIGNED is honored: libc's startup stack mmap asks
 * for a 4 MB region at 2 MB alignment and rejects anything else.
 */
static int
i486_mmap(struct wasm_i486_task *t, uint32_t addr, uint32_t len,
    uint32_t prot, uint32_t flags, int fd, uint32_t off)
{
	struct i486_mem *m = &t->vm.m;
	uint32_t va, al;
	unsigned lg = (flags >> 24) & 0xff;
	uint8_t *h;

	len = (len + 0xfff) & ~0xfff;
	if (len == 0)
		return -EINVAL;

	if (flags & MAP_FIXED) {
		va = addr & ~0xfffu;
	} else {
		al = lg > 12 ? 1u << lg : 0x1000u;
		va = (t->vm.mmap_cur + al - 1) & ~(al - 1);
		if (va + len > t->vm.mmap_end)
			return -ENOMEM;
		t->vm.mmap_cur = va + len;
	}
	h = i486_h(m, va);
	if (h == NULL || i486_h(m, va + len - 1) == NULL)
		return -ENOMEM;
	memset(h, 0, len);

	if (fd >= 0) {
		struct file *fp = fd_getfile(fd);
		size_t resid = 0;
		int error;

		if (fp == NULL || fp->f_type != DTYPE_VNODE) {
			if (fp != NULL)
				fd_putfile(fd);
			return -EINVAL;
		}
		error = vn_rdwr(UIO_READ, fp->f_vnode, h, len, (off_t)off,
		    UIO_SYSSPACE, IO_NODELOCKED, kauth_cred_get(), &resid,
		    curlwp);
		fd_putfile(fd);
		if (error != 0)
			return -error;
		/* bytes past EOF stay zero (segment bss tail) */
	}
	return (int)va;
}

/*
 * Record the exec'd program's basename in p_comm so ps/top report the
 * real command name.  fork() copies the parent's p_comm (it lives in the
 * p_startcopy..p_endcopy region) and our exec reloads the image in place
 * without going through the kernel's execve1(), so without this every
 * child keeps the inherited name ("init") forever.
 */
static void
i486_set_pcomm(const char *path)
{
	struct proc *p = curlwp->l_proc;
	const char *base = strrchr(path, '/');

	base = (base != NULL) ? base + 1 : path;
	memset(p->p_comm, 0, sizeof(p->p_comm));
	strlcpy(p->p_comm, base, sizeof(p->p_comm));
}

/*
 * Duplicate a string into a 256-byte kernel allocation, matching the
 * kmem_free size used for execve argv/envp strings.
 */
static char *
i486_kstrdup(const char *s)
{
	char *k = kmem_alloc(256, KM_SLEEP);

	strlcpy(k, s, 256);
	return k;
}

/*
 * Parse a "#! interpreter [arg]" shebang line.  Returns 0 on success.
 * Everything after the interpreter name is passed as ONE argument
 * (historical semantics, same as the kernel's exec_script.c); iarg is
 * empty when the line carries none.
 */
static int
i486_parse_shebang(const char *buf, size_t size, char *interp, size_t ilen,
    char *iarg, size_t alen)
{
	const char *end = buf + (size < 256 ? size : 256);
	const char *cp, *s, *e;
	size_t n;

	if (size < 2 || memcmp(buf, "#!", 2) != 0)
		return ENOEXEC;
	for (cp = buf + 2; cp < end && *cp != '\n'; cp++)
		;
	if (cp >= end)
		return ENOEXEC;		/* unterminated: let the shell try */
	for (s = buf + 2; s < cp && (*s == ' ' || *s == '\t'); s++)
		;
	for (e = s; e < cp && *e != ' ' && *e != '\t'; e++)
		;
	n = (size_t)(e - s);
	if (n == 0 || n >= ilen)
		return ENOEXEC;
	memcpy(interp, s, n);
	interp[n] = '\0';
	for (s = e; s < cp && (*s == ' ' || *s == '\t'); s++)
		;
	n = (size_t)(cp - s);
	if (n >= alen)
		n = alen - 1;
	memcpy(iarg, s, n);
	iarg[n] = '\0';
	return 0;
}

/*
 * execve: reload this task in place from the named binary.  argv and
 * envp are guest pointer arrays; strings are copied out before the
 * old image is replaced.  Returns 0 (guest continues as the new
 * program) or a negative errno (guest continues unchanged).
 *
 * "#!" scripts: guest execve never goes through the kernel's
 * execve1()/execsw loop (where exec_script.c would handle them), so
 * expand the shebang here: the interpreter replaces the script and the
 * script path is spliced into argv behind it, exactly as exec_script.c
 * does.  The interpreter may itself be a script; bounded to 4 rounds.
 */
/*
 * Mirror the MI credexec() set[ug]id handling (kern_exec.c) for the
 * interpreter's in-place execve, which reloads the image without going
 * through execve1()/exec_run().  Without this a set-id binary exec'd by the
 * (non-root) guest shell keeps the caller's credentials and refuses to run
 * (e.g. doas: "not installed setuid").  Look up the executed file and, if it
 * is set-id -- not on a MNT_NOSUID mount, and not a "#!" script, since
 * NetBSD ignores [ug]id on scripts -- copy the credential, switch euid/egid
 * to the file owner, sync the saved ids, mark P_SUGID (which is what
 * issetugid(2) reports) and publish the new master credential.  Best effort:
 * any lookup error leaves the just-loaded program on the inherited cred.
 */
static void
i486_exec_setattr(struct lwp *l, const char *path, int is_script)
{
	struct proc *p = l->l_proc;
	struct nameidata nd;
	struct pathbuf *pb;
	struct vnode *vp;
	struct vattr va;
	int error;

	if (is_script)
		return;

	pb = pathbuf_create(path);
	if (pb == NULL)
		return;
	NDINIT(&nd, LOOKUP, FOLLOW | LOCKLEAF, pb);
	error = namei(&nd);
	pathbuf_destroy(pb);
	if (error != 0)
		return;
	vp = nd.ni_vp;
	error = VOP_GETATTR(vp, &va, l->l_cred);
	if (error == 0 && vp->v_mount != NULL &&
	    (vp->v_mount->mnt_flag & MNT_NOSUID) != 0)
		va.va_mode &= ~(S_ISUID | S_ISGID);
	vput(vp);
	if (error != 0)
		return;

	if ((p->p_slflag & PSL_TRACED) == 0 &&
	    (((va.va_mode & S_ISUID) != 0 &&
	      kauth_cred_geteuid(l->l_cred) != va.va_uid) ||
	     ((va.va_mode & S_ISGID) != 0 &&
	      kauth_cred_getegid(l->l_cred) != va.va_gid))) {
		proc_crmod_enter();
		proc_crmod_leave(NULL, NULL, true);
		l->l_cred = kauth_cred_copy(l->l_cred);
		if (va.va_mode & S_ISUID)
			kauth_cred_seteuid(l->l_cred, va.va_uid);
		if (va.va_mode & S_ISGID)
			kauth_cred_setegid(l->l_cred, va.va_gid);
	} else if (kauth_cred_geteuid(l->l_cred) == kauth_cred_getuid(l->l_cred) &&
	    kauth_cred_getegid(l->l_cred) == kauth_cred_getgid(l->l_cred)) {
		p->p_flag &= ~PK_SUGID;
	}

	if (kauth_cred_geteuid(l->l_cred) != kauth_cred_getsvuid(l->l_cred) ||
	    kauth_cred_getegid(l->l_cred) != kauth_cred_getsvgid(l->l_cred)) {
		l->l_cred = kauth_cred_copy(l->l_cred);
		kauth_cred_setsvuid(l->l_cred, kauth_cred_geteuid(l->l_cred));
		kauth_cred_setsvgid(l->l_cred, kauth_cred_getegid(l->l_cred));
	}

	if (l->l_cred != p->p_cred) {
		kauth_cred_t ocred;
		mutex_enter(p->p_lock);
		ocred = p->p_cred;
		p->p_cred = kauth_cred_hold(l->l_cred);
		mutex_exit(p->p_lock);
		kauth_cred_free(ocred);
	}
}

static int
i486_execve(struct wasm_i486_task *t, const uint32_t *a)
{
	struct i486_vm *vm = &t->vm;
	char *kargv[I486_ARGC_MAX + 1], *kenvp[I486_ENVC_MAX + 1];
	char path[256], interp[256], iarg[256];
	void *buf = NULL;
	size_t size = 0;
	uint32_t p;
	int i, m, n, argc, error, script = 0;

	if (!i486_str(vm, a[0], path, sizeof(path)))
		return -ENAMETOOLONG;
	n = 0;
	if (a[1] != 0) {
		for (; n < I486_ARGC_MAX; n++) {
			if (i486_rd32(vm, a[1] + 4 * n, &p) != 0 || p == 0)
				break;
			kargv[n] = kmem_alloc(256, KM_SLEEP);
			if (!i486_str(vm, p, kargv[n], 256)) {
				kargv[n][0] = 0;
			}
		}
	}
	kargv[n] = NULL;
	argc = n;
	n = 0;
	if (a[2] != 0) {
		for (; n < I486_ENVC_MAX; n++) {
			if (i486_rd32(vm, a[2] + 4 * n, &p) != 0 || p == 0)
				break;
			kenvp[n] = kmem_alloc(256, KM_SLEEP);
			if (!i486_str(vm, p, kenvp[n], 256))
				kenvp[n][0] = 0;
		}
	}
	kenvp[n] = NULL;

	error = wasm_read_file(path, &buf, &size);
	if (error != 0) {
		error = -error;
		goto out;
	}

	for (n = 0; n < 4; n++) {
		char *nargv[I486_ARGC_MAX + 1];
		void *nbuf;
		size_t nsize;

		if (size < 2 || memcmp(buf, "#!", 2) != 0)
			break;
		if (i486_parse_shebang(buf, size, interp, sizeof(interp),
		    iarg, sizeof(iarg)) != 0) {
			error = -ENOEXEC;
			goto out;
		}
		script = 1;
		m = 0;
		nargv[m++] = i486_kstrdup(interp);
		if (iarg[0] != '\0' && m < I486_ARGC_MAX)
			nargv[m++] = i486_kstrdup(iarg);
		if (m < I486_ARGC_MAX)
			nargv[m++] = i486_kstrdup(path);
		for (i = 1; i < argc && m < I486_ARGC_MAX; i++)
			nargv[m++] = i486_kstrdup(kargv[i]);
		nargv[m] = NULL;
		error = wasm_read_file(interp, &nbuf, &nsize);
		if (error != 0) {
			for (i = 0; i < m; i++)
				kmem_free(nargv[i], 256);
			error = -error;
			goto out;
		}
		for (i = 0; kargv[i] != NULL; i++)
			kmem_free(kargv[i], 256);
		for (i = 0; i <= m; i++)
			kargv[i] = nargv[i];
		argc = m;
		kmem_free(buf, size);
		buf = nbuf;
		size = nsize;
		strlcpy(path, interp, sizeof(path));
	}

	error = wasm_i486_reload(t, buf, size, kargv, kenvp, path);
	if (error == 0) {
		struct proc *xp = curlwp->l_proc;

		i486_set_pcomm(path);
		i486_exec_setattr(curlwp, path, script);
		/*
		 * Mirror execve(2): publish the executed image in p_path so
		 * sysctl KERN_PROC_PATHNAME (libuv uv_exepath(), and anything
		 * that re-execs its own binary) reports the running program.
		 * Without this p_path stayed "/sbin/init" from boot, so nvim's
		 * uv_spawn re-exec'd /sbin/init and aborted its TUI.
		 */
		if (xp->p_path != NULL)
			kmem_strfree(xp->p_path);
		xp->p_path = kmem_strdupsize(path, NULL, KM_SLEEP);
	}
out:
	if (buf != NULL)
		kmem_free(buf, size);
	for (i = 0; kargv[i] != NULL; i++)
		kmem_free(kargv[i], 256);
	for (i = 0; kenvp[i] != NULL; i++)
		kmem_free(kenvp[i], 256);
	return error;		/* 0 or negative errno from reload */
}

/* Host-driven timed sleep: suspends the epoch for usec microseconds
 * (JSPI Suspending import; see wasmrun/run.mjs, webboot kernel_worker.js). */
void	wasm_host_sleep(uint32_t)
    __attribute__((import_module("host"), import_name("sleep")));

/*
 * Console terminal size, reported to guest programs through the faked
 * TIOCGWINSZ ioctl below.  The host (browser/node terminal) pushes the
 * real window size via wasm_console_set_winsize() on startup and on every
 * resize; the 80x24 default matches the xterm.js initial grid.  The epoch
 * model has no async signals, so a resize only affects commands started
 * after it (no SIGWINCH is delivered to a running command).
 */
static uint32_t i486_tty_cols = 80;
static uint32_t i486_tty_rows = 24;

int	wasm_console_set_winsize(int, int);	/* exported (--export-all) */
int
wasm_console_set_winsize(int cols, int rows)
{

	if (cols >= 1 && cols <= 4096)
		i486_tty_cols = (uint32_t)cols;
	if (rows >= 1 && rows <= 4096)
		i486_tty_rows = (uint32_t)rows;
	return 0;
}

/*
 * Translate a guest struct msghdr's nested pointers (address, iovec array
 * and each buffer, control data) to host addresses so the kernel's
 * sendmsg/recvmsg -- which copyin/copyout through identity memcpy -- read
 * and write the right memory.  The msghdr and its iovec array are copied
 * out of the guest so its struct is left intact.  The iovec array lands in
 * the caller's stack buffer when it fits, otherwise in a heap allocation
 * reported through *heapp (the caller frees it once the syscall returns);
 * a guest may legitimately send up to IOV_MAX segments, so a fixed stack
 * array cannot be its only home.  Returns 0 or an errno.
 */
static int
i486_msghdr_to_host(struct i486_vm *vm, uint32_t gva, struct msghdr *out,
    struct iovec *iovbuf, int iovcap, void **heapp)
{
	struct msghdr *gm = (struct msghdr *)i486_h(&vm->m, gva);
	struct iovec *giov, *dst;
	size_t iovsz = 0;
	int i;

	*heapp = NULL;
	if (gm == NULL)
		return EFAULT;
	*out = *gm;
	if (out->msg_name != NULL) {
		out->msg_name = i486_h(&vm->m,
		    (uint32_t)(uintptr_t)out->msg_name);
		if (out->msg_name == NULL)
			return EFAULT;
	}
	if (out->msg_control != NULL) {
		out->msg_control = i486_h(&vm->m,
		    (uint32_t)(uintptr_t)out->msg_control);
		if (out->msg_control == NULL)
			return EFAULT;
	}
	if (out->msg_iov != NULL && out->msg_iovlen > 0) {
		if ((unsigned int)out->msg_iovlen > IOV_MAX)
			return EINVAL;
		giov = (struct iovec *)i486_h(&vm->m,
		    (uint32_t)(uintptr_t)out->msg_iov);
		if (giov == NULL)
			return EFAULT;
		iovsz = sizeof(*dst) * (size_t)out->msg_iovlen;
		if (out->msg_iovlen <= iovcap)
			dst = iovbuf;
		else {
			dst = kmem_alloc(iovsz, KM_SLEEP);
			*heapp = dst;
		}
		for (i = 0; i < out->msg_iovlen; i++) {
			dst[i] = giov[i];
			if (dst[i].iov_base != NULL) {
				dst[i].iov_base = i486_h(&vm->m,
				    (uint32_t)(uintptr_t)dst[i].iov_base);
				if (dst[i].iov_base == NULL)
					goto bad;
			}
		}
		out->msg_iov = dst;
	}
	return 0;
bad:
	if (*heapp != NULL) {
		kmem_free(*heapp, iovsz);
		*heapp = NULL;
	}
	return EFAULT;
}

/*
 * Translate a guest readv/writev iovec array: copy it out of the guest and
 * map each iov_base to a host address, so the kernel's sys_readv/sys_writev
 * -- which copyin/copyout through identity memcpy -- read and write the
 * right memory.  The array lands in the caller's stack buffer when it fits,
 * otherwise in a heap allocation reported through *heapp (the caller frees
 * it once the syscall returns).  *iovpp receives the host array (NULL when
 * iovcnt <= 0).  Returns 0 or an errno.
 */
static int
i486_iovec_to_host(struct i486_vm *vm, uint32_t gva, int iovcnt,
    struct iovec *iovbuf, int iovcap, struct iovec **iovpp, void **heapp)
{
	struct iovec *giov, *dst;
	size_t iovsz;
	int i;

	*heapp = NULL;
	if (iovcnt <= 0) {
		*iovpp = NULL;
		return 0;
	}
	if ((unsigned int)iovcnt > IOV_MAX)
		return EINVAL;
	giov = (struct iovec *)i486_h(&vm->m, gva);
	if (giov == NULL)
		return EFAULT;
	iovsz = sizeof(*dst) * (size_t)iovcnt;
	if (iovcnt <= iovcap)
		dst = iovbuf;
	else {
		dst = kmem_alloc(iovsz, KM_SLEEP);
		*heapp = dst;
	}
	for (i = 0; i < iovcnt; i++) {
		dst[i] = giov[i];
		if (dst[i].iov_base != NULL) {
			dst[i].iov_base = i486_h(&vm->m,
			    (uint32_t)(uintptr_t)dst[i].iov_base);
			if (dst[i].iov_base == NULL) {
				if (*heapp != NULL) {
					kmem_free(*heapp, iovsz);
					*heapp = NULL;
				}
				return EFAULT;
			}
		}
	}
	*iovpp = dst;
	return 0;
}

/*
 * True if fd refers to a pty master or slave.  TIOCPTMGET's ptm->allocvp
 * creates both as vnodes on the ptyfs mount, so the mount's fstype names
 * them.  The ioctl shim routes these fds' ioctls to the real kernel so the
 * pty's tty layer handles termios, window size and the controlling-terminal
 * state; the nullcons console and every other fd keep the shim's emulation.
 */
static bool
i486_fd_is_ptyfs(int fd)
{
	struct file *fp;
	bool r = false;

	if (fd < 0)
		return false;
	fp = fd_getfile(fd);
	if (fp != NULL) {
		struct vnode *vp = fp->f_vnode;
		if (vp != NULL && vp->v_mount != NULL &&
		    strcmp(vp->v_mount->mnt_stat.f_fstypename, "ptyfs") == 0)
			r = true;
		fd_putfile(fd);
	}
	return r;
}

/*
 * True if fd refers to the null console: /dev/console and /dev/tty are
 * both mknod'd to cn_tab->cn_dev by the /dev seeding (single-terminal
 * system), so their vnodes are the VCHR carrying that dev_t.  The ioctl
 * shim emulates termios/window-size/fg-pgrp on these fds and must NOT
 * answer for any other fd: answering for all fds makes every fd look
 * like a tty (isatty(/dev/null) == true) and makes ttyname(3) -- which
 * first issues ioctl(TIOCPTSNAME) and copies struct ptmget.sn on
 * success -- return the empty string everywhere, which tmux's
 * server_client_open() reads as "client tty equals my own tty" and it
 * refuses its own terminal: "open terminal failed: can't use ".
 */
static bool
i486_fd_is_console(int fd)
{
	struct file *fp;
	bool r = false;

	if (fd < 0)
		return false;
	fp = fd_getfile(fd);
	if (fp != NULL) {
		struct vnode *vp = fp->f_vnode;

		if (vp != NULL && vp->v_type == VCHR) {
			struct vattr va;
			extern const struct cdevsw ctty_cdevsw;

			/*
			 * /dev/tty is the ctty node.  For a process with no
			 * controlling terminal (init, the console shells, and
			 * setsid/cron jobs -- PL_CONTROLT clear) keep it
			 * behaving as the console here too, so the shim's
			 * job-control/termios ioctl emulation (sh(1)/ksh(1)
			 * j_init tcgetpgrp, tmux tcsetattr) still applies,
			 * exactly as when /dev/tty was mknod'd to cn_dev.  A
			 * process that does hold a ctty (a tmux pane) must NOT
			 * be treated as the console: its /dev/tty ioctls go to
			 * the real pty.  Only the ioctl dispatch consults this;
			 * the kernel read/write path stays on the ctty fallback.
			 */
			if (VOP_GETATTR(vp, &va, curlwp->l_cred) == 0) {
				if (va.va_rdev == cn_tab->cn_dev)
					r = true;
				else if ((curlwp->l_proc->p_lflag &
				    PL_CONTROLT) == 0 &&
				    cdevsw_lookup(va.va_rdev) == &ctty_cdevsw)
					r = true;
			}
		}
		fd_putfile(fd);
	}
	return r;
}

/*
 * True if fd is the /dev/tty ctty node and the caller holds a controlling
 * terminal, i.e. the ctty driver will resolve it to the caller's real pty.
 * The exact complement of the ctty branch in i486_fd_is_console() (same
 * PL_CONTROLT discriminator), so a /dev/tty fd is answered by the console
 * emulation here iff it is not ctl-resolved, and vice versa.  Such fds
 * must take the pty ioctl route -- real svc plus the TIOCSETAW/AF
 * downgrade -- because readpassphrase(3) (ssh's host-key and password
 * prompts, ssh-keygen -p) issues tcsetattr(TCSAFLUSH) on /dev/tty before
 * it writes its prompt: the raw TIOCSETAF waits in the tty layer for an
 * output drain that nothing in the epoch model ever finishes, so the
 * prompt never appears and the job is unkillable while the wedge spins
 * the pump at full tilt.
 */
static bool
i486_fd_is_ctl_ctty(int fd)
{
	struct file *fp;
	bool r = false;

	if (fd < 0 || (curlwp->l_proc->p_lflag & PL_CONTROLT) == 0)
		return false;
	fp = fd_getfile(fd);
	if (fp != NULL) {
		struct vnode *vp = fp->f_vnode;

		if (vp != NULL && vp->v_type == VCHR) {
			struct vattr va;
			extern const struct cdevsw ctty_cdevsw;

			if (VOP_GETATTR(vp, &va, curlwp->l_cred) == 0 &&
			    cdevsw_lookup(va.va_rdev) == &ctty_cdevsw)
				r = true;
		}
		fd_putfile(fd);
	}
	return r;
}

static void
wasm_i486_syscall(struct i486_vm *vm)
{
	uint32_t esp = vm->s.regs[R_ESP];
	struct wasm_i486_task *t = (struct wasm_i486_task *)vm;
	uint32_t args[8];
	char *kargv[WASM_SPAWN_ARGC_MAX + 1];
	int nr = (int)vm->s.regs[R_EAX];
	uint8_t mask;
	uint32_t *ap, *av;
	int rv, i;

	/* Keep the host-backed clock's timehands fresh (see clock.c). */
	wasm_clock_tick();

	/*
	 * Ctrl-C pending for this child (set by the console line discipline
	 * via wasm_fg_intr).  Checked here, at every guest syscall boundary,
	 * because the epoch model cannot preempt a slice mid-instruction.
	 * Honour the guest's own SIGINT disposition rather than force a death:
	 * with job control off the shell shields its own SIGINT while a job
	 * runs, so a blind kill would destroy the session.  SIG_DFL dies (the
	 * parent's wait reports WIFSIGNALED); SIG_IGN is dropped and the
	 * syscall proceeds; a real handler is delivered now, and its return
	 * via the SIGRET sentinel reports this syscall as EINTR exactly like a
	 * signal that interrupted it.
	 */
	switch (wasm_child_sigterm_check()) {
	case WASM_SIGINT_KILL:
		vm->stop = 1;
		return;
	case WASM_SIGINT_HANDLER:
		i486_deliver_signal(vm, SIGINT,
		    i486_boundary_restart(nr, SIGINT, vm->sig_restart));
		return;
	default:
		break;			/* NONE or IGNORE: run the syscall */
	}

	/*
	 * A native signal (SIGINT/SIGQUIT/SIGTSTP/SIGSTOP/SIGCONT/SIGTERM/
	 * SIGHUP) that the tty ISIG or a kill(2) posted to this task -- the
	 * tmux pane's ^C/^Z route, since tmux keeps the console raw and the
	 * cooked-console path above cannot reach it.  wasm_child_native_intr
	 * already applied the disposition and set any job-stop state; act on
	 * the result.  A no-op on the cooked console, where no native signal is
	 * generated.
	 */
	{
		int nsig;

		switch (wasm_child_native_intr(&nsig)) {
		case WASM_SIGINT_KILL:
			vm->stop = 1;
			return;
		case WASM_SIGINT_STOP:
			/*
			 * The child is now parked in WASM_CBLOCK_STOP (set by
			 * the drain): the pump will not reschedule it until a
			 * SIGCONT resumes it or a default-terminating signal
			 * kills it.  Rewind over the int $0x80 so the syscall it
			 * was making (e.g. a foreground sleep's nanosleep) is
			 * re-run on resume, exactly as an interrupted syscall
			 * restarts after the job is continued.
			 */
			vm->s.eip -= 2;
			vm->stop = 1;
			return;
		case WASM_SIGINT_HANDLER:
			i486_deliver_signal(vm, nsig,
			    i486_boundary_restart(nr, nsig, vm->sig_restart));
			return;
		default:
			break;		/* NONE or IGNORE: run the syscall */
		}
	}

	i486_trace_nr = nr;
	i486_trace_on = (i486_trace_budget-- > 200);
	if (i486_trace_on) {
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);

		printf("[svc %d pid %d PRE] %08x %08x %08x %08x\n", nr,
		    curlwp->l_proc->p_pid,
		    w != NULL ? w[0] : 0, w != NULL ? w[1] : 0,
		    w != NULL ? w[2] : 0, w != NULL ? w[3] : 0);
	}

	/*
	 * WASM_SYS_spawn { path, argv }: both are guest pointers and
	 * argv is an array of guest string pointers.  The parent is
	 * frozen while the child is spawned and runs, so the strings
	 * can be read in place from the guest region; only the
	 * pointers need translating.
	 */
	if (nr == WASM_SYS_spawn) {
		char *path;
		int n = 0;

		ap = (uint32_t *)i486_h(&vm->m, esp + 4);
		if (ap == NULL)
			goto efault;
		path = (char *)i486_h(&vm->m, ap[0]);
		if (path == NULL)
			goto efault;
		if (ap[1] != 0) {
			av = (uint32_t *)i486_h(&vm->m, ap[1]);
			if (av == NULL)
				goto efault;
			for (; n < WASM_SPAWN_ARGC_MAX && av[n] != 0; n++) {
				kargv[n] = (char *)i486_h(&vm->m, av[n]);
				if (kargv[n] == NULL)
					goto efault;
			}
		}
		kargv[n] = NULL;
		wasm_i486_ret(vm, wasm_child_spawn(path, n > 0 ? kargv : NULL));
		return;
	}

	/*
	 * Guest-memory-management and process-model syscalls served
	 * here rather than by the kernel's sys_* (the guest address
	 * space is this region, not a vmspace).
	 */
	switch (nr) {
	case SYS_break: {
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);
		if (w == NULL)
			goto efault;
		wasm_i486_ret(vm, i486_brk(t, w[0]));
		return;
	}
	case SYS_mmap: {
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);
		if (w == NULL)
			goto efault;
		rv = i486_mmap(t, w[0], w[1], w[2], w[3], (int)w[4], w[6]);
		wasm_i486_ret(vm, rv);
		return;
	}
	case SYS_munmap: case SYS_madvise: case SYS_mprotect:
	case SYS___msync13: case SYS___posix_fadvise50:
		/*
		 * rasctl(2) is ld.elf_so's RELRO request (make the
		 * relocated text/textdata read-only).  Page protection is
		 * stubbed here -- the guest image lives in one linear-memory
		 * region the kernel hands out as-is -- so it is a no-op like
		 * mprotect above.  Silence it: an "svc 343 unimplemented"
		 * line follows every dynamically linked command otherwise.
		 */
	case SYS_rasctl:
		wasm_i486_ret(vm, 0);
		return;
	case SYS__lwp_setprivate: {
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);
		if (w == NULL)
			goto efault;
		vm->tls_base = w[0];
		if (!t->tls_copied && t->tls_static_sz != 0 &&
		    t->tls_static_sz <= I486_TLS_MAX &&
		    i486_h(&vm->m, w[0] - t->tls_static_sz) != NULL) {
			memset(i486_h(&vm->m, w[0] - t->tls_static_sz), 0,
			    t->tls_static_sz);
			memcpy(i486_h(&vm->m, w[0] - t->tls_static_sz),
			    t->tls_tmpl, t->tls_tmpl_sz);
			t->tls_copied = 1;
		}
		wasm_i486_ret(vm, 0);
		return;
	}
	case SYS__lwp_ctl: {
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);
		if (w == NULL)
			goto efault;
		if ((w[0] & 1) == 0) {
			wasm_i486_ret(vm, -EOPNOTSUPP);
			return;
		}
		if (t->lwpctl_va == 0) {
			rv = i486_mmap(t, 0, 8, 0, 0, -1, 0);
			if (rv < 0) {
				wasm_i486_ret(vm, rv);
				return;
			}
			t->lwpctl_va = (uint32_t)rv;
		}
		if (i486_wr32(vm, w[1], t->lwpctl_va) != 0)
			goto efault;
		wasm_i486_ret(vm, 0);
		return;
	}
	case SYS__lwp_self:
		wasm_i486_ret(vm, (int)curlwp->l_proc->p_pid);
		return;
	case SYS___sigprocmask14: {
		/*
		 * Honour the real mask: block/unblock/setmask into
		 * curlwp->l_sigmask so the tty-posted drain
		 * (wasm_child_native_intr) can gate on it.  A guest that shields
		 * SIGINT (the shell around `wait`) keeps that shield, and a
		 * signal masked in a critical section is deferred to the next
		 * boundary (an unblock is itself a syscall), never dropped.  The
		 * guest sigset is 128-bit, ABI-identical to this wasm32 kernel's,
		 * so the translated pointer goes straight to the syscall.  This
		 * replaces the old stub that returned 0 and left the mask dead.
		 */
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);
		struct sys___sigprocmask14_args a;
		register_t r = 0;
		sigset_t *home;

		if (w == NULL)
			goto efault;
		memset(&a, 0, sizeof(a));
		SCARG(&a, how) = (int)w[0];
		if (w[1] != 0) {
			SCARG(&a, set) = (const sigset_t *)i486_h(&vm->m, w[1]);
			if (SCARG(&a, set) == NULL)
				goto efault;
		}
		if (w[2] != 0) {
			SCARG(&a, oset) = (sigset_t *)i486_h(&vm->m, w[2]);
			if (SCARG(&a, oset) == NULL)
				goto efault;
		}
		/* Home the mask on THIS proc's synthetic LWP: load its current
		 * authoritative mask into the shared host LWP so the generic
		 * SIG_BLOCK/SIG_UNBLOCK below start from the right base, run the
		 * syscall, then persist the result back to the home.  Without this
		 * the value lives only in curlwp's single slot and a later slice
		 * clobbers it (the ^Z leak).  For init (home NULL) this is the
		 * pure-HEAD path: curlwp->l_sigmask only. */
		home = wasm_mask_home(curlwp->l_proc);
		if (home != NULL)
			curlwp->l_sigmask = *home;
		rv = sys___sigprocmask14(curlwp, &a, &r);
		if (home != NULL)
			*home = curlwp->l_sigmask;
		wasm_i486_ret(vm, rv != 0 ? -rv : (int)r);
		return;
	}
	case SYS___sigaltstack14: case SYS_getcontext:
	case SYS_setcontext:
	case SYS____lwp_park60: case SYS_compat_50__lwp_park:
	case SYS_sysarch:
	case SYS__lwp_unpark_all:
		wasm_i486_ret(vm, 0);
		return;
	case SYS__lwp_kill: {
		/* Single-LWP-per-proc model: the target tid == the proc pid,
		 * so _lwp_kill posts like kill(2) via the same helper. */
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);
		int e;

		if (w == NULL)
			goto efault;
		e = wasm_child_post_sig((pid_t)(int32_t)w[0], (int)(int32_t)w[1]);
		wasm_i486_ret(vm, e != 0 ? -e : 0);
		return;
	}
	case SYS_compat_13_sigaction13: {
		/*
		 * sigaction13(sig, act, oact): 3-arg compat layout
		 * (flags at +8).  Without this case the call falls through
		 * to the generic host forwarder, which hands guest memory
		 * pointers to the real kernel and would install a guest
		 * handler address into the host process's sigacts.
		 */
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);

		if (w == NULL)
			goto efault;
		wasm_i486_ret(vm, i486_sigaction_gva(vm, w[0], w[1],
		    w[2], 8, 12));
		return;
	}
	case SYS_compat_16___sigaction14: {
		/* sigaction14(sig, act, oact): layout as the modern one. */
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);

		if (w == NULL)
			goto efault;
		wasm_i486_ret(vm, i486_sigaction_gva(vm, w[0], w[1],
		    w[2], 20, 24));
		return;
	}
	case SYS___sigaction_sigtramp: {
		/*
		 * sigaction(sig, act, oact, tramp, tramp_size): record the
		 * handler so a synchronously delivered signal can call it
		 * (see i486_deliver_signal) and hand the previous
		 * disposition back through oact (see i486_sigaction_gva
		 * for why the copy-out is mandatory).  The tramp and
		 * version args select libc's return trampoline, which the
		 * synchronous delivery model does not use.
		 */
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);

		if (w == NULL)
			goto efault;
		wasm_i486_ret(vm, i486_sigaction_gva(vm, w[0], w[1],
		    w[2], 20, 24));
		return;
	}
	case SYS___getrusage50: {
		/*
		 * getrusage(who, *rusage): the synthetic procs have no
		 * real resource accounting.  The shell's SIGCHLD handler
		 * samples usage around waitpid and ignores failures, so
		 * hand back a zeroed rusage rather than an error (which
		 * would print "svc 445 unimplemented" per command).
		 */
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);
		uint8_t *dst;

		if (w == NULL || w[1] == 0)
			goto efault;
		dst = i486_h(&vm->m, w[1]);
		if (dst == NULL)
			goto efault;
		memset(dst, 0, 80);	/* struct rusage (i386) */
		wasm_i486_ret(vm, 0);
		return;
	}
	case SYS__lwp_getprivate:
		wasm_i486_ret(vm, (int)vm->tls_base);
		return;
	case SYS___sigpending14: {
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);
		uint8_t *set;

		if (w == NULL)
			goto efault;
		set = w[0] != 0 ? i486_h(&vm->m, w[0]) : NULL;
		if (set != NULL)
			memset(set, 0, 128);
		wasm_i486_ret(vm, 0);
		return;
	}
	case SYS_ioctl: {
		/* Console termios is stateful in nullcons (nullcn_tios):
		 * TIOCGETA reads it, TIOCSETA writes it, and the console line
		 * discipline honours ICANON/ECHO/ISIG.  Guest termios is 44
		 * bytes, ABI-identical to the kernel's (no 64-bit fields). */
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);
		uint8_t *p;

		if (w == NULL)
			goto efault;
		p = w[2] != 0 ? i486_h(&vm->m, w[2]) : NULL;

		/*
		 * Network interface ioctls (group 'i': SIOC*) drive the real
		 * interface and inet stack.  The data pointer is a guest
		 * address; hand the kernel the host pointer its memcpy-based
		 * copyin/copyout can use.  SIOCGIFCONF carries a nested guest
		 * pointer (ifc_req) that the kernel copyouts ifreq records
		 * into, so translate it too and restore the guest value after.
		 */
		if (((w[1] >> 8) & 0xff) == 'i') {
			uint32_t guest_req = 0;

			if (w[2] != 0 && p == NULL)
				goto efault;
			if (w[1] == SIOCGIFCONF && p != NULL) {
				struct ifconf *ifc = (struct ifconf *)p;

				guest_req = (uint32_t)(uintptr_t)ifc->ifc_req;
				if (guest_req != 0) {
					void *hr = i486_h(&vm->m, guest_req);

					if (hr == NULL)
						goto efault;
					ifc->ifc_req = hr;
				}
			}
			args[0] = w[0];
			args[1] = w[1];
			args[2] = (uint32_t)(uintptr_t)p;
			rv = wasm_user_svc(SYS_ioctl, (int)(uintptr_t)args);
			if (w[1] == SIOCGIFCONF && guest_req != 0)
				((struct ifconf *)p)->ifc_req =
				    (void *)(uintptr_t)guest_req;
			wasm_i486_ret(vm, rv);
			return;
		}

		/*
		 * Pty ioctls must reach the real tty layer.  TIOCPTMGET on the
		 * /dev/ptm multiplexer allocates the master/slave pair; every
		 * ioctl on a ptyfs vnode (the master or slave) drives that
		 * pty's termios, window size and controlling-terminal state.
		 * Faking them (the default below) leaves libutil's struct
		 * ptmget unfilled, so tmux's server gets a bogus pty whose
		 * pane shell cannot wire up stdio and the server exits.  The
		 * nullcons console is not a ptyfs vnode and never issues
		 * TIOCPTMGET, so it keeps the emulation below unchanged.
		 */
		if (w[1] == 0x48087446u /* TIOCPTMGET */) {
			/*
			 * The /dev/ptm multiplexer node lives on the tmpfs
			 * /dev, whose vnode ops do not dispatch device ioctls
			 * to the cdevsw (VOP_IOCTL -> ENOSYS), so sys_ioctl
			 * on its fd never reaches ptmioctl.  TIOCPTMGET is
			 * the multiplexer's only job, so drive ptmioctl()
			 * directly: it allocates the master/slave pair on the
			 * ptyfs mount and fills struct ptmget through the
			 * (host) data pointer.  The master and slave fds are
			 * ptyfs vnodes, whose ioctls do dispatch, so they keep
			 * the sys_ioctl route below.
			 */
			extern const struct cdevsw ptm_cdevsw;
			int maj = cdevsw_lookup_major(&ptm_cdevsw);

			if (w[2] != 0 && p == NULL)
				goto efault;
			rv = maj < 0 ? ENODEV :
			    ptm_cdevsw.d_ioctl(makedev(maj, 0), w[1], p,
			    FREAD | FWRITE, curlwp);
			wasm_i486_ret(vm, rv == 0 ? 0 : -rv);
			return;
		}
		if (i486_fd_is_ptyfs(w[0]) || i486_fd_is_ctl_ctty(w[0])) {
			if (w[2] != 0 && p == NULL)
				goto efault;
			/*
			 * TIOCSETAW / TIOCSETAF (tcsetattr TCSADRAIN/TCSAFLUSH)
			 * make the tty layer drain the output queue via
			 * ttwait()/cv_wait before applying the new termios.
			 * The epoch model has no runnable LWP to drain the pty
			 * and no clock interrupt to expire ttwait's timeout, so
			 * that cv_wait spins the slice forever -- tmux's
			 * tcsetattr pegged the CPU at 100%.  The drain/flush is
			 * a courtesy (output still reaches the host pty
			 * asynchronously); downgrade to plain TIOCSETA, which
			 * applies the termios without waiting.  Only affects
			 * ptyfs fds (tmux/pty users); the nullcons console path
			 * below is unchanged.
			 */
			if (w[1] == 0x802c7415u /* TIOCSETAW */ ||
			    w[1] == 0x802c7416u /* TIOCSETAF */)
				w[1] = 0x802c7414u; /* TIOCSETA (_IOW('t',20)) */
			args[0] = w[0];
			args[1] = w[1];
			args[2] = (uint32_t)(uintptr_t)p;
			rv = wasm_user_svc(SYS_ioctl, (int)(uintptr_t)args);
			wasm_i486_ret(vm, rv);
			return;
		}
		/*
		 * Neither a pty nor the null console: the real ioctl path
		 * decides.  Pipes and sockets then get honest FIONREAD/
		 * FIONBIO/FIOSETOWN handling, and tty ioctls fail ENOTTY the
		 * way a real tty driver refuses them -- isatty(/dev/null) and
		 * ttyname(/dev/null) become false/NULL, which tmux relies on
		 * (see i486_fd_is_console above).  The shim's emulation below
		 * applies to the console fd only.
		 */
		if (!i486_fd_is_console(w[0])) {
			if (w[2] != 0 && p == NULL)
				goto efault;
			args[0] = w[0];
			args[1] = w[1];
			args[2] = (uint32_t)(uintptr_t)p;
			rv = wasm_user_svc(SYS_ioctl, (int)(uintptr_t)args);
			wasm_i486_ret(vm, rv);
			return;
		}
		switch (w[1]) {
		case 0x402c7413u:		/* TIOCGETA */
			if (p == NULL) {
				wasm_i486_ret(vm, EINVAL);
				return;
			}
			nullcn_get_termios(p);
			break;
		case 0x802c7414u:		/* TIOCSETA (_IOW('t',20)) */
		case 0x802c7415u:		/* TIOCSETAW (TCSADRAIN) */
		case 0x802c7416u:		/* TIOCSETAF (TCSAFLUSH) */
			/*
			 * Apply the guest termios to the nullcons console.
			 * TIOCSETA is _IOW('t', 20) = 0x802c7414; the old case
			 * used 0x802c7413 (fn 19, not a real ioctl -- TIOCGETA
			 * is fn 19 read/write = 0x402c7413), so it never matched
			 * and tcsetattr() silently no-op'd: tmux asked for raw
			 * mode, got success, but the console stayed canonical+
			 * echo, so terminal query responses (DA1/DA2/OSC colour)
			 * echoed to the screen and corrupted the input line.
			 * nullcons output is synchronous to the host, so there
			 * is no output queue to drain or flush: TCSADRAIN/
			 * TCSAFLUSH (TIOCSETAW/AF) just apply the termios too.
			 */
			if (p == NULL) {
				wasm_i486_ret(vm, EINVAL);
				return;
			}
			nullcn_set_termios(p);
			break;
		case 0x40047477u:		/* TIOCGPGRP */
			/*
			 * The null console has no real foreground process
			 * group: TIOCSCTTY/TIOCSPGRP are faked no-ops above,
			 * so the tty driver never tracks one.  Report the
			 * caller's own group.  sh(1) records this as
			 * initialpgrp when job control starts and restores it
			 * with setpgid(0, initialpgrp) on exit; the old fixed
			 * stub value (2) named a pgrp that does not exist, so
			 * the restore failed EPERM ("Cannot set process
			 * group").  The caller's group always exists, so the
			 * restore succeeds and the shell exits cleanly.
			 */
			if (p != NULL) {
				uint32_t pg = curlwp->l_proc->p_pgid;
				memcpy(p, &pg, 4);
			}
			break;
		case 0x80047478u:		/* TIOCSPGRP */
			/*
			 * Record the tty's foreground process group so Ctrl-C
			 * (wasm_fg_intr) can signal the whole foreground job,
			 * not just whichever slice happens to be running.
			 * The null console's tty layer tracks no fg pgrp, so
			 * the shim owns this state; ksh updates it on every
			 * tcsetpgrp() (job start and tty reclaim).
			 */
			if (p != NULL) {
				uint32_t pg;
				memcpy(&pg, p, 4);
				wasm_tty_fg_pgid = (pid_t)pg;
			}
			break;
		case 0x40087468u:		/* TIOCGWINSZ */
			if (p == NULL) {
				wasm_i486_ret(vm, EINVAL);
				return;
			}
			/* struct winsize { u_short row, col, xpixel, ypixel } */
			memset(p, 0, 8);
			{
				uint16_t ws[4];
				ws[0] = (uint16_t)i486_tty_rows;
				ws[1] = (uint16_t)i486_tty_cols;
				memcpy(p, ws, 8);
			}
			break;
		case 0x48087448u:		/* TIOCPTSNAME (_IOR('t',72)) */
			/*
			 * ttyname(3) asks this of every fd and, on success,
			 * copies ptm.sn as the tty's name.  Succeeding with an
			 * untouched (zeroed) buffer would make ttyname() ""
			 * for the console too; tmux compares the client's
			 * ttyname against ""s from its own (non-tty) stdio
			 * and rejects the terminal.  /dev/tty and /dev/console
			 * are this node, so answer that name.  Not a pty pair:
			 * cfd/sfd unused by ttyname(3).
			 */
			if (p == NULL) {
				wasm_i486_ret(vm, EFAULT);
				return;
			}
			{
				struct ptmget *ptm = (struct ptmget *)p;

				memset(ptm, 0, sizeof *ptm);
				ptm->cfd = -1;
				ptm->sfd = -1;
				strlcpy(ptm->cn, "/dev/console",
				    sizeof ptm->cn);
				strlcpy(ptm->sn, "/dev/console",
				    sizeof ptm->sn);
			}
			break;
		default:
			break;	/* console keeps generous success (TIOCSCTTY...) */
		}
		wasm_i486_ret(vm, 0);
		return;
	}
	case SYS_issetugid:
		/* The interpreter's own set[ug]id exec marks P_SUGID
		 * (i486_exec_setattr); mirror sys_issetugid(). */
		wasm_i486_ret(vm, (curlwp->l_proc->p_flag & PK_SUGID) ? 1 : 0);
		return;
	case SYS___getlogin:
		/* This wasm system has no utmp: sys_getlogin() would answer
		 * ENXIO (no login name for the session leader) anyway.
		 * Answer it here so resize(1) and friends fail quietly
		 * instead of printing "svc 49 unimplemented" each boot. */
		wasm_i486_ret(vm, -ENXIO);
		return;
	case SYS_pipe: {
		register_t rvs[2] = { 0, 0 };

		rv = -sys_pipe(curlwp, NULL, rvs);
		if (rv != 0) {
			wasm_i486_ret(vm, rv);
			return;
		}
		/* pipe.S stores both fds from EAX/EDX */
		wasm_i486_ret2(vm, (int)rvs[0], (uint32_t)rvs[1]);
		return;
	}
	case SYS_fork: case SYS___vfork14: case SYS___clone:
		wasm_i486_ret(vm, wasm_i486_fork(vm));
		return;
	case SYS___sigsuspend14:
		/*
		 * No asynchronous signals in the epoch model.  An
		 * interactive shell blocks SIGCHLD, forks a command, then
		 * sigsuspends to await it.  Run this proc's pending
		 * children (nested, as wait4 does) so the command
		 * executes; if one has exited and the shell installed a
		 * SIGCHLD handler, deliver it now so the handler reaps the
		 * child and updates the shell's job state (its wait loop
		 * only ends when the handler does).  Otherwise report
		 * EINTR as if a signal had interrupted the sleep.
		 */
		wasm_child_run_pending();
		if (vm->sig_handler[SIGCHLD] > 1 &&
		    wasm_child_exited_count() > 0) {
			i486_deliver_signal(vm, SIGCHLD, 0);
			return;
		}
		/* Still-live child: block until it exits rather than spin
		 * on EINTR (the shell would busy-loop sigsuspend at 100%
		 * CPU).  Retry sigsuspend on resume, when SIGCHLD is owed. */
		if (wasm_sigsuspend_block()) {
			vm->s.eip -= 2;	/* back over int $0x80 */
			vm->stop = 1;
			return;
		}
		wasm_i486_ret(vm, -EINTR);
		return;
	case SYS_execve: {
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);
		if (w == NULL)
			goto efault;
		for (i = 0; i < 3; i++)
			args[i] = w[i];
		wasm_i486_ret(vm, i486_execve(t, args));
		return;
	}
	/*
	 * i386 packs 64-bit fields at 4-byte alignment: timespec50/
	 * timeval50 are 12 bytes here but 16 on wasm32, and struct
	 * stat50 differs too.  Serve these through local buffers and
	 * pack the i386 layout by hand (like the native harness).
	 */
	case SYS___clock_gettime50: {
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);
		uint8_t buf50[16];
		uint8_t *p;

		if (w == NULL || w[1] == 0)
			goto efault;
		p = i486_h(&vm->m, w[1]);
		if (p == NULL)
			goto efault;
		args[0] = w[0];
		args[1] = (uint32_t)(uintptr_t)buf50;
		rv = wasm_user_svc(nr, (int)(uintptr_t)args);
		if (rv == 0) {
			memcpy(p, buf50, 8);		/* tv_sec i64 */
			memcpy(p + 8, buf50 + 8, 4);	/* tv_nsec u32 */
		}
		wasm_i486_ret(vm, rv);
		return;
	}
	case SYS___gettimeofday50: {
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);
		uint8_t buf50[16];
		uint8_t *p;

		if (w == NULL || w[0] == 0)
			goto efault;
		p = i486_h(&vm->m, w[0]);
		if (p == NULL)
			goto efault;
		args[0] = (uint32_t)(uintptr_t)buf50;
		args[1] = 0;
		rv = wasm_user_svc(nr, (int)(uintptr_t)args);
		if (rv == 0) {
			memcpy(p, buf50, 8);		/* tv_sec i64 */
			memcpy(p + 8, buf50 + 8, 4);	/* tv_usec u32 */
		}
		wasm_i486_ret(vm, rv);
		return;
	}
	case SYS___nanosleep50: {
		/* The wasm kernel has no timer interrupt, so the real
		 * sys___nanosleep50 (which parks the lwp on a callout
		 * that never fires) cannot be used: it unwinds the
		 * running slice and the child is torn down as if it had
		 * exited.  Delegate the sleep to the host (JSPI
		 * Suspending import), exactly as SYS_clock_nanosleep
		 * below does.  struct timespec50 on i386 is tv_sec
		 * (int64) followed by tv_nsec (long, 32-bit). */
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);
		uint8_t *g;
		uint64_t sec = 0, usec;
		uint32_t nsec = 0;
		int k;

		if (w == NULL || w[0] == 0)
			goto efault;
		g = i486_h(&vm->m, w[0]);
		if (g == NULL)
			goto efault;
		for (k = 0; k < 8; k++)
			sec |= (uint64_t)g[k] << (8 * k);
		for (k = 0; k < 4; k++)
			nsec |= (uint32_t)g[8 + k] << (8 * k);
		usec = sec * 1000000u + nsec / 1000u;
		if (usec > 0xffffffffu)
			usec = 0xffffffffu;
		if (w[1] != 0) {
			g = i486_h(&vm->m, w[1]);
			if (g == NULL)
				goto efault;
			memset(g, 0, 12);	/* nothing remaining */
		}
		if (wasm_sleep_block(usec)) {
			vm->s.eip -= 2;	/* back over int $0x80: retry */
			vm->stop = 1;
			return;
		}
		wasm_i486_ret(vm, 0);
		return;
	}
	case SYS_clock_nanosleep: {
		/* clock_nanosleep(clock_id, flags, rqtp, rmtp): the wasm
		 * kernel has no timer interrupt, so the sleep is delegated
		 * to the host (JSPI Suspending import).  flags &
		 * TIMER_ABSTIME means rqtp is an absolute CLOCK_MONOTONIC
		 * deadline; convert it to a relative duration against the
		 * monotonic clock before handing it to the host. */
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);
		uint8_t *rq;
		struct timespec now, ts;
		uint64_t sec, nsec, usec;

		if (w == NULL || w[2] == 0)
			goto efault;
		rq = i486_h(&vm->m, w[2]);
		if (rq == NULL)
			goto efault;
		sec = (uint64_t)rq[0] | (uint64_t)rq[1] << 8 |
		    (uint64_t)rq[2] << 16 | (uint64_t)rq[3] << 24;
		nsec = (uint64_t)rq[4] | (uint64_t)rq[5] << 8 |
		    (uint64_t)rq[6] << 16 | (uint64_t)rq[7] << 24;
		ts.tv_sec = (time_t)sec;
		ts.tv_nsec = (long)nsec;
		if (w[1] & TIMER_ABSTIME) {
			nanouptime(&now);
			if (timespeccmp(&ts, &now, >))
				timespecsub(&ts, &now, &ts);
			else
				timespecclear(&ts);
		}
		usec = (uint64_t)ts.tv_sec * 1000000u +
		    (uint64_t)ts.tv_nsec / 1000u;
		if (wasm_sleep_block(usec)) {
			vm->s.eip -= 2;	/* back over int $0x80: retry */
			vm->stop = 1;
			return;
		}
		wasm_i486_ret(vm, 0);
		return;
	}
	case SYS___stat50: case SYS___lstat50: case SYS___fstat50: {
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);
		struct stat st;
		uint8_t b[124];
		uint8_t *p;

		if (w == NULL)
			goto efault;
		args[0] = w[0];
		if (nr != SYS___fstat50 && w[0] != 0) {
			args[0] = (uint32_t)(uintptr_t)
			    i486_h(&vm->m, w[0]);
			if (args[0] == 0)
				goto efault;
		}
		p = w[1] != 0 ? i486_h(&vm->m, w[1]) : NULL;
		if (p == NULL)
			goto efault;
		args[1] = (uint32_t)(uintptr_t)&st;
		rv = wasm_user_svc(nr, (int)(uintptr_t)args);
		if ((rv == -ENOENT || rv == -ENXIO) &&
		    nr != SYS___fstat50 && w[0] != 0) {
			/*
			 * /dev/std{in,out,err} and /dev/fd/<N> are answered
			 * at open time with a dup (see the loader's SYS_open
			 * shim); mirror that here so [ -e /dev/stdin ] and
			 * ls-style probes agree with the open.  fdesc(5)
			 * semantics: the alias stats as the target
			 * descriptor's underlying object, so fstat the
			 * matching fd.  Strict whole-path / whole-numeric
			 * match: a relative ./dev/stdin must not be
			 * hijacked.  tmpfs answers the missing path with
			 * ENXIO for some opens and ENOENT for stats, so
			 * mirror accepts both.
			 */
			static const char *const stdalias[3] = {
				"/dev/stdin", "/dev/stdout", "/dev/stderr"
			};
			const char *sp = (const char *)(uintptr_t)args[0];
			const char *q;
			int k;
			int dfd = -1;

			for (k = 0; k < 3; k++)
				if (strcmp(sp, stdalias[k]) == 0) {
					dfd = k;
					break;
				}
			if (dfd < 0 && strncmp(sp, "/dev/fd/", 8) == 0) {
				for (q = sp + 8, dfd = 0;
				    *q >= '0' && *q <= '9'; q++)
					dfd = dfd * 10 + (*q - '0');
				if (q == sp + 8 || *q != '\0' ||
				    dfd >= (1 << 20))
					dfd = -1;
			}
			if (dfd >= 0) {
				/*
				 * The no-match sentinel must stay negative:
				 * when one variable served as both alias index
				 * and target fd, a path matching nothing left 3
				 * behind and every ENOENT stat became fstat(3) --
				 * invisible while fd 3 is closed, but MAKEDEV
				 * keeps `exec 3>&1' open on the console, so
				 * missing files answered as its tty: pax saw
				 * "./fd: type mismatch: specfile dir, tree
				 * char" and aborted the MAKEDEV fd spec.
				 */
				args[0] = (uint32_t)dfd;
				if (wasm_user_svc(SYS___fstat50,
				    (int)(uintptr_t)args) == 0)
					rv = 0;
			}
		}
		if (rv == 0) {
#define	PUT(off, val, sz) do { \
	    uint64_t v_ = (uint64_t)(val); int j_; \
	    for (j_ = 0; j_ < (sz); j_++) \
		    b[(off) + j_] = v_ >> (8 * j_); \
	} while (0)
			memset(b, 0, sizeof(b));
			PUT(0, st.st_dev, 8);
			PUT(8, st.st_mode, 4);
			PUT(12, st.st_ino, 8);
			PUT(20, st.st_nlink, 4);
			PUT(24, st.st_uid, 4);
			PUT(28, st.st_gid, 4);
			PUT(32, st.st_rdev, 8);
			PUT(40, st.st_atim.tv_sec, 8);
			PUT(48, st.st_atim.tv_nsec, 4);
			PUT(52, st.st_mtim.tv_sec, 8);
			PUT(60, st.st_mtim.tv_nsec, 4);
			PUT(64, st.st_ctim.tv_sec, 8);
			PUT(72, st.st_ctim.tv_nsec, 4);
			PUT(88, st.st_size, 8);
			PUT(96, st.st_blocks, 8);
			PUT(104, st.st_blksize, 4);
#undef	PUT
			memcpy(p, b, sizeof(b));
		}
		wasm_i486_ret(vm, rv);
		return;
	}
	case SYS___statvfs190: {
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);
		struct statvfs ksv;
		size_t head = offsetof(struct statvfs, f_spare);
		uint8_t *dst;

		if (w == NULL || w[0] == 0 || w[1] == 0 ||
		    (dst = i486_h(&vm->m, w[1])) == NULL)
			goto efault;
		/*
		 * Path form of __fstatvfs190: same layout skew, same fix.
		 * mount(8) calls statvfs("/") to learn the fstype every
		 * time it is pointed at "/" -- mount.c turns `mount <dev> /`
		 * into an update (FLG_UPDATE, sbin/mount/mount.c) and then
		 * takes the helper name from sf.f_fstypename.  Left empty
		 * by the skew it execs "mount_" and dies with ENOENT
		 * ("exec mount_ for /"), which is what basicrc's
		 * `mount -u -o rw /dev/md0a /` and `mount -a` hit.
		 */
		args[0] = (uint32_t)(uintptr_t)i486_h(&vm->m, w[0]);
		if (args[0] == 0)
			goto efault;
		args[1] = (uint32_t)(uintptr_t)&ksv;
		args[2] = w[2];
		rv = wasm_user_svc(nr, (int)(uintptr_t)args);
		if (rv == 0) {
			if (strcmp(ksv.f_mntfromname, "root_device") == 0)
				strlcpy(ksv.f_mntfromname, "/dev/md0a",
				    sizeof(ksv.f_mntfromname));
			memcpy(dst, &ksv, head - 4);
			memcpy(dst + head - 4, (uint8_t *)&ksv + head,
			    sizeof(ksv) - head);
		}
		wasm_i486_ret(vm, rv);
		return;
	}
	case SYS___fstatvfs190: {
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);
		struct statvfs ksv;
		size_t head = offsetof(struct statvfs, f_spare);
		uint8_t *dst;

		if (w == NULL || w[1] == 0 ||
		    (dst = i486_h(&vm->m, w[1])) == NULL)
			goto efault;
		/*
		 * i386 SysV aligns 64-bit fields to 4 bytes; the wasm32
		 * kernel aligns them to 8.  The layouts are identical up
		 * to the 4-byte padding hole before f_spare; every field
		 * after it sits 4 bytes lower in the guest struct.  Run
		 * the syscall into a kernel-local struct, then pack it
		 * into the guest buffer (3268 bytes, not 3272).
		 */
		args[0] = w[0];
		args[1] = (uint32_t)(uintptr_t)&ksv;
		args[2] = w[2];		/* STATVFS_* flags: pass through,
					 * never leave the slot uninitialised */
		rv = wasm_user_svc(nr, (int)(uintptr_t)args);
		if (rv == 0) {
			if (strcmp(ksv.f_mntfromname, "root_device") == 0)
				strlcpy(ksv.f_mntfromname, "/dev/md0a",
				    sizeof(ksv.f_mntfromname));
			memcpy(dst, &ksv, head - 4);
			memcpy(dst + head - 4, (uint8_t *)&ksv + head,
			    sizeof(ksv) - head);
		}
		wasm_i486_ret(vm, rv);
		return;
	}
	case SYS___getvfsstat90: {
		/*
		 * getmntinfo()/getvfsstat(): the kernel returns an ARRAY of
		 * struct statvfs.  Same i386-vs-wasm32 64-bit alignment skew
		 * as __fstatvfs190 above -- the name fields (f_fstypename,
		 * f_mntonname, f_mntfromname) sit past the f_spare padding
		 * hole, so a plain passthrough leaves them empty and `mount`
		 * and `df` show blank device/type/mountpoint (and `mount -a`
		 * then fails to see / as already mounted).  Run into a
		 * kernel-local array, then pack each element into the guest
		 * layout (4 bytes smaller).
		 */
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);
		size_t ksz = sizeof(struct statvfs);
		size_t gstruct = ksz - 4;
		size_t head = offsetof(struct statvfs, f_spare);
		uint8_t *gbuf = NULL;
		struct statvfs *kbuf = NULL;
		size_t gsz, n = 0, kbufsz = 0, gi, fill;

		if (w == NULL)
			goto efault;
		gsz = w[1];
		if (gsz != 0) {
			gbuf = i486_h(&vm->m, w[0]);
			if (gbuf == NULL)
				goto efault;
			n = gsz / gstruct;
			if (n > 256)
				n = 256;
			if (n > 0) {
				kbufsz = n * ksz;
				kbuf = kmem_alloc(kbufsz, KM_SLEEP);
			}
		}
		args[0] = (uint32_t)(uintptr_t)kbuf;
		args[1] = (uint32_t)(kbuf != NULL ? kbufsz : 0);
		args[2] = w[2];		/* MNT_WAIT/MNT_NOWAIT: pass through */
		rv = wasm_user_svc(nr, (int)(uintptr_t)args);
		if (rv > 0 && kbuf != NULL && gbuf != NULL) {
			fill = (size_t)rv < n ? (size_t)rv : n;
			for (gi = 0; gi < fill; gi++) {
				struct statvfs *ke =
				    (struct statvfs *)((uint8_t *)kbuf +
				    gi * ksz);
				uint8_t *k = (uint8_t *)ke;
				uint8_t *g = gbuf + gi * gstruct;

				/*
				 * The kernel labels the ffs root mount
				 * "root_device" (vfs_rootmountalloc), but
				 * smolBSD's basicrc fstab and its
				 * `mount -u/-a` reference /dev/md0a; the
				 * mismatch makes mount -a re-attempt / ("
				 * mount_ffs: /dev/md0a on /") and mount -u
				 * lose the fstype ("exec mount_ for /").
				 * Present the root as /dev/md0a to the
				 * guest here (the kernel's own mnt_stat is
				 * relabelled at boot but reverts once rc
				 * remounts).
				 */
				if (strcmp(ke->f_mntfromname,
				    "root_device") == 0)
					strlcpy(ke->f_mntfromname,
					    "/dev/md0a",
					    sizeof(ke->f_mntfromname));
				memcpy(g, k, head - 4);
				memcpy(g + head - 4, k + head, ksz - head);
			}
		}
		if (kbuf != NULL)
			kmem_free(kbuf, kbufsz);
		wasm_i486_ret(vm, rv);
		return;
	}
	case SYS___mount50: {
		/*
		 * __mount50(name, path, flags, data, data_len): the ptrmask
		 * translates the three top-level guest pointers, but
		 * mount_ffs(8) hands the kernel a struct ufs_args whose only
		 * field (fspec) is itself a guest pointer -- into mount_ffs'
		 * own stack.  ffs_mount namei_simple_user()s that field
		 * directly, reads garbage, and every `mount -u /dev/md0a /'
		 * and `mount -a' on the root line dies with ENOENT
		 * ("mount_ffs: /dev/md0a on /: No such file or directory").
		 * tmpfs/ptyfs/procfs escape this because their arg structs
		 * hold inline arrays, not pointers (see the same nesting
		 * problem handled for sendmsg/readv below).
		 */
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);
		struct ufs_args ua;
		struct tmpfs_args ka;
		struct ufs_args *gu;
		char *nm;
		uint8_t *p;

		if (w == NULL)
			goto efault;
		p = NULL;
		if (w[0] != 0 && (p = i486_h(&vm->m, w[0])) == NULL)
			goto efault;
		args[0] = (uint32_t)(uintptr_t)p;
		p = NULL;
		if (w[1] != 0 && (p = i486_h(&vm->m, w[1])) == NULL)
			goto efault;
		args[1] = (uint32_t)(uintptr_t)p;
		args[2] = w[2];
		p = NULL;
		if (w[3] != 0 && (p = i486_h(&vm->m, w[3])) == NULL)
			goto efault;
		args[3] = (uint32_t)(uintptr_t)p;
		args[4] = w[4];
		nm = (char *)(uintptr_t)args[0];
		if (nm != NULL && args[3] != 0 && w[4] >= sizeof(ua) &&
		    (strcmp(nm, "ffs") == 0 || strcmp(nm, "ufs") == 0)) {
			gu = (struct ufs_args *)(uintptr_t)args[3];
			ua = *gu;
			if (ua.fspec != NULL) {
				p = i486_h(&vm->m,
				    (uint32_t)(uintptr_t)ua.fspec);
				if (p == NULL)
					goto efault;
				ua.fspec = (char *)p;
			}
			args[3] = (uint32_t)(uintptr_t)&ua;
		} else if (nm != NULL && strcmp(nm, "tmpfs") == 0 &&
		    args[3] != 0 && w[4] == 32) {
			/*
			 * struct tmpfs_args carries 64-bit members (ta_nodes_max
			 * : ino_t, ta_size_max : off_t) that the i386 ABI aligns
			 * to 4 but wasm32 aligns to 8 -- 32 bytes on the i486
			 * guest, 40 on the kernel.  tmpfs_mount() returns EINVAL
			 * unless the passed size is exactly the kernel's
			 * sizeof(struct tmpfs_args), so every userland mount of
			 * tmpfs (mount_tmpfs: /var/shm) failed while the kernel's
			 * own do_sys_mount (in-kernel struct) succeeded.  Repack
			 * field-by-field from the i386 (4-aligned) wire layout
			 * into the kernel struct and report the kernel size.
			 * (Same class of skew as the ffs fspec pointer above.)
			 * ka is declared at the enclosing case scope so it stays
			 * live until wasm_user_svc() copies it -- a pointer into a
			 * block-scoped local would dangle by then.
			 */
			uint8_t *g = (uint8_t *)(uintptr_t)args[3];
			uint32_t u32;
			uint64_t u64;

			memset(&ka, 0, sizeof(ka));
			memcpy(&u32, g + 0, 4);  ka.ta_version = (int)u32;
			memcpy(&u64, g + 4, 8);  ka.ta_nodes_max = (ino_t)u64;
			memcpy(&u64, g + 12, 8); ka.ta_size_max = (off_t)u64;
			memcpy(&u32, g + 20, 4); ka.ta_root_uid = (uid_t)u32;
			memcpy(&u32, g + 24, 4); ka.ta_root_gid = (gid_t)u32;
			memcpy(&u32, g + 28, 4); ka.ta_root_mode = (mode_t)u32;
			args[3] = (uint32_t)(uintptr_t)&ka;
			args[4] = sizeof(ka);
		}
		rv = wasm_user_svc(nr, (int)(uintptr_t)args);
		if (rv == WASM_BLOCK) {
			vm->s.eip -= 2;	/* back over int $0x80: retry */
			vm->stop = 1;
			return;
		}
		wasm_i486_ret(vm, rv);
		return;
	}
	case SYS_sendmsg: case SYS_recvmsg: {
		/*
		 * sendmsg/recvmsg carry nested guest pointers (msghdr ->
		 * iovec[] -> buffers, plus control data) that the top-level
		 * ptrmask cannot reach, so translate them here (where i486_h
		 * lives) before handing the marshalled msghdr to the kernel.
		 * recvmsg copies the kernel's output fields back to the guest.
		 */
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);
		struct msghdr mh;
		struct iovec iovbuf[64];
		struct msghdr *gm;
		void *ioheap;
		int iovlen, e;

		if (w == NULL)
			goto efault;
		e = i486_msghdr_to_host(vm, w[1], &mh, iovbuf,
			    (int)__arraycount(iovbuf), &ioheap);
		if (e != 0) {
			wasm_i486_ret(vm, -e);
			return;
		}
		iovlen = mh.msg_iovlen;	/* heap size; svc must not alter it */
		args[0] = w[0];
		args[1] = (uint32_t)(uintptr_t)&mh;
		args[2] = w[2];
		rv = wasm_user_svc(nr, (int)(uintptr_t)args);
		if (rv == WASM_BLOCK) {
			/*
			 * The marshalled msghdr/iovec live in this frame or in
			 * the heap freed below: they must not outlive the
			 * suspension.  Drop the heap and rewind over int $0x80
			 * so the syscall is retried (and re-marshalled afresh)
			 * on resume -- the same contract as the default path.
			 * WASM_BLOCK is positive, so without this the recvmsg
			 * copyback below would run and the guest would see the
			 * sentinel as a byte count.
			 */
			if (ioheap != NULL)
				kmem_free(ioheap,
				    sizeof(*iovbuf) * (size_t)iovlen);
			vm->s.eip -= 2;
			vm->stop = 1;
			return;
		}
		if (nr == SYS_recvmsg && rv >= 0) {
			gm = (struct msghdr *)i486_h(&vm->m, w[1]);
			if (gm != NULL) {
				gm->msg_namelen = mh.msg_namelen;
				gm->msg_controllen = mh.msg_controllen;
				gm->msg_flags = mh.msg_flags;
			}
		}
		if (ioheap != NULL)
			kmem_free(ioheap, sizeof(*iovbuf) * (size_t)iovlen);
		wasm_i486_ret(vm, rv);
		return;
	}
	case SYS_readv: case SYS_writev: {
		/*
		 * readv/writev carry an iovec array whose iov_base entries
		 * are guest pointers the top-level ptrmask cannot reach, so
		 * translate them here before handing the marshalled array to
		 * the kernel.
		 */
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4);
		struct iovec iovbuf[64];
		struct iovec *iov;
		void *ioheap;
		int iovcnt, e;

		if (w == NULL)
			goto efault;
		iovcnt = (int)(int32_t)w[2];
		e = i486_iovec_to_host(vm, w[1], iovcnt, iovbuf,
		    (int)__arraycount(iovbuf), &iov, &ioheap);
		if (e != 0) {
			wasm_i486_ret(vm, -e);
			return;
		}
		args[0] = w[0];
		args[1] = (uint32_t)(uintptr_t)iov;
		args[2] = w[2];
		rv = wasm_user_svc(nr, (int)(uintptr_t)args);
		if (rv == WASM_BLOCK) {
			/* See the sendmsg/recvmsg case: the translated iovec
			 * array is frame scratch; free, rewind, re-marshal on
			 * the retried syscall. */
			if (ioheap != NULL)
				kmem_free(ioheap,
				    sizeof(*iovbuf) * (size_t)iovcnt);
			vm->s.eip -= 2;
			vm->stop = 1;
			return;
		}
		if (ioheap != NULL)
			kmem_free(ioheap, sizeof(*iovbuf) * (size_t)iovcnt);
		wasm_i486_ret(vm, rv);
		return;
	}
	default:
		break;
	}
	mask = (nr >= 0 && nr <= 512) ? i486_ptrmask[nr] : 0;
	if (mask == 0) {
		uint8_t *sp = i486_h(&vm->m, esp);

		if (sp == NULL)
			goto efault;
		rv = wasm_user_svc(nr, (int)(uintptr_t)(sp + 4));
		if (rv == WASM_BLOCK) {
			vm->s.eip -= 2;	/* back over int $0x80: retry on resume */
			vm->stop = 1;
			return;
		}
		wasm_i486_ret(vm, rv);
		return;
	}

	/*
	 * Copy all 8 slots, not just up to the highest pointer arg:
	 * scalars above it (write's len, getcwd's buflen) are part of
	 * the kernel's args struct and must not be left uninitialized.
	 */
	for (i = 0; i < 8; i++) {
		uint32_t *w = (uint32_t *)i486_h(&vm->m, esp + 4 + 4 * i);

		args[i] = w != NULL ? *w : 0;
	}
	for (i = 0; i < 8; i++) {
		if ((mask & I486_PTR(i)) == 0 || args[i] == 0)
			continue;
		args[i] = (uint32_t)(uintptr_t)i486_h(&vm->m, args[i]);
		if (args[i] == 0)
			goto efault;
	}
	rv = wasm_user_svc(nr, (int)(uintptr_t)args);
	if (rv == WASM_BLOCK) {
		vm->s.eip -= 2;		/* back over int $0x80: retry on resume */
		vm->stop = 1;
		return;
	}
	if (rv == WASM_SIGDELIVERED)
		return;			/* poll shim jumped to the SIGCHLD
					 * handler: do not complete the svc,
					 * the SIGRET sentinel reports EINTR */
	wasm_i486_ret(vm, rv);
	return;

efault:
	vm->s.regs[R_EAX] = EFAULT;
	vm->s.eflags |= I486_CF;
}

/*
 * Build the initial guest stack: argc, argv[], NULL, envp[], NULL,
 * auxv; argv/envp strings above; struct psstrings at the very top
 * (passed in %ebx, %edx = cleanup = NULL).  Returns 0 or ENOMEM.
 */
static int
i486_build_stack(struct wasm_i486_task *t, char *const *argv,
    char *const *envp, const char *path, uint32_t phdr_va, uint32_t entry,
    uint16_t phnum, uint32_t ld_base, uint32_t run_entry)
{
	struct i486_mem *m = &t->vm.m;
	uint32_t strp[I486_ARGC_MAX], estrp[I486_ENVC_MAX];
	uint32_t q[64];
	uint32_t *qp;
	uint32_t execname_va;
	char *p;
	int argc, ne, n, i;

	argc = 0;
	if (argv != NULL)
		while (argc < I486_ARGC_MAX && argv[argc] != NULL)
			argc++;
	ne = 0;
	if (envp != NULL)
		while (ne < I486_ENVC_MAX && envp[ne] != NULL)
			ne++;

	p = (char *)m->hbase + m->size - 64;	/* top 64B: ps_strings */
	for (i = argc - 1; i >= 0; i--) {
		size_t l = strlen(argv[i]) + 1;

		if (p - l < (char *)m->hbase)
			return ENOMEM;
		p -= l;
		memcpy(p, argv[i], l);
		strp[i] = m->vbase + (uint32_t)(p - (char *)m->hbase);
	}
	for (i = ne - 1; i >= 0; i--) {
		size_t l = strlen(envp[i]) + 1;

		if (p - l < (char *)m->hbase)
			return ENOMEM;
		p -= l;
		memcpy(p, envp[i], l);
		estrp[i] = m->vbase + (uint32_t)(p - (char *)m->hbase);
	}

	/*
	 * AT_SUN_EXECNAME: the resolved absolute path of the executable,
	 * exactly as exec_elf.c passes it.  Without it ld.elf_so falls
	 * back to argv[0] for the main program's object path, so dladdr
	 * returns a slash-less name and OpenSSL's DSO name converter
	 * turns it into "lib<argv0>.so" (dlopen of a nonexistent file).
	 */
	execname_va = 0;
	if (path != NULL && path[0] == '/' && path[1] != '\0') {
		size_t l = strlen(path) + 1;

		if (p - l < (char *)m->hbase)
			return ENOMEM;
		p -= l;
		memcpy(p, path, l);
		execname_va = m->vbase + (uint32_t)(p - (char *)m->hbase);
	}

	n = 0;
	q[n++] = argc;
	for (i = 0; i < argc; i++)
		q[n++] = strp[i];
	q[n++] = 0;				/* argv NULL */
	for (i = 0; i < ne; i++)
		q[n++] = estrp[i];
	q[n++] = 0;				/* envp NULL */
	q[n++] = 3;			q[n++] = phdr_va;	/* AT_PHDR */
	q[n++] = 4;			q[n++] = 32;	/* AT_PHENT */
	q[n++] = 5;			q[n++] = phnum;	/* AT_PHNUM */
	q[n++] = 7;			q[n++] = ld_base;	/* AT_BASE */
	q[n++] = 9;			q[n++] = entry;	/* AT_ENTRY */
	q[n++] = 6;			q[n++] = 4096;	/* AT_PAGESZ */
	q[n++] = 13;			q[n++] = m->vbase + m->size;
							/* AT_STACKBASE */
	if (execname_va != 0) {
		q[n++] = 2014;			q[n++] = execname_va;
							/* AT_SUN_EXECNAME */
	}
	q[n++] = 0;			q[n++] = 0;	/* AT_NULL */

	qp = (uint32_t *)(((uintptr_t)p - n * 4) & ~(uintptr_t)15);
	if ((uint8_t *)qp < m->hbase)
		return ENOMEM;
	memcpy(qp, q, n * 4);

	{
		uint32_t qva = m->vbase + (uint32_t)((uint8_t *)qp - m->hbase);
		uint32_t psstr = (m->vbase + m->size - 32) & ~(uint32_t)15;
		uint32_t *ps = (uint32_t *)((char *)m->hbase +
		    (psstr - m->vbase));

		ps[0] = qva + 4;		/* ps_argvstr */
		ps[1] = argc;			/* ps_nargvstr */
		ps[2] = qva + 4 + 4 * (argc + 1); /* ps_envstr */
		ps[3] = ne;			/* ps_nenvstr */

		t->vm.s.regs[R_ESP] = qva;
		t->vm.s.regs[R_EBX] = psstr;	/* crt0: ps_strings */
		t->vm.s.regs[R_EDX] = 0;	/* crt0: cleanup */
	}
	t->vm.s.regs[R_EAX] = 0;
	t->vm.s.regs[R_EBP] = 0;
	t->vm.s.eip = run_entry;
	t->vm.s.eflags = 0;
	return 0;
}

/*
 * Map the phdr table VA: the PT_LOAD segment covering e_phoff.
 */
static uint32_t
i486_phdr_va(const Elf32_Ehdr *eh, const Elf32_Phdr *ph)
{
	int i;

	for (i = 0; i < eh->e_phnum; i++)
		if (ph[i].p_type == PT_LOAD &&
		    eh->e_phoff >= ph[i].p_offset &&
		    eh->e_phoff < ph[i].p_offset + ph[i].p_filesz)
			return ph[i].p_vaddr + (eh->e_phoff - ph[i].p_offset);
	return 0;
}

/*
 * Load the ELF interpreter (ld.elf_so) named by `path` into the task's
 * region, above the main program's brk reserve.  Sets *basep to its load
 * address (AT_BASE) and *entryp to its entry point.  The interpreter is
 * ET_DYN: its PT_LOAD p_vaddrs are relative and biased by the base.  The
 * shared libraries it later file-backed-mmaps land above it in the arena.
 */
static int
i486_load_interp(struct wasm_i486_task *t, const char *path,
    uint32_t *basep, uint32_t *entryp)
{
	const Elf32_Ehdr *eh;
	const Elf32_Phdr *ph;
	void *buf;
	size_t size;
	uint32_t base, maxend = 0;
	uint8_t *region = t->vm.m.hbase;
	int i, error;

	error = wasm_read_file(path, &buf, &size);
	if (error != 0) {
		printf("i486: interp %s read error %d\n", path, error);
		return error;
	}
	eh = buf;
	if (size < sizeof(*eh) || memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 ||
	    eh->e_ident[EI_CLASS] != ELFCLASS32 ||
	    eh->e_machine != EM_386 || eh->e_type != ET_DYN) {
		printf("i486: interp %s not ET_DYN ELF32/EM_386\n", path);
		kmem_free(buf, size);
		return EFTYPE;
	}
	base = (t->break_max + 0xffff) & ~(uint32_t)0xffff;
	ph = (const Elf32_Phdr *)((const uint8_t *)buf + eh->e_phoff);
	for (i = 0; i < eh->e_phnum; i++) {
		uint32_t va;

		if (ph[i].p_type != PT_LOAD)
			continue;
		va = base + ph[i].p_vaddr;
		if (va < base || va + ph[i].p_memsz > t->vm.mmap_end ||
		    ph[i].p_offset + ph[i].p_filesz > size ||
		    ph[i].p_filesz > ph[i].p_memsz) {
			kmem_free(buf, size);
			return EFTYPE;
		}
		memcpy(region + (va - I486_GUEST_BASE),
		    (const uint8_t *)buf + ph[i].p_offset, ph[i].p_filesz);
		if (va + ph[i].p_memsz > maxend)
			maxend = va + ph[i].p_memsz;
	}
	kmem_free(buf, size);
	*basep = base;
	*entryp = base + eh->e_entry;
	t->vm.mmap_cur = (maxend + 0xfff) & ~(uint32_t)0xfff;
	return 0;
}

/*
 * Load image segments + TLS template into the task's region and set
 * up the initial stack.  Shared by load and execve-reload.
 */
static int
i486_setup(struct wasm_i486_task *t, const void *image, size_t size,
    char *const *argv, char *const *envp, const char *path)
{
	const Elf32_Ehdr *eh = image;
	const Elf32_Phdr *ph;
	uint8_t *region = t->vm.m.hbase;
	uint32_t maxend = 0;
	uint32_t phdr_va, entry;
	uint32_t ld_base, run_entry;
	/* static-pie (ET_DYN) images link at 0: bias them into the region */
	const uint32_t load_bias =
	    (eh->e_type == ET_DYN) ? I486_GUEST_BASE : 0;
	int i;

	ph = (const Elf32_Phdr *)((const uint8_t *)image + eh->e_phoff);
	for (i = 0; i < eh->e_phnum; i++, ph++) {
		uint32_t va;

		if (ph->p_type != PT_LOAD)
			continue;
		va = ph->p_vaddr + load_bias;
		if (va < I486_GUEST_BASE ||
		    va + ph->p_memsz >
		    I486_GUEST_BASE + I486_REGION_SIZE ||
		    ph->p_offset + ph->p_filesz > size ||
		    ph->p_filesz > ph->p_memsz)
			return EFTYPE;
		memcpy(region + (va - I486_GUEST_BASE),
		    (const uint8_t *)image + ph->p_offset, ph->p_filesz);
		if (va + ph->p_memsz > maxend)
			maxend = va + ph->p_memsz;
	}
	ph = (const Elf32_Phdr *)((const uint8_t *)image + eh->e_phoff);
	t->tls_tmpl_sz = 0;
	t->tls_static_sz = 0;
	for (i = 0; i < eh->e_phnum; i++) {
		if (ph[i].p_type != PT_TLS)
			continue;
		t->tls_static_sz = (ph[i].p_memsz + 7) & ~(uint32_t)7;
		t->tls_tmpl_sz = ph[i].p_filesz > I486_TLS_MAX ?
		    I486_TLS_MAX : ph[i].p_filesz;
		memcpy(t->tls_tmpl, (const uint8_t *)image + ph[i].p_offset,
		    t->tls_tmpl_sz);
	}
	t->tls_copied = 0;

	phdr_va = i486_phdr_va(eh, ph);
	if (phdr_va != 0)
		phdr_va += load_bias;
	entry = eh->e_entry + load_bias;

	t->vm.img_end = (maxend + 0xfff) & ~(uint32_t)0xfff;
	t->break_cur = t->vm.img_end;
	t->break_max = t->vm.img_end + I486_BRK_RESERVE;
	if (t->break_max > t->vm.m.vbase + t->vm.m.size - (2u << 20))
		t->break_max = t->vm.m.vbase + t->vm.m.size - (2u << 20);
	t->vm.mmap_end = t->vm.m.vbase + t->vm.m.size - (2u << 20);
	t->lwpctl_va = 0;

	/*
	 * Static (no PT_INTERP): start at the program's own entry and let
	 * the whole arena above the brk reserve serve anonymous mmap.
	 * Dynamic: load ld.elf_so above the brk reserve and start there;
	 * ld.elf_so reads the auxv (AT_PHDR/AT_ENTRY name the program,
	 * AT_BASE names itself) then file-backed-mmaps each DT_NEEDED
	 * library into the arena above it.
	 */
	ld_base = 0;
	run_entry = entry;
	t->vm.mmap_cur = t->break_max;
	for (i = 0; i < eh->e_phnum; i++) {
		if (ph[i].p_type != PT_INTERP)
			continue;
		if (i486_load_interp(t, (const char *)image + ph[i].p_offset,
		    &ld_base, &run_entry) != 0)
			return EFTYPE;
		break;
	}

	if (i486_build_stack(t, argv, envp, path, phdr_va, entry, eh->e_phnum,
	    ld_base, run_entry) != 0)
		return ENOMEM;
	if (i486_h(&t->vm.m, run_entry) == NULL)
		return EFTYPE;
	/* verify the copied segments survived the module read */
	ph = (const Elf32_Phdr *)((const uint8_t *)image + eh->e_phoff);
	for (i = 0; i < eh->e_phnum; i++) {
		uint32_t va = ph[i].p_vaddr + load_bias;

		if (ph[i].p_type == PT_LOAD && ph[i].p_filesz != 0 &&
		    memcmp(region + (va - I486_GUEST_BASE),
		    (const uint8_t *)image + ph[i].p_offset,
		    ph[i].p_filesz) != 0) {
			printf("i486: SEG %d MISMATCH after load\n", i);
			return EFTYPE;
		}
	}
	return 0;
}

static int
i486_check_elf(const void *image, size_t size)
{
	const Elf32_Ehdr *eh = image;

	if (size < sizeof(*eh) || memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 ||
	    eh->e_ident[EI_CLASS] != ELFCLASS32 ||
	    eh->e_ident[EI_DATA] != ELFDATA2LSB ||
	    (eh->e_type != ET_EXEC && eh->e_type != ET_DYN) ||
	    eh->e_machine != EM_386)
		return EINVAL;
	if (eh->e_phnum == 0 || eh->e_phnum > 16 ||
	    eh->e_phoff + (size_t)eh->e_phnum * sizeof(Elf32_Phdr) > size)
		return EFTYPE;
	return 0;
}

/*
 * Load an ELF32 EM_386 executable into a fresh guest region.
 * Returns the task handle or NULL (not an i386 ELF, or does not fit).
 */
void *
wasm_i486_load(const void *image, size_t size, char *const *argv,
    char *const *envp, const char *path)
{
	struct wasm_i486_task *t;
	uint8_t *region;

	if (i486_check_elf(image, size) != 0)
		return NULL;

	region = kmem_alloc(I486_REGION_SIZE, KM_SLEEP);
	if (region == NULL)
		return NULL;
	memset(region, 0, I486_REGION_SIZE);

	t = kmem_zalloc(sizeof(*t), KM_SLEEP);
	t->vm.m.hbase = region;
	t->vm.m.vbase = I486_GUEST_BASE;
	t->vm.m.size = I486_REGION_SIZE;
	t->vm.syscall = wasm_i486_syscall;
	t->vm.fpcw = 0x037f;		/* x87 control word (zalloc zeroes the rest) */

	if (i486_setup(t, image, size, argv, envp, path) != 0) {
		kmem_free(region, I486_REGION_SIZE);
		kmem_free(t, sizeof(*t));
		return NULL;
	}
	return t;
}

/*
 * execve support: reload an existing task in place.
 */
int
wasm_i486_reload(struct wasm_i486_task *t, const void *image, size_t size,
    char *const *argv, char *const *envp, const char *path)
{
	int error;

	error = i486_check_elf(image, size);
	if (error != 0)
		return -error;
	memset(t->vm.m.hbase, 0, I486_REGION_SIZE);
	/* fresh process state: the harness resets these too; stale
	 * eflags/TLS/segment bases from the old image derail the
	 * static-pie startup (it branches on flags and relocates
	 * through %gs before crt0 sets anything up) */
	t->vm.s.eflags = 0;
	t->vm.s.regs[R_EAX] = 0;
	t->vm.s.regs[R_EBP] = 0;
	t->vm.tls_base = 0;
	t->vm.seg = 0;
	t->vm.dbg_steps = 0;
	t->vm.fptop = 0;		/* fresh x87 state for the new image */
	t->vm.fpsw = 0;
	t->vm.fpcw = 0x037f;
	memset(t->vm.xmm, 0, sizeof(t->vm.xmm));	/* fresh SSE state */
	/*
	 * exec resets signal dispositions the way POSIX requires: a CAUGHT
	 * handler does not survive exec (reset to SIG_DFL) but an IGNORED
	 * one does.  This is not cosmetic -- it is what protects a
	 * backgrounded job.  With job control off an async job shares the
	 * shell's process group, so the tty's ^C/^Z (ISIG -> pgrp2signal)
	 * reaches it too; only the inherited-and-exec-preserved SIG_IGN it
	 * carries keeps it from dying or stopping.  A blanket reset made
	 * those jobs look "survived" only when the signal happened not to
	 * be delivered, not by real inheritance.  The raw table is
	 * 0=SIG_DFL, 1=SIG_IGN, >1=handler address, so keep the 1s and
	 * zero everything else.  Also clear any synchronous delivery state
	 * carried over from the old image.
	 */
	for (size_t si = 0; si < __arraycount(t->vm.sig_handler); si++)
		if (t->vm.sig_handler[si] != 1)
			t->vm.sig_handler[si] = 0;
	t->vm.sig_restart = 0;
	t->vm.sig_restart_now = 0;
	t->vm.sig_return_eip = 0;
	error = i486_setup(t, image, size, argv, envp, path);
	if (error != 0)
		return -error;
	return 0;
}

/*
 * fork support: snapshot the parent task into an already-prepared
 * child task (caller allocated region + task struct); the child
 * resumes just after the svc with EAX=0, EDX=1 (fork.S convention).
 */
void
wasm_i486_snapshot(struct i486_vm *parent, struct i486_vm *child)
{
	uint8_t *chbase = child->m.hbase;

	memcpy(child, parent, sizeof(struct wasm_i486_task));
	child->m.hbase = chbase;	/* struct copy clobbered it */
	memcpy(chbase, parent->m.hbase, I486_REGION_SIZE);
	child->syscall = wasm_i486_syscall;
	child->s.regs[R_EAX] = 0;
	child->s.regs[R_EDX] = 1;	/* fork.S: pid = EAX & (EDX-1) */
	child->steps = 0;
}

/*
 * Allocate an empty child task (region + struct) for a snapshot.
 */
void *
wasm_i486_task_alloc(void)
{
	struct wasm_i486_task *t;
	uint8_t *region;

	region = kmem_alloc(I486_REGION_SIZE, KM_NOSLEEP);
	if (region == NULL)
		return NULL;
	memset(region, 0, I486_REGION_SIZE);
	t = kmem_zalloc(sizeof(*t), KM_SLEEP);
	t->vm.m.hbase = region;
	t->vm.m.vbase = I486_GUEST_BASE;
	t->vm.m.size = I486_REGION_SIZE;
	return t;
}

/*
 * Run the guest to completion.  SYS_exit unwinds out through this
 * frame via wasm_engine_throw (the svc child path), caught by the
 * guarded slice in wasm_run_child; returning here means hlt.
 */
int
wasm_i486_exec(void *arg)
{
	struct wasm_i486_task *t = arg;
	int rv;

	/* A resumed slice (concurrency mode) re-enters here after a block
	 * left stop set; clear it so i486_run runs from the rewound EIP. */
	t->vm.stop = 0;
	rv = i486_run(&t->vm, wasm_in_child_slice() ? WASM_SLICE_STEPS : 0);

	if (rv == I486_STEP)
		return WASM_YIELD;	/* cooperative preemption: yield slice */

	if (rv != I486_OK) {
		uint8_t *p = i486_h(&t->vm.m, t->vm.s.eip);
		int bj;

		printf("i486: fault rv=%d eip=%08x (op %02x)\n", rv,
		    t->vm.s.eip, p != NULL ? *p : 0xffu);
		{
			uint8_t *q = i486_h(&t->vm.m, t->vm.s.eip - 8);

			if (q != NULL) {
				printf("i486: bytes@eip-8:");
				for (bj = 0; bj < 24; bj++)
					printf(" %02x", q[bj]);
				printf("\n");
			}
		}
		printf("i486: eax=%08x ebx=%08x ecx=%08x edx=%08x\n",
		    t->vm.s.regs[R_EAX], t->vm.s.regs[R_EBX],
		    t->vm.s.regs[R_ECX], t->vm.s.regs[R_EDX]);
		printf("i486: esi=%08x edi=%08x esp=%08x ebp=%08x efl=%08x\n",
		    t->vm.s.regs[R_ESI], t->vm.s.regs[R_EDI],
		    t->vm.s.regs[R_ESP], t->vm.s.regs[R_EBP],
		    t->vm.s.eflags);
		{
			uint8_t *sp = i486_h(&t->vm.m,
			    t->vm.s.regs[R_ESP] - 0x20);
			int j;

			if (sp != NULL) {
				printf("i486: stk@esp-20:");
				for (j = 0; j < 0x30; j++)
					printf(" %02x", sp[j]);
				printf("\n");
			}
		}
		return 139;
	}
	return 0;
}

void
wasm_i486_free(void *arg)
{
	struct wasm_i486_task *t = arg;

	if (t == NULL)
		return;
	kmem_free(t->vm.m.hbase, I486_REGION_SIZE);
	kmem_free(t, sizeof(*t));
}

/*
 * execsw for ELF32 EM_386 binaries, so the kernel's own execve() can
 * start an i386 program -- which it needs to run the real /sbin/init
 * (PID 1) of a stock image.  Guest processes started by init use the
 * interpreter's own fork/execve-reload path, not this handler, so the
 * only caller is start_init; argv[0]=path and an empty environment are
 * all init(8) needs (the rescue /etc/rc sets its own PATH).
 *
 * The loaded task is stashed and run by wasm_i486_pid1_run(), which
 * setregs() arms as the LWP entry through the existing wasm_user_entry
 * wrapper (ep_entry carries that function pointer, called as main()).
 */
static void *i486_pid1_task;

static void
wasm_i486_pid1_run(void)
{

	if (i486_pid1_task != NULL)
		wasm_i486_exec(i486_pid1_task);
}

static int
i486_read_vp(struct vnode *vp, kauth_cred_t cred, void **bufp, size_t *sizep)
{
	struct vattr va;
	struct uio uio;
	struct iovec iov;
	uint8_t *buf;
	size_t size;
	int error;

	vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	error = VOP_GETATTR(vp, &va, cred);
	if (error != 0 || va.va_size == 0 || va.va_size > (64 << 20)) {
		VOP_UNLOCK(vp);
		return error != 0 ? error : ENOEXEC;
	}
	size = (size_t)va.va_size;
	buf = kmem_alloc(size, KM_SLEEP);
	iov.iov_base = buf;
	iov.iov_len = size;
	uio.uio_iov = &iov;
	uio.uio_iovcnt = 1;
	uio.uio_offset = 0;
	uio.uio_resid = (ssize_t)size;
	uio.uio_rw = UIO_READ;
	UIO_SETUP_SYSSPACE(&uio);
	error = VOP_READ(vp, &uio, 0, cred);
	VOP_UNLOCK(vp);
	if (error != 0 || uio.uio_resid != 0) {
		kmem_free(buf, size);
		return error != 0 ? error : ENOEXEC;
	}
	*bufp = buf;
	*sizep = size;
	return 0;
}

static int
exec_i486_makecmds(struct lwp *l, struct exec_package *epp)
{
	const Elf32_Ehdr *eh = epp->ep_hdr;
	char *argv0[2];
	char *envp0[1];
	void *image;
	size_t size;
	void *task;
	int error;

	if (epp->ep_hdrvalid < sizeof(*eh) ||
	    memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0)
		return ENOEXEC;
	if (eh->e_ident[EI_CLASS] != ELFCLASS32 || eh->e_machine != EM_386)
		return ENOEXEC;

	error = i486_read_vp(epp->ep_vp, l->l_cred, &image, &size);
	if (error != 0)
		return error;

	argv0[0] = __UNCONST(epp->ep_kname);
	argv0[1] = NULL;
	envp0[0] = NULL;

	task = wasm_i486_load(image, size, argv0, envp0, epp->ep_kname);
	kmem_free(image, size);
	if (task == NULL)
		return ENOEXEC;

	i486_pid1_task = task;
	epp->ep_entry = (vaddr_t)(uintptr_t)wasm_i486_pid1_run;
	epp->ep_vm_minaddr = VM_MIN_ADDRESS;
	epp->ep_vm_maxaddr = VM_MAX_ADDRESS;
	epp->ep_taddr = 0;
	epp->ep_tsize = 0;
	epp->ep_daddr = 0;
	epp->ep_dsize = 0;

	error = exec_setup_stack(l, epp);
	if (error != 0)
		return error;

	/*
	 * Seed fd 0/1/2 on /dev/console for PID1.  Real init(8) expects
	 * them and never opens the console itself; the kernel-execve boot
	 * path (unlike the WASM_SYS_spawn path) does not seed them either,
	 * so init's first write() would return EBADF and the console stay
	 * dead.  Do it here, in the execve context, where kernel namei
	 * resolves absolute paths against the mounted root -- by the time
	 * the guest entry runs, that context is gone and the /dev/console
	 * lookup fails ENOENT.
	 */
	if (l->l_proc->p_pid == 1) {
		struct tmpfs_args ta;
		register_t rv;
		struct sys_open_args oa;
		int j, e2;
		mode_t saved_cmask;


		/*
		 * The stock rescue image ships an empty /dev: its rc runs
		 * no MAKEDEV and the rescue/etc sets carry no device nodes.
		 * The md root is a read-only FFS, so nodes cannot be made on
		 * it either.  The real smolBSD kernel mounts a tmpfs on /dev
		 * and populates the nodes before init(8) starts; do the same
		 * so init gets fd 0/1/2 on /dev/console.  Done here, in the
		 * execve context, where kernel namei resolves against the
		 * mounted root.
		 */
		/*
		 * do_sys_mknod/mkdir mask the mode with the process umask
		 * (cwdi_cmask): 0666 would silently become 0644 and deny a
		 * non-root login shell (bsdshell's `login -f -p bsd`) write
		 * access to /dev/tty and /dev/null -- ksh then warns "No
		 * controlling tty (open /dev/tty: Permission denied)".
		 * Clear the mask for the seeding so the modes below are
		 * exact (0666 shared nodes, 0600 console), restore after.
		 */
		saved_cmask = l->l_proc->p_cwdi->cwdi_cmask;
		l->l_proc->p_cwdi->cwdi_cmask = 0;
		memset(&ta, 0, sizeof(ta));
		ta.ta_version = TMPFS_ARGS_VERSION;
		ta.ta_root_mode = 0777;
		e2 = do_sys_mount(l, "tmpfs", UIO_SYSSPACE, "/dev", 0,
		    &ta, UIO_SYSSPACE, sizeof(ta), &rv);
		if (e2 != 0)
			printf("i486: mount tmpfs /dev failed: %d\n", e2);
		e2 = do_sys_mknod(l, "/dev/console", S_IFCHR | 0600,
		    cn_tab->cn_dev, UIO_SYSSPACE);
		if (e2 != 0)
			printf("i486: mknod /dev/console failed: %d\n", e2);

		SCARG(&oa, path) = (long)(uintptr_t)"/dev/console";
		SCARG(&oa, flags) = O_RDWR;
		SCARG(&oa, mode) = 0;
		for (j = 0; j < 3; j++)
			(void)sys_open(l, &oa, &rv);

		/*
		 * mknod /dev/tty as the ctty node (ctty_cdevsw), matching how
		 * a real /dev/tty works: one generic node whose meaning is
		 * resolved per-process in the ctty driver's open/read/write/
		 * ioctl (cttyvp()), not baked into the devnode.  A process
		 * with a controlling terminal -- a tmux pane shell and its
		 * jobs, which acquire a real pty ctty (the i486 shim fakes
		 * the job-control ioctls only on the *console* fd; a pane fd
		 * takes the real ioctl path, so its TIOCSCTTY succeeded) --
		 * resolves /dev/tty to its own pty.  This fixes programs that
		 * read /dev/tty directly rather than stdin (ssh host-key and
		 * password prompts, doas passphrases) from landing on the
		 * console and wedging once tmux has drained the console ring.
		 *
		 * The console device itself is never adopted as a controlling
		 * terminal on this port: the i486 exec shim answers TIOCSCTTY
		 * on console fds without the real tty ioctl, so init and the
		 * console shells never set PL_CONTROLT/s_ttyvp.  Pointing
		 * /dev/tty straight back at cn_dev for everyone -- what the
		 * old code did, and the cause of the pane hang above -- would
		 * keep them working but break the panes; instead the ctty
		 * driver falls back to cn_dev only for those never-had-a-ctty
		 * processes (and for setsid/cron jobs that cleared it), via
		 * the __WASM block in sys/kern/tty_tty.c.  Mode 0666 matches a
		 * real /dev/tty; the ctty major is resolved below, not
		 * hardcoded (slot 3 in this build, but it is registration-
		 * assigned, so validate by open semantics, not by number).
		 */
		{
			extern const struct cdevsw ctty_cdevsw;
			int cttypm = cdevsw_lookup_major(&ctty_cdevsw);

			if (cttypm >= 0) {
				e2 = do_sys_mknod(l, "/dev/tty",
				    S_IFCHR | 0666, makedev(cttypm, 0),
				    UIO_SYSSPACE);
				if (e2 != 0)
					printf("i486: mknod /dev/tty "
					    "failed: %d\n", e2);
			} else
				printf("i486: no ctty major for /dev/tty\n");
		}

		/*
		 * The standard null/zero/random/urandom nodes.  The image
		 * ships no device nodes and basicrc only makes /dev/fd and
		 * the ttyVI ports, so a service whose rc redirects to
		 * /dev/null (every `>/dev/null 2>&1') or whose daemons seed
		 * entropy dies with ENOENT.  null/zero are minors of the mem
		 * cdevsw (the major zerodev already carries); random/urandom
		 * are the rnd cdevsw minors.
		 */
		e2 = do_sys_mknod(l, "/dev/null", S_IFCHR | 0666,
		    makedev(major(zerodev), DEV_NULL), UIO_SYSSPACE);
		if (e2 != 0)
			printf("i486: mknod /dev/null failed: %d\n", e2);
		e2 = do_sys_mknod(l, "/dev/zero", S_IFCHR | 0666,
		    zerodev, UIO_SYSSPACE);
		if (e2 != 0)
			printf("i486: mknod /dev/zero failed: %d\n", e2);
		{
			extern const struct cdevsw rnd_cdevsw;
			int rndmaj = cdevsw_lookup_major(&rnd_cdevsw);

			/*
			 * Only /dev/urandom (non-blocking).  /dev/random
			 * (minor 0) blocks until the entropy pool is seeded,
			 * and the wasm port has no entropy source -- the boot
			 * banner even warns "system needs entropy" -- so any
			 * reader would hang forever.  Userspace that wants
			 * randomness uses /dev/urandom or getentropy(2).
			 */
			if (rndmaj >= 0) {
				e2 = do_sys_mknod(l, "/dev/urandom",
				    S_IFCHR | 0666,
				    makedev(rndmaj, RND_DEV_URANDOM),
				    UIO_SYSSPACE);
				if (e2 != 0)
					printf("i486: mknod /dev/urandom "
					    "failed: %d\n", e2);
			} else
				printf("i486: no rnd major for /dev/urandom\n");
		}

		/*
		 * /dev/md0a: the md(4) root-disk node.  basicrc rewrites
		 * fstab's device column to /dev/md0a and then runs
		 * `mount -u -o rw /dev/md0a /` and `mount -a`; with no such
		 * node every fstab entry fails to resolve -- "mount_ffs:
		 * realpath '/dev/md0a' failed" and "mount_tmpfs: tmpfs on
		 * /var/shm: Invalid argument".  rootdev is the md0a dev_t
		 * the kernel mounted root from (systm.h).
		 */
		e2 = do_sys_mknod(l, "/dev/md0a", S_IFBLK | 0640, rootdev,
		    UIO_SYSSPACE);
		if (e2 != 0)
			printf("i486: mknod /dev/md0a failed: %d\n", e2);

		/*
		 * Unix98 ptys for tmux (and posix_openpt/grantpt/unlockpt):
		 * mknod /dev/ptm (the ptm multiplexer, minor 0) and mount
		 * ptyfs at /dev/pts.  Opening /dev/ptm allocates a master;
		 * grantpt()/TIOCPTMGET then has pty_grant_slave() create the
		 * matching /dev/pts/N slave node inside the ptyfs mount.
		 * Without these tmux's server cannot put a pane on a pty and
		 * exits ("server exited unexpectedly").
		 */
		{
			extern const struct cdevsw ptm_cdevsw;
			struct ptyfs_args pa;
			int ptmmaj = cdevsw_lookup_major(&ptm_cdevsw);

			if (ptmmaj >= 0) {
				e2 = do_sys_mknod(l, "/dev/ptm",
				    S_IFCHR | 0666, makedev(ptmmaj, 0),
				    UIO_SYSSPACE);
				if (e2 != 0)
					printf("i486: mknod /dev/ptm "
					    "failed: %d\n", e2);
			} else
				printf("i486: no ptm major for /dev/ptm\n");
			e2 = do_sys_mkdir("/dev/pts", 0755, UIO_SYSSPACE);
			if (e2 != 0 && e2 != EEXIST)
				printf("i486: mkdir /dev/pts failed: %d\n",
				    e2);
			memset(&pa, 0, sizeof(pa));
			pa.version = PTYFS_ARGSVERSION;
			pa.gid = 0;
			pa.mode = 0620;
			e2 = do_sys_mount(l, "ptyfs", UIO_SYSSPACE, "/dev/pts",
			    0, &pa, UIO_SYSSPACE, sizeof(pa), &rv);
			if (e2 != 0)
				printf("i486: mount ptyfs /dev/pts failed: "
				    "%d\n", e2);
		}

		l->l_proc->p_cwdi->cwdi_cmask = saved_cmask;
	}

	return 0;
}

static struct execsw exec_i486_execsw[] = {
	{
		.es_hdrsz = sizeof(Elf32_Ehdr),
		.es_makecmds = exec_i486_makecmds,
		.es_emul = &emul_netbsd,
		.es_prio = EXECSW_PRIO_ANY,
		.es_arglen = 0,
		.es_copyargs = copyargs,
		.es_setregs = NULL,
		.es_coredump = NULL,
		.es_setup_stack = exec_setup_stack,
	},
};

MODULE(MODULE_CLASS_EXEC, exec_i486, NULL);

static int
exec_i486_modcmd(modcmd_t cmd, void *arg)
{

	switch (cmd) {
	case MODULE_CMD_INIT:
		return exec_add(exec_i486_execsw,
		    __arraycount(exec_i486_execsw));

	case MODULE_CMD_FINI:
		return exec_remove(exec_i486_execsw,
		    __arraycount(exec_i486_execsw));

	default:
		return ENOTTY;
	}
}
