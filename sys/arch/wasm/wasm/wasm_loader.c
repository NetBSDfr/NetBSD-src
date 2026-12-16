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
 * wasm_loader: host-mediated loader for wasm user modules.
 *
 * The kernel cannot compile or instantiate wasm by itself: that is a
 * host (embedder) privilege.  The loop is:
 *
 *   kernel: wasm_host_load_module(bytes) -> host compiles + instantiates
 *           the module, wiring its env.svc import to our exported
 *           wasm_user_svc() directly (a wasm function import, no JS
 *           trampoline), wiring env.memory to the shared linear
 *           memory, and storing the module's _start in the next slot
 *           of our exported function table; returns that slot.
 *   kernel: wasm_user_start(slot, argp) (wasm_callin.s) -> call_indirect
 *           through the table straight into _start(argp); the return
 *           value is the program's exit code.  Keeping this chain in
 *           wasm frames is what lets a blocking svc suspend the epoch
 *           via JSPI (a JS frame in between would trap).
 *   user:   svc(nr, argp) -> wasm_user_svc() here, directly.
 *
 * Shared memory (B1): user modules import the kernel's own linear
 * memory, so pointers pass unmodified across every boundary.  Data
 * isolation (per-instance memory) is a later phase.  Modules are
 * linked with --global-base/--stack-first inside the user window
 * (see rootimg.h) so their data and stack avoid the kernel's own
 * image, stack, and the exec'd argv area; uvm page allocation does
 * not reach that deep in practice yet, but the real carve-out comes
 * with per-instance memory.
 *
 * The syscall ABI (v1) is the svc import below: NetBSD SYS_* numbers,
 * args as the matching sys_*_args struct in shared memory, straight
 * into the kernel's real sys_* implementations.  _start receives a
 * wasm_start_info block (argc/argv/envc/envp).
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/atomic.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/kmem.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/ptrace.h>	/* proc_reparent */
#include <sys/poll.h>
#include <sys/select.h>
#include <sys/socketvar.h>
#include <sys/resourcevar.h>
#include <sys/signalvar.h>
#include <sys/syncobj.h>
#include <sys/systm.h>
#include <sys/time.h>
#include <sys/syscall.h>
#include <sys/syscallargs.h>
#include <sys/vnode.h>
#include <sys/wait.h>

#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/socketvar.h>
#include <net/if.h>

#include <uvm/uvm_extern.h>

#include <arch/wasm/wasm/emul_i486.h>

#include <lib/libkern/libkern.h>

/*
 * Host loader service (imports).  The host keeps instance handles
 * until unload; see wasmrun/run.mjs.
 */
int32_t	wasm_host_load_module(uint32_t, uint32_t)
	    __attribute__((import_module("host"), import_name("load_module")));
void	wasm_host_unload_module(int32_t)
	    __attribute__((import_module("host"), import_name("unload_module")));

/*
 * JSPI blocking support.  The host calls wasm_set_jspi(1) before
 * boot when it can suspend wasm stacks (WebAssembly.promising +
 * Suspending).  A syscall that would block then calls wasm_host_wait
 * with a reason code (the Suspending callback receives it: the host
 * must not short-circuit a child wait just because console input is
 * queued) and retries.  Without the flag, EWOULDBLOCK is returned to
 * the guest as before.
 */
#define	WASM_WAIT_INPUT	0	/* retry once console input exists */
#define	WASM_WAIT_CHILD	1	/* retry once a child changed state */

void	wasm_host_wait(int32_t)
	    __attribute__((import_module("host"), import_name("wait")));

static int wasm_jspi;

int	wasm_set_jspi(int);
int
wasm_set_jspi(int v)
{
	wasm_jspi = v;
	return 0;
}

/*
 * Concurrency mode.  The host calls wasm_set_concurrency(1) when it runs a
 * round-robin child scheduler.  A syscall that would block on an
 * inter-process event then returns WASM_BLOCK (ending the child's slice so
 * another child can run) instead of suspending the whole epoch via JSPI.
 * With the flag off (default) the epoch model is serial and behaves exactly
 * as before: one child slice at a time, resumed only on console input.
 */
static int wasm_concurrency;

int	wasm_set_concurrency(int);
int
wasm_set_concurrency(int v)
{
	wasm_concurrency = v;
	return 0;
}

/*
 * Socket-syscall diagnostic.  The host calls wasm_set_socktrace(1) to trace
 * unix-domain socket syscalls (entry + result) so a stalled client/server
 * handshake can be located.  Off by default; the demo path is unaffected.
 */
static int wasm_sock_trace;

int	wasm_set_socktrace(int);
int
wasm_set_socktrace(int v)
{
	wasm_sock_trace = v;
	return 0;
}

/* true for the unix-domain socket syscalls we route to the kernel */
static bool
wasm_sock_svc_p(int nr)
{

	switch (nr) {
	case SYS___socket30: case SYS_bind: case SYS_listen:
	case SYS_connect: case SYS_accept: case SYS_sendto:
	case SYS_recvfrom: case SYS_getsockname: case SYS_getpeername:
	case SYS_setsockopt: case SYS_readv: case SYS_writev:
	case SYS_poll: case SYS___pollts50:
		return true;
	default:
		return false;
	}
}

/* netinet/ip_input.c, compiled under WASM_EPOCH_NETISR (see WASM config). */
void	ip_input_drain(void);

/* arch/wasm/wasm/if_wio.c: move host-delivered inbound packets onto ip_pktq. */
int	wio_rx_drain(void);
int	wio_rx_pending(void);

/* Bumped when a child may have produced inter-process data (write/connect/
 * ...) or when the net drain delivered host frames: wakes poll-blocked
 * peers to re-probe.  Declared early for wasm_net_drain; used below. */
static uint64_t wasm_activity;

/*
 * Drain the IPv4 input queue.  looutput does not deliver loopback frames
 * inline: it enqueues them to ip_pktq for the softnet task.  The epoch
 * model runs no softints, so without this a loopback packet never reaches
 * ip_input and any loopback traffic (a TCP handshake, ping, nc...) stalls
 * forever.  Called at the syscall boundary with the kernel lock held (the
 * same context softnet would use, NET_MPSAFE off).  ip_input -> tcp_output
 * -> looutput re-enqueues, so ip_input_drain loops until empty: one call
 * finishes a full loopback round-trip.
 */
static void
wasm_net_drain(void)
{
	int n;

	/*
	 * ip_input() and the TCP drop-and-reacquire pairs run with
	 * NET_MPSAFE off and assume softnet_lock is held (the contract
	 * documented above).  wasm_user_svc() calls sys_* directly and
	 * does not hold it, so a tcp path that does mutex_exit() then
	 * mutex_enter(softnet_lock) would acquire an unheld lock and
	 * leak it to the next tenant of the lwp (seen as a spurious
	 * "locking against myself" panic in a later socket()).  Take
	 * softnet_lock around the drain to honour the contract.
	 */
	mutex_enter(softnet_lock);
	n = wio_rx_drain();
	ip_input_drain();
	mutex_exit(softnet_lock);
	/*
	 * Host-delivered frames landed in some socket's so_rcv.  Bump the
	 * activity counter so poll-blocked children re-run and re-probe:
	 * wio_rx_pending() alone is not enough, because this drain (any
	 * process's syscall entry) empties the ring before the sleeper's
	 * runnable check runs, and the sleeper would never learn its socket
	 * became readable (seen as ssh polling forever with 1120 bytes
	 * sitting in so_rcv).
	 */
	if (n > 0)
		wasm_activity++;
}

/* wasm_callin.s: call_indirect into the user module's _start */
int32_t	wasm_user_start(int32_t, uint32_t);

/* wasm_callin.s: stack-pointer save/restore around a throw unwind */
void	wasm_sp_save(int *);
void	wasm_sp_restore(int *);

int	wasm_user_svc(int, int);
static void	wasm_child_post_chld(pid_t);
void	wasm_clock_tick(void);
int	wasm_loader_load(struct vnode *, size_t, const char *);
void	wasm_loader_run(void);
int	wasm_child_spawn(const char *, char *const *);
sigset_t *wasm_mask_home(struct proc *);

/*
 * Startup info handed to _start as its single argument (wasm exports
 * take one i32): the classic argc/argv/envc/envp, with pointers as
 * u32 words into the shared linear memory.
 */
struct wasm_start_info {
	int32_t		argc;
	uint32_t	argv;	/* char *[argc + 1], NULL-terminated */
	int32_t		envc;
	uint32_t	envp;	/* char *[envc + 1], NULL-terminated */
};

static struct wasm_start_info wasm_si;
static char *wasm_argv[2];
static char wasm_e0[] = "PATH=/rescue:/bin:/sbin:/usr/bin:/usr/sbin";
static char wasm_e1[] = "HOME=/root";
static char wasm_e2[] = "SHELL=/rescue/sh";
static char wasm_e3[] = "TERM=dumb";
static char *wasm_envp[] = { wasm_e0, wasm_e1, wasm_e2, wasm_e3, NULL };

int	wasm_read_file(const char *, void **, size_t *);
int	wasm_i486_fork(struct i486_vm *);
static char wasm_arg0[128];

/*
 * Per-proc signal-mask home.  The wasm epoch runs every guest as one shared
 * host LWP (lwp0/curlwp, retargeted via curlwp->l_proc), so curlwp->l_sigmask
 * is a single global slot: a parent shielding SIGTSTP around its fg wait leaks
 * that value into a later-resumed sibling slice, so a child's pending SIGTSTP
 * looks masked forever and a fg job never stops on ^Z.  Each guest proc forked
 * by wasm_proc_fork owns a synthetic idle LWP in p_lwps (never scheduled);
 * its l_sigmask is that proc's authoritative mask -- read by the runnable gate
 * (pump context) and the boundary drain (child context) and written back by
 * SYS___sigprocmask14.  Returns NULL for init (proc 1, which runs on lwp0
 * itself) or a proc with no synthetic LWP: callers then use curlwp->l_sigmask,
 * so init stays on the pure-HEAD path and can never be corrupted by this.
 */
sigset_t *
wasm_mask_home(struct proc *p)
{
	struct lwp *l;

	if (p == NULL || p == initproc)
		return NULL;
	l = LIST_FIRST(&p->p_lwps);
	return l != NULL ? &l->l_sigmask : NULL;
}

/*
 * Real-module support (used by exec_wasm32 for files that carry the
 * wasm magic rather than a WASMUSER stub).
 *
 * Loading happens at makecmds time while the vnode is still open;
 * the resulting handle is parked until the epoch enters the program.
 * One pending module at a time: this system execs init once and
 * never again, so a global is honest v1 scope.
 */
#define	WASM_MODULE_MAXSIZE	(16 * 1024 * 1024)

static int32_t wasm_pending_slot = -1;

int
wasm_loader_load(struct vnode *vp, size_t size, const char *kname)
{
	uint8_t *buf;
	int32_t slot;
	int error;

	if (size == 0 || size > WASM_MODULE_MAXSIZE)
		return EFTYPE;

	buf = kmem_alloc(size, KM_SLEEP);
	error = vn_rdwr(UIO_READ, vp, buf, size, (off_t)0, UIO_SYSSPACE,
	    IO_UNIT, kauth_cred_get(), NULL, NULL);
	if (error != 0) {
		kmem_free(buf, size);
		return error;
	}

	slot = wasm_host_load_module((uint32_t)(uintptr_t)buf,
	    (uint32_t)size);
	kmem_free(buf, size);
	if (slot < 0)
		return EFTYPE;

	strlcpy(wasm_arg0, kname, sizeof(wasm_arg0));
	wasm_argv[0] = wasm_arg0;
	wasm_argv[1] = NULL;
	wasm_si.argc = 1;
	wasm_si.argv = (uint32_t)(uintptr_t)wasm_argv;
	wasm_si.envc = 0;
	wasm_si.envp = (uint32_t)(uintptr_t)wasm_envp;

	wasm_pending_slot = slot;
	return 0;
}

/*
 * Epoch entry for a real module (ep_entry round-trip; see
 * wasm_user_entry).  _start receives the startup info block.
 */
void
wasm_loader_run(void)
{
	int32_t slot, rv;

	if (wasm_pending_slot < 0) {
		printf("wasm: no module pending\n");
		return;
	}
	slot = wasm_pending_slot;
	wasm_pending_slot = -1;

	rv = wasm_user_start(slot, (uint32_t)(uintptr_t)&wasm_si);
	printf("wasm: module exited with %d\n", rv);
	wasm_host_unload_module(slot);
}

/*
 * Multi-process support (M1): host-instantiated child processes.
 *
 * init spawns children with the WASM_SYS_spawn svc call: the kernel
 * reads the module from the root FFS, has the host instantiate it
 * (shared memory, shared svc import, _start in our function table),
 * and wraps it in a real struct proc with its own fd table (the
 * fork1 recipe minus lwp/signal machinery: children run on init's
 * lwp with l_proc and l_fd swapped for the duration of a slice).
 *
 * Scheduling is host-driven and cooperative: a child runs only when
 * the epoch is already suspended -- wait6 suspends via JSPI, and the
 * host then calls wasm_run_child (promising), so a child that blocks
 * on input suspends in turn and resumes when input arrives.  A child
 * runs to completion: return from _start or SYS_exit (the latter
 * unwinds through wasm_engine_guarded, the same mechanism reboot
 * uses).  No preemption.
 *
 * The child's frames live on the kernel's own wasm stack below the
 * suspended init frames: safe while at most one child runs at a
 * time, which the host scheduler guarantees.  Per-process stacks
 * (sp_run) come with multi-suspend scheduling.
 */
/* Concurrent-process slots.  Each forked/exec'd guest child occupies one
 * slot for its whole lifetime (freed only when its parent wait()s it, see
 * wasm_child_wait).  8 was enough for a single shell plus a pipeline but
 * tmux needs a server, a client, a shell per pane and the commands they
 * run, and the boot scripts leave a few unreaped slots behind -- so size
 * it generously.  The array is ~250 B/slot; 64 slots is ~16 KB of static
 * data, negligible against the 1 GB linear memory. */
#define	WASM_CHILD_MAX	64
#define	WASM_SYS_spawn	512	/* svc extension: { path, argv } */
#define	WASM_SPAWN_ARGC_MAX	16

/* Why a child's slice ended blocked (c_block_reason).  The host pump uses
 * this to avoid busy-re-running a child whose block condition is not yet
 * met: a child waiting on console input is only runnable once a line has
 * arrived, and a child waiting in wait6 only once one of its children has
 * exited.  Without this the pump re-ran both every cycle, so a shell
 * waiting on a child (e.g. ksh inside ksh) spun at 100% CPU. */
#define	WASM_CBLOCK_NONE	0	/* not blocked */
#define	WASM_CBLOCK_YIELD	1	/* preempted (slice budget): runnable */
#define	WASM_CBLOCK_CONSOLE	2	/* reading terminal: runnable on input */
#define	WASM_CBLOCK_CHILD	3	/* wait6: runnable when a child exited */
#define	WASM_CBLOCK_SOCKET	4	/* non-blocking connect: runnable (poll) */
#define	WASM_CBLOCK_POLL	5	/* poll()/pty-read: no events yet */
#define	WASM_CBLOCK_TIME	6	/* nanosleep: runnable at the deadline */
#define	WASM_CBLOCK_KEVENT	7	/* kevent: events, input, or timeout */
#define	WASM_CBLOCK_STOP	8	/* SIGTSTP/SIGSTOP job stop: runnable again
					 * only on SIGCONT (or a default-terminating
					 * signal that must kill it) */
#define	WASM_PSELECT_MAXFD	128	/* pselect fd cap (one pollfd per fd) */

int	wasm_console_has_input(void);	/* nullcons_subr.c: line in input ring */

struct wasm_spawn_args {
	uint32_t	path;
	uint32_t	argv;	/* NULL-terminated char *[], may be 0 */
};

struct wasm_child {
	struct proc	*c_proc;	/* NULL: slot free */
	pid_t		c_parent;	/* p_pid of the spawning process */
	int32_t		c_slot;		/* host function-table slot */
	int	c_started;
	int	c_forked;	/* fd table inherited, no console seed */
	int	c_seeded;	/* console fd 0/1/2 already opened (first slice) */
	int	c_running;
	int	c_block;	/* slice ended blocked on an inter-process event
				 * (concurrency mode): proc/fd/guest state kept
				 * intact so the host can resume this child */
	int	c_block_reason;	/* WASM_CBLOCK_*: what c_block is waiting on, so
				 * the host pump does not busy-re-run a child
				 * whose block condition is not yet satisfied */
	uint64_t c_block_activity;	/* wasm_activity at poll-block time: the
				 * child is runnable again once it changes (a peer
				 * produced data) or input/child-exit wakes it */
	uint64_t c_block_wake;	/* CBLOCK_TIME: nanouptime-usec deadline; kept
			 * across slice entry (only the sleep service clears it) */
	int	c_kev_pending;	/* kevent(): fd of the kqueue whose changelist
			 * was already applied before a block; retries must pass
			 * nchanges=0 (kevent is stateful unlike poll).  Kept
			 * across slice entry, like c_block_wake; -1 = none. */
	int	c_exited;
	int		c_exitcode;
	int		c_sigterm;	/* Ctrl-C: terminate at next svc boundary */
	int		c_sigtstp;	/* Ctrl-Z: stop at next svc boundary */
	int		c_termsig;	/* signal it died from (wait status) */
	int		c_stopsig;	/* signal it stopped from (W_STOPCODE) */
	int		c_stop_reported;	/* a WUNTRACED wait already reported this
					 * stop: report each stop event once, so a
					 * later death still yields its own, second
					 * status (never coalesced with the stop) */
	int		c_wait_wuntrace;	/* this child blocked in a job-control
					 * wait (wait6 WUNTRACED, or sigsuspend
					 * awaiting a job): the CBLOCK_CHILD gate
					 * must also wake it when a child stops, not
					 * only when one exits -- else a ^Z'd fg job
					 * never returns the prompt.  0 = exit-only */
	int		c_rv;		/* _start return value */
	void		*c_i486;	/* i486 guest task, NULL for wasm */
	struct wasm_start_info c_si;
	char		c_arg0[128];
	char		*c_argv[WASM_SPAWN_ARGC_MAX + 1];
};

static struct wasm_child wasm_children[WASM_CHILD_MAX];
static int wasm_current_child = -1;	/* running child index, -1 = init */
static int wasm_console_reader;		/* current child is blocked reading
					 * the console (the prompt reader):
					 * Ctrl-C must not terminate it -- the
					 * line discipline discards the line. */
static int wasm_slice_sp;		/* SP across a throw unwind */

extern int wasm_engine_guarded(void (*)(void *), void *);
extern void wasm_engine_throw(void);
extern int wasm_engine_depth_suspend(void);
extern void wasm_engine_depth_resume(int);
int	sys_getpid_with_ppid(struct lwp *, const void *, register_t *);
int	sys_getuid(struct lwp *, const void *, register_t *);
int	sys_getgid(struct lwp *, const void *, register_t *);
void	*wasm_i486_load(const void *, size_t, char *const *, char *const *,
	    const char *);
int	wasm_i486_exec(void *);
void	wasm_i486_free(void *);
void	wasm_i486_snapshot(struct i486_vm *, struct i486_vm *);
void	*wasm_i486_task_alloc(void);

/*
 * wasm_proc_fork: the fork1 recipe without lwp, signals, or address
 * space (B1 shares init's vmspace outright); used for both wasm and
 * i486 children.  Returns the new proc, ready for fd/cwd defaults,
 * or NULL.
 */
static struct proc *
wasm_proc_fork(struct proc *p1, int copyfds)
{
	struct proc *p2 = proc_alloc();

	if (p2 == NULL)
		return NULL;
	memset(&p2->p_startzero, 0,
	    (unsigned)((char *)&p2->p_endzero - (char *)&p2->p_startzero));
	memcpy(&p2->p_startcopy, &p1->p_startcopy,
	    (unsigned)((char *)&p2->p_endcopy - (char *)&p2->p_startcopy));
	p2->p_stackbase = p1->p_stackbase;
	TAILQ_INIT(&p2->p_sigpend.sp_info);
	LIST_INIT(&p2->p_lwps);
	LIST_INIT(&p2->p_sigwaiters);
	p2->p_flag = p1->p_flag & PK_32;
	p2->p_emul = p1->p_emul;
	p2->p_execsw = p1->p_execsw;
	mutex_init(&p2->p_stmutex, MUTEX_DEFAULT, IPL_HIGH);
	mutex_init(&p2->p_auxlock, MUTEX_DEFAULT, IPL_NONE);
	rw_init(&p2->p_reflock);
	cv_init(&p2->p_waitcv, "wasmwait");
	cv_init(&p2->p_lwpcv, "wasmlwp");
	p2->p_lock = mutex_obj_alloc(MUTEX_DEFAULT, IPL_NONE);
	kauth_proc_fork(p1, p2);
	p2->p_raslist = NULL;
	p2->p_textvp = NULL;
	p2->p_path = NULL;
	p2->p_fd = copyfds ? fd_copy() : fd_init(NULL);
	p2->p_cwdi = cwdinit();
	lim_addref(p1->p_limit);
	p2->p_limit = p1->p_limit;
	p2->p_sflag = 0;
	p2->p_slflag = 0;
	p2->p_lflag = 0;
	p2->p_pptr = p1;
	p2->p_ppid = p1->p_pid;
	LIST_INIT(&p2->p_children);
	p2->p_aio = NULL;
	p2->p_mqueue_cnt = 0;
	p2->p_sigacts = sigactsinit(p1, 0);
	p2->p_stats = pstatscopy(p1->p_stats);
	p2->p_vmspace = p1->p_vmspace;
	p2->p_vmspace->vm_refcnt++;
	p2->p_md = p1->p_md;
	p2->p_stat = SACTIVE;
	/*
	 * Give the child a single synthetic idle LWP.  The wasm epoch model
	 * runs every guest as one real lwp0 retargeted via curlwp->l_proc, so
	 * a forked child would otherwise be an SACTIVE proc with an empty
	 * p_lwps list.  libkvm's kvm_getlwps() then returns a non-NULL
	 * zero-length array and ps/top report "Inconsistent LWP state" (plus
	 * garbage CPU/STARTED columns).  This LWP is never scheduled: it is
	 * not on any run queue and not in alllwp, and SYS_kill is a no-op in
	 * the wasm loader, so nothing can make it runnable.  l_cpu/l_mutex are
	 * copied from curlwp (single CPU; lwp_ctor makes l_mutex the per-CPU
	 * spc_lwplock) so fill_lwp()/lwp_eprio() work without a real LWP.
	 */
	{
		struct lwp *l = kmem_alloc(sizeof(*l), KM_SLEEP);

		memset(l, 0, sizeof(*l));
		l->l_proc = p2;
		l->l_lid = p2->p_pid;
		l->l_stat = LSSLEEP;
		l->l_flag = LW_SINTR;	/* ps shows 'S' (interruptible), not 'D' */
		l->l_cpu = curlwp->l_cpu;
		l->l_mutex = curlwp->l_mutex;
		/*
		 * A valid sync object is required: psignal() -> sigpost() calls
		 * lwp_changepri() for a fatal signal (e.g. SIGPIPE from a
		 * sendmsg on a closed unix socket, as tmux does), which
		 * dereferences l_syncobj->sobj_changepri.  Left NULL by the
		 * memset above, that indirect call traps ("null function") and
		 * panics the guest.  sched_syncobj (the default real LWPs get)
		 * routes to sched_changepri, which for an LSSLEEP lwp just sets
		 * l_priority -- no run/sleep queue touched.  See kern_lwp.c.
		 */
		l->l_syncobj = &sched_syncobj;
		/*
		 * Seed the inherited mask (POSIX: a forked child keeps the
		 * parent's signal mask) so the child's mask home starts as the
		 * forking parent's live value, not the empty memset above.  The
		 * parent's authoritative mask is its own home, or curlwp's slot
		 * when the parent is init.  curlwp->l_proc is the parent here.
		 */
		{
			sigset_t *pm = wasm_mask_home(p1);
			l->l_sigmask = pm != NULL ? *pm : curlwp->l_sigmask;
		}
		LIST_INSERT_HEAD(&p2->p_lwps, l, l_sibling);
	}
	mutex_enter(&proc_lock);
	/*
	 * Join the parent's process group, exactly as fork1() does
	 * (kern_fork.c: LIST_INSERT_AFTER(p1, p2, p_pglist)).  The memcpy
	 * above already copied p_pgrp, but p_pglist lives in the zeroed
	 * region, so without this the child is never a member of its pgrp:
	 * pg_members stays empty, proc_enterpgrp() rejects setpgid() back
	 * into it as a zombie pgrp (EPERM), and killpg()/pgrp signals find
	 * no targets.  Job control depends on this.
	 */
	p2->p_pgrp = p1->p_pgrp;
	LIST_INSERT_AFTER(p1, p2, p_pglist);
	LIST_INSERT_HEAD(&allproc, p2, p_list);
	/*
	 * Link into the parent's child list: fixjobc() walks p_children, and
	 * the exit-time teardown (below) reparents this list, so an unlinked
	 * child would leave its orphans pointing at freed proc memory.
	 */
	LIST_INSERT_HEAD(&p1->p_children, p2, p_sibling);
	/*
	 * Inherit the controlling-terminal flag, exactly as fork1() does
	 * (kern_fork.c: if (p1->p_session->s_ttyvp != NULL && p1->p_lflag &
	 * PL_CONTROLT) p2->p_lflag |= PL_CONTROLT).  p_session is p_pgrp->
	 * pg_session, so the p_pgrp assignment above already gave the child
	 * the parent's session; PL_CONTROLT is the other half of isctty().
	 * Without it isctty(child,tp) is false and the child's TIOCSPGRP
	 * returns ENOTTY, so a job-control shell cannot make its own group
	 * the tty foreground group: ^Z/^C never reach the child through the
	 * tty.  p_lflag was zeroed above, so this must set it explicitly.
	 */
	if (p1->p_session->s_ttyvp != NULL && (p1->p_lflag & PL_CONTROLT))
		p2->p_lflag |= PL_CONTROLT;
	atomic_inc_uint(&nprocs);
	mutex_exit(&proc_lock);
	return p2;
}

/*
 * wasm_child_spawn: read a wasm module by path and instantiate it as
 * a new process.  Returns the child's pid or a negative errno.
 */
int
wasm_child_spawn(const char *path, char *const *uargv)
{
	struct wasm_child *c;
	struct proc *p1 = curlwp->l_proc, *p2;
	struct nameidata nd;
	struct pathbuf *pb;
	struct vattr va;
	struct vnode *vp;
	uint8_t *buf;
	int32_t slot;
	size_t size;
	int i, error;

	c = NULL;
	for (i = 0; i < WASM_CHILD_MAX; i++)
		if (wasm_children[i].c_proc == NULL) {
			c = &wasm_children[i];
			break;
		}
	if (c == NULL)
		return -EAGAIN;

	/*
	 * Read the whole module into kernel memory (same bound as
	 * exec); the host copies it out of linear memory itself.
	 */
	pb = pathbuf_create(path);
	if (pb == NULL)
		return -ENOMEM;
	NDINIT(&nd, LOOKUP, FOLLOW | LOCKLEAF, pb);
	error = namei(&nd);
	pathbuf_destroy(pb);
	if (error != 0)
		return -error;
	vp = nd.ni_vp;

	error = VOP_GETATTR(vp, &va, kauth_cred_get());
	if (error != 0 || va.va_size == 0 ||
	    va.va_size > WASM_MODULE_MAXSIZE) {
		error = error != 0 ? error : EFTYPE;
		goto out;
	}
	size = (size_t)va.va_size;
	printf("wasm: spawn %s size=%zu\n", path, size);

	error = VOP_OPEN(vp, FREAD, kauth_cred_get());
	if (error != 0)
		goto out;
	printf("wasm: spawn opened\n");
	buf = kmem_alloc(size, KM_SLEEP);
	printf("wasm: spawn buf at %p\n", (void *)buf);
	printf("wasm: spawn free=%lu wire=%lu\n", (u_long)uvmexp.free,
	    (u_long)uvmexp.wired);
	{
		extern u_long bufmem_hiwater, bufmem_lowater, bufmem;
		printf("wasm: bufmem hi=%lu low=%lu used=%lu\n",
		    (u_long)bufmem_hiwater, (u_long)bufmem_lowater,
		    (u_long)bufmem);
	}
	{
		size_t done = 0;
		while (done < size) {
			size_t n = size - done > (1u << 20) ? (1u << 20)
			    : size - done;
			size_t resid = 0;
			error = vn_rdwr(UIO_READ, vp, buf + done, n,
			    (off_t)done, UIO_SYSSPACE, IO_NODELOCKED,
			    kauth_cred_get(), &resid, NULL);
			if (error != 0)
				break;
			if (resid != 0)
				printf("wasm: spawn SHORT read at %zu "
				    "n=%zu resid=%zu\n", done, n, resid);
			done += n - resid;
		}
	}
	VOP_CLOSE(vp, FREAD, kauth_cred_get());
	if (error != 0) {
		kmem_free(buf, size);
		goto out;
	}
	printf("wasm: spawn read done\n");

	/*
	 * Startup info: the caller's argv array lives in shared memory
	 * and the parent is frozen while the child runs, but copy the
	 * pointers (bounded) so the child never dereferences a stale
	 * user array; the strings themselves pass by reference.
	 */
	if (uargv != NULL) {
		int n;
		for (n = 0; n < WASM_SPAWN_ARGC_MAX && uargv[n] != NULL; n++)
			c->c_argv[n] = uargv[n];
		c->c_argv[n] = NULL;
		c->c_si.argc = n;
	} else {
		strlcpy(c->c_arg0, path, sizeof(c->c_arg0));
		c->c_argv[0] = c->c_arg0;
		c->c_argv[1] = NULL;
		c->c_si.argc = 1;
	}
	c->c_si.argv = (uint32_t)(uintptr_t)c->c_argv;
	c->c_si.envc = 0;
	c->c_si.envp = (uint32_t)(uintptr_t)wasm_envp;

	/*
	 * ELF32 EM_386: run under the in-kernel i486 interpreter;
	 * anything else goes to the host wasm module loader.
	 */
	if (size >= 20 && memcmp(buf, "\177ELF", 4) == 0 && buf[4] == 1 &&
	    (buf[18] | (buf[19] << 8)) == 3) {
		printf("wasm: spawn i486 load begin\n");
		c->c_i486 = wasm_i486_load(buf, size, c->c_argv, wasm_envp,
		    path);
		printf("wasm: spawn i486 load %s\n",
		    c->c_i486 != NULL ? "ok" : "FAILED");
		kmem_free(buf, size);
		if (c->c_i486 == NULL) {
			error = EFTYPE;
			goto out;
		}
		slot = -1;
	} else {
		slot = wasm_host_load_module((uint32_t)(uintptr_t)buf,
		    (uint32_t)size);
		kmem_free(buf, size);
		if (slot < 0) {
			error = EFTYPE;
			goto out;
		}
		c->c_i486 = NULL;
	}

	/*
	 * Child proc: the fork1 sequence without lwp, signals, or
	 * address space (B1 shares init's vmspace outright).
	 */
	p2 = wasm_proc_fork(p1, 0);
	if (p2 == NULL) {
		if (slot >= 0)
			wasm_host_unload_module(slot);
		else
			wasm_i486_free(c->c_i486);
		c->c_i486 = NULL;
		error = EAGAIN;
		goto out;
	}
	p2->p_path = kmem_strdupsize(path, NULL, KM_SLEEP);

	c->c_proc = p2;
	c->c_parent = p1->p_pid;
	c->c_slot = slot;
	c->c_kev_pending = -1;
	c->c_started = 0;
	c->c_running = 0;
	c->c_exited = 0;
	c->c_exitcode = 0;
	/*
	 * Reset all transient signal/stop state: a reused slot must not
	 * inherit a stale SIGTERM request, death signal, stop signal, or
	 * "stop already reported" flag from the previous occupant, or the
	 * new child would die, stop, or skip its WUNTRACED report at once.
	 */
	c->c_sigterm = 0;
	c->c_sigtstp = 0;
	c->c_termsig = 0;
	c->c_stopsig = 0;
	c->c_stop_reported = 0;
	c->c_block = 0;
	c->c_block_reason = WASM_CBLOCK_NONE;
	c->c_wait_wuntrace = 0;
	c->c_rv = 0;

	vput(vp);
	printf("wasm: spawned %s as pid %d (slot %d)\n", path,
	    (int)p2->p_pid, slot);
	return (int)p2->p_pid;

out:
	vput(vp);
	return -error;
}

/*
 * wasm_read_file: read a regular file by path into kernel memory.
 * Used by the i486 execve bridge.  Returns 0 with bufp and sizep set.
 */
int
wasm_read_file(const char *path, void **bufp, size_t *sizep)
{
	struct nameidata nd;
	struct pathbuf *pb;
	struct vattr va;
	struct vnode *vp;
	uint8_t *buf;
	size_t size;
	int error;

	pb = pathbuf_create(path);
	if (pb == NULL)
		return ENOMEM;
	NDINIT(&nd, LOOKUP, FOLLOW | LOCKLEAF, pb);
	error = namei(&nd);
	pathbuf_destroy(pb);
	if (error != 0)
		return error;
	vp = nd.ni_vp;

	error = VOP_GETATTR(vp, &va, kauth_cred_get());
	if (error != 0 || va.va_size == 0 ||
	    va.va_size > WASM_MODULE_MAXSIZE) {
		if (error == 0)
			error = EFTYPE;
		goto out;
	}
	size = (size_t)va.va_size;

	error = VOP_OPEN(vp, FREAD, kauth_cred_get());
	if (error != 0)
		goto out;
	buf = kmem_alloc(size, KM_SLEEP);
	{
		size_t done = 0;
		while (done < size) {
			size_t n = size - done > (1u << 20) ? (1u << 20)
			    : size - done;
			size_t resid = 0;
			error = vn_rdwr(UIO_READ, vp, buf + done, n,
			    (off_t)done, UIO_SYSSPACE, IO_NODELOCKED,
			    kauth_cred_get(), &resid, NULL);
			if (error != 0)
				break;
			if (resid != 0) {
				printf("wasm: rfile SHORT at %zu resid=%zu\n",
				    done, resid);
				break;
			}
			done += n;
		}
	}
	VOP_CLOSE(vp, FREAD, kauth_cred_get());
	if (error != 0) {
		kmem_free(buf, size);
		goto out;
	}
	*bufp = buf;
	*sizep = size;
out:
	vput(vp);
	return error;
}

/*
 * wasm_i486_fork: i486 guest fork(2).  Snapshots the calling task
 * into a new child (region copy, EAX=0/EDX=1 per fork.S), gives it a
 * copy of the parent's fd table, and queues it as pending: the host
 * scheduler runs it when the epoch next suspends (typically the
 * parent's wait4).  Returns the child pid to the parent.
 */
int
wasm_i486_fork(struct i486_vm *vm)
{
	struct wasm_child *c;
	struct proc *p1 = curlwp->l_proc, *p2;
	void *t2;
	int i;

	c = NULL;
	for (i = 0; i < WASM_CHILD_MAX; i++)
		if (wasm_children[i].c_proc == NULL) {
			c = &wasm_children[i];
			break;
		}
	if (c == NULL)
		return -EAGAIN;

	t2 = wasm_i486_task_alloc();
	if (t2 == NULL)
		return -ENOMEM;
	p2 = wasm_proc_fork(p1, 1);
	if (p2 == NULL) {
		wasm_i486_free(t2);
		return -EAGAIN;
	}
	if (p1->p_path != NULL)
		p2->p_path = kmem_strdupsize(p1->p_path, NULL, KM_SLEEP);

	wasm_i486_snapshot(vm, (struct i486_vm *)t2);
	c->c_proc = p2;
	c->c_parent = p1->p_pid;
	c->c_slot = -1;
	c->c_kev_pending = -1;
	c->c_i486 = t2;
	c->c_forked = 1;
	c->c_started = 0;
	c->c_running = 0;
	c->c_exited = 0;
	c->c_exitcode = 0;
	/*
	 * Reset all transient signal/stop state: a reused slot must not
	 * inherit a stale SIGTERM request, death signal, stop signal, or
	 * "stop already reported" flag from the previous occupant, or the
	 * new child would die, stop, or skip its WUNTRACED report at once.
	 */
	c->c_sigterm = 0;
	c->c_sigtstp = 0;
	c->c_termsig = 0;
	c->c_stopsig = 0;
	c->c_stop_reported = 0;
	c->c_block = 0;
	c->c_block_reason = WASM_CBLOCK_NONE;
	c->c_wait_wuntrace = 0;
	c->c_rv = 0;
	return (int)p2->p_pid;
}

/*
 * wasm_child_reap: undo wasm_child_spawn's allocations once the fd
 * table has already been freed at the end of the child's last slice
 * (fd_free runs in child context, like exit1).  Called from init's
 * wait6 with the child exited.
 */
static void
wasm_child_reap(struct wasm_child *c)
{
	struct proc *p = c->c_proc;

	if (c->c_i486 != NULL)
		wasm_i486_free(c->c_i486);
	else
		wasm_host_unload_module(c->c_slot);
	cwdfree(p->p_cwdi);
	lim_free(p->p_limit);
	pstatsfree(p->p_stats);
	sigactsfree(p->p_sigacts);
	kauth_cred_free(p->p_cred);
	kmem_strfree(p->p_path);
	uvmspace_free(p->p_vmspace);
	mutex_enter(&proc_lock);
	/*
	 * Defensive linkage unlink: the exit path above normally does this
	 * (p_pgrp NULL, p_sibling on init's child list), but a child reaped
	 * without running that block must not stay linked -- the memory is
	 * about to be freed and reused.
	 */
	if (p->p_pgrp != NULL) {
		proc_leavepgrp(p);		/* releases proc_lock */
		mutex_enter(&proc_lock);
	}
	LIST_REMOVE(p, p_sibling);
	LIST_REMOVE(p, p_list);
	atomic_dec_uint(&nprocs);
	mutex_exit(&proc_lock);
	mutex_destroy(&p->p_stmutex);
	mutex_destroy(&p->p_auxlock);
	rw_destroy(&p->p_reflock);
	cv_destroy(&p->p_waitcv);
	cv_destroy(&p->p_lwpcv);
	mutex_obj_free(p->p_lock);
	/* Free the synthetic idle LWP created in wasm_proc_fork(). */
	{
		struct lwp *l;

		while ((l = LIST_FIRST(&p->p_lwps)) != NULL) {
			LIST_REMOVE(l, l_sibling);
			kmem_free(l, sizeof(*l));
		}
	}
	proc_free_pid(p->p_pid);
	proc_free_mem(p);
	memset(c, 0, sizeof(*c));
}

/*
 * wasm_fd_teardown_nonblock: force FNONBLOCK on the exiting child's vnode
 * files before fd_free().  Closing a pty slave otherwise runs ttylclose()
 * -> ttywflush(), which blocks draining the output queue to the master --
 * but the master's holder (e.g. the tmux server) cannot be scheduled while
 * this child slice runs synchronously, so the drain never completes and the
 * child's exit wedges (no prompt after `exit` in tmux).  With FNONBLOCK set,
 * ttylclose flushes the queues instead of waiting for the peer.
 *
 * Pipes and sockets must NOT be stamped: their file objects are routinely
 * shared with live processes (fork hands the same file_t to children), and
 * the stamp outlives this child in every co-holder's descriptor.  An
 * interposing shell child that exits mid-pipeline (e.g. the mkdir inside
 * MAKEDEV's pax_after subshell) would otherwise leave the pipeline's shared
 * pipe born O_NONBLOCK for its final consumer: pax(1)'s specfile reader
 * treats one EWOULDBLOCK on stdin as EOF, aborts the walk silently, and the
 * generator drowns in EPIPE (`echo: mkdev: write error' storm at boot).
 * Neither pipe_close() nor soo_close() can block draining a peer queue, so
 * the wedge this function exists for cannot occur on those types anyway.
 */
static void
wasm_fd_teardown_nonblock(void)
{
	filedesc_t *fdp = curlwp->l_fd;
	fdtab_t *dt;
	fdfile_t *ff;
	file_t *fp;
	int fd;

	if (fdp == NULL)
		return;
	dt = fdp->fd_dt;
	for (fd = 0; fd < dt->dt_nfiles; fd++) {
		ff = dt->dt_ff[fd];
		if (ff == NULL)
			continue;
		fp = ff->ff_file;
		if (fp != NULL && fp->f_type == DTYPE_VNODE)
			fp->f_flag |= FNONBLOCK;
	}
}

static void
wasm_child_trampoline(void *arg)
{
	struct wasm_child *c = arg;

	if (c->c_i486 != NULL) {
		register_t rv;
		struct sys_open_args oa;
		int i;

		SCARG(&oa, path) = (long)(uintptr_t)"/dev/console";
		SCARG(&oa, flags) = O_RDWR;
		SCARG(&oa, mode) = 0;

		/* init-style console seeding: real i386 binaries
		 * expect fd 0/1/2 open; child fd table starts empty
		 * (forked children inherit the parent's table) */
		if (!c->c_forked && !c->c_seeded) {
			for (i = 0; i < 3; i++)
				(void)sys_open(curlwp, &oa, &rv);
			c->c_seeded = 1;
		}
		c->c_rv = wasm_i486_exec(c->c_i486);
		if (c->c_rv == WASM_YIELD) {
			/* Preempted (slice budget): end the slice like a
			 * block so the host runs another child; re-entry
			 * resumes the interpreter at the current EIP. */
			c->c_rv = 0;
			c->c_block = 1;
			c->c_block_reason = WASM_CBLOCK_YIELD;
		}
		return;
	}
	c->c_rv = wasm_user_start(c->c_slot,
	    (uint32_t)(uintptr_t)&c->c_si);
}

/*
 * wasm_run_child: run one child slice (exported; the host calls it,
 * promising-wrapped, only while the epoch is suspended).  Swaps
 * curlwp's proc/fd for the duration, runs the module under a
 * protected region, then frees the fd table in child context.  A
 * wasm_engine_throw (SYS_exit) unwinds back to the guarded frame.
 */
int	wasm_run_child(int32_t);
void	wasm_dump_children(void);
int
wasm_run_child(int32_t idx)
{
	struct wasm_child *c;
	struct proc *oldp;
	filedesc_t *oldfd;
	int g, oldchild, oldsp, oldreader, saved_depth;

	if (idx < 0 || idx >= WASM_CHILD_MAX)
		return EINVAL;
	c = &wasm_children[idx];
	if (c->c_proc == NULL || c->c_exited || c->c_running)
		return EINVAL;

	oldp = curlwp->l_proc;
	oldfd = curlwp->l_fd;
	/* nested slices (a forked child of a running child) must
	 * restore the outer slice's context, not clear it */
	oldchild = wasm_current_child;
	oldsp = wasm_slice_sp;
	oldreader = wasm_console_reader;
	c->c_started = 1;
	c->c_running = 1;
	c->c_block = 0;		/* cleared unless a svc returns WASM_BLOCK */
	c->c_block_reason = WASM_CBLOCK_NONE;
	wasm_current_child = idx;
	wasm_console_reader = 0;	/* a fresh slice is not yet reading */
	curlwp->l_proc = c->c_proc;
	curlwp->l_fd = c->c_proc->p_fd;

	wasm_sp_save(&wasm_slice_sp);
	/*
	 * Run the child slice -- and its exit teardown -- at engine-depth 0.
	 * The init epoch may be JSPI-suspended with a stale nonzero depth;
	 * at nonzero depth the child's cpu_switchto takes the unwind path
	 * (wasm_engine_throw), and once the guarded frame below has popped
	 * that throw escapes to JS as an uncaught WebAssembly.Exception.
	 * This bit on exit: the guarded frame catches the guest's exit
	 * unwind (g=1), depth was then restored, and fd_free() -- closing
	 * the pty, which signals the pane's shell -- scheduled the idle LWP
	 * and threw with no guard left.  Keep depth 0 through the teardown
	 * so cpu_switchto simply returns; restore only at the exits.
	 */
	saved_depth = wasm_engine_depth_suspend();
	g = wasm_engine_guarded(wasm_child_trampoline, c);
	if (g != 0)
		wasm_sp_restore(&wasm_slice_sp);
	wasm_slice_sp = oldsp;

	if (c->c_block) {
		/*
		 * Blocked on an inter-process event (concurrency mode): end
		 * the slice but keep the proc, fd table, and guest state
		 * intact so the host can resume this child -- retrying the
		 * syscall -- after running others.  No fd teardown, no SZOMB,
		 * no exit report.  The guest EIP was rewound over int $0x80
		 * by the dispatcher, so re-entry re-dispatches the syscall.
		 */
		curlwp->l_fd = oldfd;
		curlwp->l_proc = oldp;
		wasm_current_child = oldchild;
		wasm_console_reader = oldreader;
		c->c_running = 0;
		wasm_engine_depth_resume(saved_depth);
		return 0;
	}

	/* exit1-style fd teardown, still in child context, still at depth 0 */
	wasm_fd_teardown_nonblock();
	fd_free();
	c->c_proc->p_fd = NULL;
	curlwp->l_fd = oldfd;
	curlwp->l_proc = oldp;
	wasm_current_child = oldchild;
	wasm_console_reader = oldreader;
	c->c_running = 0;
	c->c_exited = 1;
	/*
	 * exit1-style process linkage teardown: adjust job control counts,
	 * hand orphaned children to init, reparent self (keeps p_pptr valid
	 * until reap), and unlink from the process group.  Without this a
	 * freed proc stays linked in pg_members and in its parent's
	 * p_children list; slab reuse then poisons both lists and the next
	 * fixjobc()/orphanpg() walk freed garbage -- orphanpg's LIST_FOREACH
	 * self-looped on a reused pglist link and parked the epoch slice
	 * (first hit: bash's setpgid orphan-scan of pgrp 120 at 109 s),
	 * starving the whole guest.  proc_leavepgrp() clears p_pgrp, so
	 * wasm_child_reap() below skips the unlink if we already did it.
	 */
	{
		struct proc *p = c->c_proc;
		struct proc *child;

		mutex_enter(&proc_lock);
		if (p->p_pgrp != NULL)
			fixjobc(p, p->p_pgrp, 0);
		while ((child = LIST_FIRST(&p->p_children)) != NULL)
			proc_reparent(child, initproc);
		if (p->p_pgrp != NULL) {
			proc_leavepgrp(p);	/* releases proc_lock */
			mutex_enter(&proc_lock);
		}
		proc_reparent(p, initproc);	/* no-op if parent is init */
		mutex_exit(&proc_lock);
	}
	/*
	 * The exit above (fd_free) closed this child's pipe and socket
	 * fds: bump the activity counter so a POLL-blocked reader
	 * re-probes and sees EOF.  The SYS_exit case unwinds via
	 * wasm_engine_throw() before the tail switch can bump it, so a
	 * writer exiting with no other activity left pipe readers
	 * asleep until the next console input or network frame.
	 */
	wasm_activity++;
	if (g == 0)
		c->c_exitcode = c->c_rv;
	c->c_proc->p_stat = SZOMB;
	/* CLD_EXITED: notify the tracked parent so its reaper runs even if it
	 * is blocked in a tty read with no keystroke (slice 3, wake-proof). */
	wasm_child_post_chld(c->c_parent);
	wasm_engine_depth_resume(saved_depth);
	return 0;
}

/*
 * wasm_take_pending: index of a spawned child that has never run,
 * or -1.  The host calls this when an epoch suspends to decide
 * whether to run a child instead of waiting for console input.
 */
int	wasm_take_pending(void);
int
wasm_take_pending(void)
{
	int i;

	for (i = 0; i < WASM_CHILD_MAX; i++)
		if (wasm_children[i].c_proc != NULL && !wasm_children[i].c_started)
			return i;
	return -1;
}

/*
 * Host round-robin scheduler interface (concurrency mode).  The host loops
 * idx over [0, wasm_child_max()) and runs each runnable child slice until
 * none is runnable; a child is runnable when it exists, has not exited, and
 * is not currently mid-slice (so it is either never started or blocked on an
 * inter-process event awaiting a retry).  wasm_child_exited tells the host a
 * child finished so it can resume init's wait to reap it; wasm_child_steps
 * returns the guest instruction count so the host can tell a productive
 * slice from an idle re-poll (adaptive backoff, no busy spin).
 */
int	wasm_child_max(void);
int
wasm_child_max(void)
{

	return WASM_CHILD_MAX;
}

/* true while a child (not init) slice is executing: used to bound only
 * child slices with the preemption budget, never init (the boot loop). */
int	wasm_in_child_slice(void);
int
wasm_in_child_slice(void)
{

	return wasm_current_child >= 0;
}

/* True if some child of pid has exited (so a wait6 blocked on CHILD can
 * make progress).  Mirrors the reap scan in wasm_child_wait. */
static int
wasm_child_has_exited(pid_t pid)
{
	int i;

	for (i = 0; i < WASM_CHILD_MAX; i++) {
		struct wasm_child *c = &wasm_children[i];
		if (c->c_proc != NULL && c->c_exited && c->c_parent == pid)
			return 1;
	}
	return 0;
}

/*
 * wasm_child_stop_pending: a live child of ``pid`` that has stopped and whose
 * WUNTRACED stop status has not yet been reported.  A shell blocked in a
 * job-control wait must wake for this -- not only for an exit -- or a ^Z'd
 * foreground job would leave the shell parked in CBLOCK_CHILD and the prompt
 * would never return.  Level-triggered, so the CBLOCK_CHILD gate only reads it
 * when the waiter actually requested WUNTRACED (c_wait_wuntrace): a waiter that
 * does not would otherwise be woken every cycle on a stop it ignores (spin).
 */
static int
wasm_child_stop_pending(pid_t pid)
{
	int i;

	for (i = 0; i < WASM_CHILD_MAX; i++) {
		struct wasm_child *c = &wasm_children[i];
		if (c->c_proc != NULL && !c->c_exited && c->c_parent == pid &&
		    c->c_block && c->c_block_reason == WASM_CBLOCK_STOP &&
		    !c->c_stop_reported)
			return 1;
	}
	return 0;
}

/*
 * The native tty/kill signals the epoch model routes through the p_sigpend ->
 * boundary-drain path: the tty ISIG set (SIGINT/SIGQUIT/SIGTSTP) plus the
 * kill-reachable job-control set (SIGSTOP/SIGCONT) and the common terminate
 * ones (SIGTERM/SIGHUP).  This is the ONE list -- the runnable gate
 * (wasm_native_child_intr), the boundary drain (wasm_child_native_intr), and
 * the kill post all iterate it.  Keep them in lockstep: a signal handled in
 * the drain but missing from the gate never reaches the drain, because a
 * TIME/POLL/KEVENT-blocked child is not rescheduled to hit its syscall
 * boundary -- that exact drift made ^C flaky, and ^Z would repeat it.
 *
 * SIGCONT and SIGSTOP can be neither caught, blocked, nor ignored, so they are
 * always actionable regardless of l_sigmask or disposition.
 *
 * SIGCHLD is not tty- or kill-generated: the kernel posts it on a parent when
 * one of its children stops, continues, or exits (see wasm_child_post_chld),
 * so that the shell's asynchronous reaper -- the only thing that learns a job
 * changed state and thus clears pipeline_pgrp / prints [1]+Stopped / reaps --
 * runs even while the shell is blocked reading the tty with no keystroke.  It
 * rides the same p_sigpend -> gate -> drain route as the tty signals, which is
 * why it belongs in this one list.  A parent that has it SIG_DFL or SIG_IGN is
 * skipped by the gate (nothing to run) and consumed as IGNORE by the drain.
 *
 * ASYMMETRY -- do not "simplify" this in slice 3: the GATE reads ONLY
 * c->c_proc->p_sigpend, never the host LWP's l_sigpend.  There is ONE shared
 * host LWP that runs every guest slice (its l_proc is repointed per slice), so
 * its l_sigpend is global; consulting it here would wake the WRONG child.  The
 * DRAIN runs in the child's own context (curlwp IS that child), so it checks
 * l_sigpend first then p_sigpend, mirroring issignal's l-first-then-p.  tty
 * ISIG is process-directed (pgrp2signal -> p_sigpend), so p is the live source
 * today; the drain's l-first stage is free insurance for future lwp-directed
 * paths (pthread_kill, rt signals).
 */
static const int wasm_native_sigs[] = {
	SIGINT, SIGQUIT, SIGTSTP, SIGSTOP, SIGCONT, SIGTERM, SIGHUP, SIGCHLD
};

/*
 * What the guest's disposition should do with a native signal.  disp is the
 * guest's raw vm->sig_handler[sig] (0 DFL, 1 IGN, >1 handler); "stopped" tells
 * us the child is in a job stop, where POSIX holds a caught/ignored signal (and
 * a redundant stop) until it resumes, while a default-terminating signal still
 * kills it (producing the SECOND wait status a shell waits for).  Masking is
 * the caller's job (SIGCONT/SIGSTOP are unblockable so they are never masked).
 */
static int
wasm_native_decide(int sig, uint32_t disp, int stopped)
{
	if (sig == SIGCONT)
		return WASM_SIGINT_RESUME;	/* always resumes, even under IGN */
	if (sig == SIGSTOP)
		return WASM_SIGINT_STOP;	/* uncatchable: always stops */
	if (stopped) {
		/* Only a default kill terminates a stopped child now; anything
		 * else (caught, ignored, or another stop) stays pending until
		 * SIGCONT resumes it. */
		if (disp == 0 && (sig == SIGINT || sig == SIGQUIT ||
		    sig == SIGTERM || sig == SIGHUP))
			return WASM_SIGINT_KILL;
		return WASM_SIGINT_NONE;
	}
	switch (sig) {
	case SIGTSTP:
		if (disp == 1)
			return WASM_SIGINT_IGNORE;	/* ^Z disabled */
		if (disp > 1)
			return WASM_SIGINT_HANDLER;
		return WASM_SIGINT_STOP;		/* SIG_DFL: stop */
	case SIGINT: case SIGQUIT: case SIGTERM: case SIGHUP:
		if (disp == 1)
			return WASM_SIGINT_IGNORE;
		if (disp > 1)
			return WASM_SIGINT_HANDLER;
		return WASM_SIGINT_KILL;
	case SIGCHLD:
		/* Default action for SIGCHLD is to ignore it.  Only a real
		 * reaper handler runs; SIG_DFL and SIG_IGN both drop it.  A
		 * stopped parent is never seen here (the stopped branch above
		 * holds it until SIGCONT), matching POSIX: the notification
		 * stays pending and lands once the job resumes. */
		if (disp > 1)
			return WASM_SIGINT_HANDLER;
		return WASM_SIGINT_IGNORE;
	}
	return WASM_SIGINT_NONE;
}

/*
 * Runnable-gate predicate: does this (blocked or stopped) child have a native
 * signal pending that it would act on now, so the pump must reschedule it to
 * reach its syscall boundary (where the drain consumes and applies it)?  Reads
 * only p_sigpend (see the asymmetry note above) and never consumes.  A signal
 * that is masked, or is held-until-resume by a job stop, returns 0 so the pump
 * does not spin on it.
 */
static int
wasm_native_child_intr(struct wasm_child *c)
{
	struct proc *p = c->c_proc;
	int stopped = (c->c_block && c->c_block_reason == WASM_CBLOCK_STOP);
	size_t i;

	if (p == NULL)
		return 0;
	/* Console Ctrl-Z is a flag, not a pending sig: wake the child so its
	 * next boundary drain posts it; the drain consults disposition and
	 * the mask normally, so a job that shields TSTP defers, not spins. */
	if (c->c_sigtstp)
		return 1;
	mutex_enter(p->p_lock);
	for (i = 0; i < __arraycount(wasm_native_sigs); i++) {
		int sig = wasm_native_sigs[i];
		uint32_t disp;

		if (!sigismember(&p->p_sigpend.sp_set, sig))
			continue;
		if (sig != SIGCONT && sig != SIGSTOP) {
			sigset_t *sm = wasm_mask_home(c->c_proc);
			if (sigismember(sm != NULL ? sm : &curlwp->l_sigmask, sig))
				continue;	/* masked: deferred, don't wake */
		}
		disp = (c->c_i486 != NULL) ?
		    (uint32_t)((struct i486_vm *)c->c_i486)->sig_handler[sig] : 0;
		if (sig == SIGCHLD && disp <= 1)
			continue;	/* reaper-less parent: no wake to drop it */
		if (wasm_native_decide(sig, disp, stopped) != WASM_SIGINT_NONE) {
			mutex_exit(p->p_lock);
			return 1;
		}
	}
	mutex_exit(p->p_lock);
	return 0;
}

int	wasm_child_runnable(int32_t);
int
wasm_child_runnable(int32_t idx)
{
	struct wasm_child *c;

	if (idx < 0 || idx >= WASM_CHILD_MAX)
		return 0;
	c = &wasm_children[idx];
	if (c->c_proc == NULL || c->c_exited || c->c_running)
		return 0;
	/*
	 * A blocked child is only runnable once its block condition may be
	 * satisfied.  Without this the host pump re-ran every blocked child
	 * each cycle, so a shell waiting on a child (ksh inside ksh) or
	 * idling at a prompt spun the pump at full CPU.  Only applies in
	 * concurrency mode; the single-threaded base demo never blocks here.
	 */
	if (c->c_block && wasm_concurrency) {
		if (c->c_sigterm || c->c_sigtstp || wasm_native_child_intr(c))
			return 1;	/* Ctrl-C/Ctrl-Z pending (console flag or
					 * native tty/kill signal): run it so it acts */
		switch (c->c_block_reason) {
		case WASM_CBLOCK_CONSOLE:
			return wasm_console_has_input();
		case WASM_CBLOCK_STOP:
			/* Stopped: wasm_native_child_intr() above already checked
			 * for a SIGCONT to resume or a default-terminating signal
			 * to kill; none is pending, so it stays stopped. */
			return 0;
		case WASM_CBLOCK_CHILD:
			if (wasm_child_has_exited(c->c_proc->p_pid))
				return 1;
			/* A job-control waiter (fg job in sigsuspend, or wait6 with
			 * WUNTRACED) also wakes when a child stops, so ^Z returns the
			 * prompt; the wait service then reports W_STOPCODE once. */
			if (c->c_wait_wuntrace &&
			    wasm_child_stop_pending(c->c_proc->p_pid))
				return 1;
			return 0;
		case WASM_CBLOCK_TIME: {
			struct timespec ts;
			/* The guest clock advances only at syscall entry;
			 * every slice may be blocked here (that is the
			 * point), so tick it before the deadline check --
			 * otherwise the clock freezes while all children
			 * wait and the sleep deadline is never reached. */
			wasm_clock_tick();
			nanouptime(&ts);
			if ((uint64_t)ts.tv_sec * 1000000u +
			    ts.tv_nsec / 1000u >= c->c_block_wake)
				return 1;
			return 0;
		}
		case WASM_CBLOCK_POLL:
			/* A poll()/pty-read waiter: wake on console input or
			 * when any child has produced activity (a peer wrote to
			 * the fd it waits on).  Not on child_exited -- an
			 * unreaped child would keep it runnable and spin.  Also
			 * wake when the host has queued an inbound network frame:
			 * the relay writes the rx ring from a node callback (no
			 * syscall, no activity bump), so a socket reader would
			 * sleep forever and the frame would never be drained. */
			if (wasm_console_has_input() ||
			    wasm_activity != c->c_block_activity ||
			    wio_rx_pending())
				return 1;
			return 0;
		case WASM_CBLOCK_KEVENT:
			/* kevent(): the poll wake conditions, plus the caller's
			 * timeout -- libuv (nvim) always passes one, and the
			 * EVFILT_TIMER expiry must wake it even with no other
			 * activity.  Tick the host clock like CBLOCK_TIME: while
			 * every child blocks, nothing else advances it. */
			{
				struct timespec ts;
				if (wasm_console_has_input() ||
				    wasm_activity != c->c_block_activity ||
				    wio_rx_pending())
					return 1;
				wasm_clock_tick();
				nanouptime(&ts);
				if ((uint64_t)ts.tv_sec * 1000000u +
				    ts.tv_nsec / 1000u >= c->c_block_wake)
					return 1;
				return 0;
			}
		default:
			return 1;	/* YIELD/SOCKET/NONE: run it */
		}
	}
	return 1;
}

int	wasm_child_exited(int32_t);
int
wasm_child_exited(int32_t idx)
{
	struct wasm_child *c;

	if (idx < 0 || idx >= WASM_CHILD_MAX)
		return 0;
	c = &wasm_children[idx];
	return c->c_proc != NULL && c->c_exited;
}

int64_t	wasm_child_steps(int32_t);
int64_t
wasm_child_steps(int32_t idx)
{
	struct wasm_child *c;

	if (idx < 0 || idx >= WASM_CHILD_MAX)
		return 0;
	c = &wasm_children[idx];
	if (c->c_i486 == NULL)
		return 0;		/* native wasm child: no step count */
	return (int64_t)((struct i486_vm *)c->c_i486)->steps;
}

/* debug: dump the child table (dbg aid for the concurrency scheduler) */
extern pid_t wasm_tty_fg_pgid;	/* defined below (i486 TIOCSPGRP capture) */
void	wasm_dump_children(void);
void
wasm_dump_children(void)
{
	struct wasm_child *c;
	int i, nreg = 0, nexit = 0;

	printf("=== child table ===\n");
	for (i = 0; i < WASM_CHILD_MAX; i++) {
		c = &wasm_children[i];
		if (c->c_proc == NULL)
			continue;
		if (c->c_i486 != NULL)
			nreg++;
		if (c->c_exited)
			nexit++;
		printf("  idx %d pid %d ppid %d pgid %d started %d running %d "
		    "block %d reason %d sigterm %d exited %d forked %d\n", i,
		    (int)c->c_proc->p_pid, (int)c->c_parent,
		    (int)c->c_proc->p_pgid,
		    c->c_started, c->c_running, c->c_block, c->c_block_reason,
		    c->c_sigterm, c->c_exited, c->c_forked);
	}
	printf("  current_child %d regions=%d exited_unreaped=%d "
	    "reader %d fgpgid %d has_input %d activity %lld\n",
	    wasm_current_child, nreg, nexit, wasm_console_reader,
	    (int)wasm_tty_fg_pgid, wasm_console_has_input(),
	    (long long)wasm_activity);
}

/*
 * wasm_child_run_pending: run every never-started child of the current
 * proc as a nested slice.  Serves the guest sigsuspend(2): the epoch
 * model has no signal delivery, so a shell that blocks SIGCHLD, forks,
 * then sigsuspends to await the child would spin forever on a syscall
 * that can never be interrupted.  Executing the pending children here
 * (the same nested run wait4 uses) lets the shell's following waitpid
 * reap them; sigsuspend then returns EINTR as if SIGCHLD had landed.
 */
void	wasm_child_run_pending(void);
void
wasm_child_run_pending(void)
{
	struct wasm_child *c;
	int i;

	for (i = 0; i < WASM_CHILD_MAX; i++) {
		c = &wasm_children[i];
		if (c->c_proc == NULL || c->c_started)
			continue;
		if (c->c_parent != curlwp->l_proc->p_pid)
			continue;
		wasm_run_child(i);
	}
}

/*
 * wasm_child_exited_count: number of this proc's children that have
 * exited but not yet been reaped.  The sigsuspend service uses it to
 * decide whether a SIGCHLD is owed to the caller.
 */
int	wasm_child_exited_count(void);
int
wasm_child_exited_count(void)
{
	struct wasm_child *c;
	int i, n = 0;

	for (i = 0; i < WASM_CHILD_MAX; i++) {
		c = &wasm_children[i];
		if (c->c_proc == NULL || !c->c_exited)
			continue;
		if (c->c_parent != curlwp->l_proc->p_pid)
			continue;
		n++;
	}
	return n;
}

/*
 * wasm_current_i486: the running child's i486 task (= its vm, the task's
 * first member), or NULL for init and native wasm32 children.  Lets the
 * i486 side act on behalf of whoever is executing a blocking svc.
 */
void *
wasm_current_i486(void)
{
	if (wasm_current_child < 0)
		return NULL;
	return wasm_children[wasm_current_child].c_i486;
}

/*
 * wasm_child_live_count: number of this proc's children still running
 * (not yet exited).  The sigsuspend service uses it to decide whether to
 * block (a live child may still exit and raise SIGCHLD) rather than spin
 * returning EINTR forever.
 */
int	wasm_child_live_count(void);
int
wasm_child_live_count(void)
{
	struct wasm_child *c;
	int i, n = 0;

	for (i = 0; i < WASM_CHILD_MAX; i++) {
		c = &wasm_children[i];
		if (c->c_proc == NULL || c->c_exited)
			continue;
		if (c->c_parent != curlwp->l_proc->p_pid)
			continue;
		n++;
	}
	return n;
}

/*
 * wasm_sleep_block: the guest nanosleep/clock_nanosleep service.
 * The wasm kernel has no timer interrupt, and the host sleep import
 * (wasm_host_sleep, a JSPI Suspending) suspends the whole in-flight
 * runChild promise: the host pump awaits it, serializing every other
 * slice behind it, so any sleeping child froze the console for the
 * sleep's duration (reproduced by a plain background `sleep N').
 * Block the child's slot with a wake deadline instead: the pump's
 * idle cycle re-checks wasm_child_runnable within 16ms and the
 * deadline wakes only this child.  Returns 1 when the child is
 * (re-)armed and blocked, 0 when the deadline has passed (or the
 * legacy single-threaded demo mode, which keeps the host sleep).
 */
void	wasm_host_sleep(uint32_t)
    __attribute__((import_module("host"), import_name("sleep")));
int	wasm_sleep_block(uint64_t);
int
wasm_sleep_block(uint64_t usec)
{
	struct wasm_child *c;
	struct timespec ts;
	uint64_t now;

	nanouptime(&ts);
	now = (uint64_t)ts.tv_sec * 1000000u + ts.tv_nsec / 1000u;
	if (!wasm_concurrency || wasm_current_child < 0) {
		wasm_host_sleep((uint32_t)(usec > 0xffffffffu ?
		    0xffffffffu : usec));
		return 0;
	}
	c = &wasm_children[wasm_current_child];
	if (c->c_block_wake == 0)
		c->c_block_wake = now + usec;
	if (now < c->c_block_wake) {
		c->c_block = 1;
		c->c_block_reason = WASM_CBLOCK_TIME;
		return 1;
	}
	c->c_block_wake = 0;
	return 0;
}

/*
 * wasm_sigsuspend_block: a child shell awaiting a foreground command via
 * sigsuspend().  With no real async signals, returning EINTR immediately
 * makes the shell busy-loop on sigsuspend forever (100% CPU: ksh/tmux
 * waiting on a child).  In concurrency mode, if this child still has a
 * live child, end the slice blocked on that child exiting (the host pump
 * re-runs it -- retrying sigsuspend -- only once a child has exited, at
 * which point the SIGCHLD handler is owed).  Returns 1 if it blocked.
 */
int	wasm_sigsuspend_block(void);
int
wasm_sigsuspend_block(void)
{
	if (!wasm_concurrency || wasm_current_child < 0)
		return 0;
	if (wasm_child_live_count() == 0)
		return 0;
	wasm_children[wasm_current_child].c_block = 1;
	wasm_children[wasm_current_child].c_block_reason = WASM_CBLOCK_CHILD;
	/* c_wait_wuntrace stays 0 here on purpose: a sigsuspend'ing shell has no
	 * async SIGCHLD handler wired yet (slice 3), so waking it on a child stop
	 * would re-enter sigsuspend without clearing the pending stop and spin.
	 * The foreground ^Z prompt-return is served by the wait6(WUNTRACED) path. */
	return 1;
}

/*
 * fg_intr: Ctrl-C arrived on the console.  The line discipline has
 * already echoed ^C and dropped the half-typed line.  If a foreground
 * command (not the prompt reader) is the running slice, ask it to
 * terminate at its next syscall boundary -- the epoch model cannot
 * preempt a slice mid-instruction, and a guest SIGINT handler cannot
 * run (no signal delivery yet), so this is the default-action path:
 * the command dies as if killed by SIGINT and the shell resumes.
 */
/*
 * Foreground process group of the console, captured from the guest's
 * TIOCSPGRP in the i486 ioctl shim (the null console's tty layer tracks
 * no fg pgrp).  0 until a shell first binds a job to the tty.
 */
pid_t	wasm_tty_fg_pgid;

static struct wasm_child *
wasm_child_by_pid(pid_t pid)
{
	struct wasm_child *c;
	int i;

	for (i = 0; i < WASM_CHILD_MAX; i++) {
		c = &wasm_children[i];
		if (c->c_proc != NULL && c->c_proc->p_pid == pid)
			return c;
	}
	return NULL;
}

/*
 * True if pid reaches ancestor by climbing the tracked spawn chain
 * (c_parent links).  Used to tell a login shell's foreground jobs from the
 * shell itself and its ancestors, which must never receive ^C.
 */
static int
wasm_child_descends(pid_t pid, pid_t ancestor)
{
	struct wasm_child *c;
	int hops = 0;

	while (pid > 0 && hops++ < WASM_CHILD_MAX) {
		c = wasm_child_by_pid(pid);
		if (c == NULL)
			return 0;
		if (c->c_parent == ancestor)
			return 1;
		pid = c->c_parent;
	}
	return 0;
}

/*
 * Post SIGCHLD to a child's tracked parent (c_parent) so its asynchronous
 * reaper runs.  Called whenever one of this kernel's processes changes state
 * that a POSIX parent is owed a notification for: exit (CLD_EXITED), a job
 * stop (CLD_STOPPED) or resume (CLD_CONTINUED).  The signal rides the same
 * p_sigpend -> gate -> drain route as the tty signals, so the pump reschedules
 * the parent to its syscall boundary and the drain runs its handler even while
 * the parent is blocked reading the tty with no keystroke -- the whole point of
 * slice 3, since without it a shell never learns a job changed (pipeline_pgrp
 * stays pinned at shell_pgrp and no [1]+Stopped / Running status is ever
 * printed).  The proc-tree reparent-to-init on exit does not defeat this: the
 * wasm reaper keys on c_parent, not p_pptr, and only the real c_parent ever
 * reaches wasm_child_wait's slot scan, so init can never steal the reap.  A
 * signal is a pending-bit, so repeated transitions before the parent runs
 * coalesce to one wake, exactly as real sigqueue coalesces same-signals.
 */
static void
wasm_child_post_chld(pid_t parent_pid)
{
	struct wasm_child *pc;
	struct proc *pp;

	pc = wasm_child_by_pid(parent_pid);
	if (pc == NULL || pc->c_proc == NULL || pc->c_exited)
		return;
	pp = pc->c_proc;
	mutex_enter(pp->p_lock);
	sigaddset(&pp->p_sigpend.sp_set, SIGCHLD);
	mutex_exit(pp->p_lock);
	/* Wake a POLL/KEVENT/CONSOLE-blocked parent so the gate can reschedule
	 * it to reach its boundary and the drain can deliver; the drain itself
	 * needs no wake because a running child checks pending at every svc. */
	wasm_activity++;
}

void	wasm_fg_intr(void);
void
wasm_fg_intr(void)
{
	struct wasm_child *c;
	pid_t init, sess = 0, shell = 0;
	int i;

	/*
	 * Ctrl-C is SIGINT to the tty's foreground job.  A shell with job
	 * control on publishes the job's process group via TIOCSPGRP, so the
	 * group-target path below marks that whole group.  The console shell
	 * here runs with monitor mode off (``set -m`` is ignored), so no group
	 * is ever published and fg_pgid stays 0; but the shell still forks each
	 * job into its own group, so the foreground jobs are exactly the login
	 * shell's live *descendants*.  The shell, its session leader and init
	 * are its *ancestors* -- never reachable by the descendant walk below
	 * -- so ^C cannot destroy the session even before the per-job SIGINT
	 * disposition is consulted at the syscall boundary
	 * (wasm_child_sigterm_check): a job that installed a handler (bash,
	 * vim, tmux) survives and reaps ^C itself.
	 */
	if (wasm_tty_fg_pgid > 0) {
		for (i = 0; i < WASM_CHILD_MAX; i++) {
			c = &wasm_children[i];
			if (c->c_proc == NULL || c->c_exited)
				continue;
			if (c->c_proc->p_pgid != wasm_tty_fg_pgid)
				continue;
			if (c->c_block &&
			    c->c_block_reason == WASM_CBLOCK_CONSOLE)
				continue;
			c->c_sigterm = 1;
		}
		return;
	}

	if (initproc == NULL)
		return;
	init = initproc->p_pid;
	for (i = 0; i < WASM_CHILD_MAX; i++) {	/* login: init's direct child */
		c = &wasm_children[i];
		if (c->c_proc != NULL && !c->c_exited && c->c_parent == init)
			sess = c->c_proc->p_pid;
	}
	if (sess != 0) {
		for (i = 0; i < WASM_CHILD_MAX; i++) {	/* the login shell */
			c = &wasm_children[i];
			if (c->c_proc != NULL && !c->c_exited &&
			    c->c_parent == sess)
				shell = c->c_proc->p_pid;
		}
	}
	if (shell == 0)
		return;

	for (i = 0; i < WASM_CHILD_MAX; i++) {
		c = &wasm_children[i];
		if (c->c_proc == NULL || c->c_exited)
			continue;
		if (c->c_proc->p_pgid == shell)
			continue;		/* the shell's own group */
		if (wasm_child_descends(c->c_proc->p_pid, shell))
			c->c_sigterm = 1;
	}
}

/*
 * fg_tstp: Ctrl-Z arrived on the console.  Same target selection as
 * wasm_fg_intr -- the tty's foreground job only, never the shell, its
 * session leader or init -- but instead of the terminate flag it sets a
 * SIGTSTP request, consumed at the job's next syscall boundary by
 * wasm_child_native_intr: disposition DFL stops the job
 * (WASM_CBLOCK_STOP, W_STOPCODE reported once to the parent's WUNTRACED
 * wait, CLD_STOPPED posted so the shell prints its "[1]+ Stopped"
 * notice and the prompt returns).  With no fg job running the walk
 * matches nothing, like the real tty signalling an empty foreground
 * group with VSUSP.
 */
void	wasm_fg_tstp(void);
void
wasm_fg_tstp(void)
{
	struct wasm_child *c;
	pid_t init, sess = 0, shell = 0;
	int i;

	if (wasm_tty_fg_pgid > 0) {
		for (i = 0; i < WASM_CHILD_MAX; i++) {
			c = &wasm_children[i];
			if (c->c_proc == NULL || c->c_exited)
				continue;
			if (c->c_proc->p_pgid != wasm_tty_fg_pgid)
				continue;
			if (c->c_block &&
			    c->c_block_reason == WASM_CBLOCK_CONSOLE)
				continue;
			c->c_sigtstp = 1;
		}
		return;
	}

	if (initproc == NULL)
		return;
	init = initproc->p_pid;
	for (i = 0; i < WASM_CHILD_MAX; i++) {	/* login: init's direct child */
		c = &wasm_children[i];
		if (c->c_proc != NULL && !c->c_exited && c->c_parent == init)
			sess = c->c_proc->p_pid;
	}
	if (sess != 0) {
		for (i = 0; i < WASM_CHILD_MAX; i++) {	/* the login shell */
			c = &wasm_children[i];
			if (c->c_proc != NULL && !c->c_exited &&
			    c->c_parent == sess)
				shell = c->c_proc->p_pid;
		}
	}
	if (shell == 0)
		return;

	for (i = 0; i < WASM_CHILD_MAX; i++) {
		c = &wasm_children[i];
		if (c->c_proc == NULL || c->c_exited)
			continue;
		if (c->c_proc->p_pgid == shell)
			continue;		/* the shell's own group */
		if (wasm_child_descends(c->c_proc->p_pid, shell))
			c->c_sigtstp = 1;
	}
}

/*
 * wasm_child_sigterm_check: called at a guest syscall boundary.  If the
 * running child has a pending Ctrl-C, consume it and return what the guest's
 * own SIGINT disposition asks for (WASM_SIGINT_*), so the caller can kill,
 * ignore, or deliver a handler rather than force a death that would override
 * a handler the guest installed.  A native wasm guest has no signal table,
 * so SIGINT is always fatal (KILL) for it.
 */
int	wasm_child_sigterm_check(void);
int
wasm_child_sigterm_check(void)
{
	struct wasm_child *c;
	uint32_t disp;

	if (wasm_current_child < 0)
		return WASM_SIGINT_NONE;
	c = &wasm_children[wasm_current_child];
	if (!c->c_sigterm)
		return WASM_SIGINT_NONE;
	c->c_sigterm = 0;
	if (c->c_exited)
		return WASM_SIGINT_NONE;
	disp = (c->c_i486 != NULL) ?
	    (uint32_t)((struct i486_vm *)c->c_i486)->sig_handler[SIGINT] : 0;
	if (disp > 1)
		return WASM_SIGINT_HANDLER;
	if (disp == 1)
		return WASM_SIGINT_IGNORE;
	c->c_termsig = SIGINT;
	return WASM_SIGINT_KILL;
}

/*
 * Drain a native signal a tty ISIG or a kill(2) posted to the running child.
 *
 * A tmux pane's console is raw, so nullcons never calls wasm_fg_intr for it:
 * the ^C/^Z bytes reach the pane pty, where tty.c's ISIG fires ttysignal ->
 * pgrp2signal, posting a *native* signal to the emul_i486 proc; kill(2) posts
 * the same way (see wasm_child_post_sig).  Nothing read that native set before,
 * so signals sat pending forever.  The console path (wasm_child_sigterm_check)
 * covers only the cooked-console c_sigterm flag; this covers the native case.
 *
 * We take the first actionable signal pending in l_sigpend, then p_sigpend
 * (l-first mirrors issignal; curlwp IS this child here), honouring the guest's
 * own vm->sig_handler[] disposition via wasm_native_decide.  For a job STOP we
 * park the child in WASM_CBLOCK_STOP (the pump keeps it out until SIGCONT or a
 * default-terminating signal); SIGCONT on an already-resumed child just drops
 * any stale pending stop and carries on.  A masked signal is left pending and
 * re-taken on the next boundary.  LW_PENDSIG bookkeeping is deferred to slice 3
 * (inert under this cooperative scheduler).
 */
int
wasm_child_native_intr(int *signo)
{
	struct wasm_child *c;
	struct lwp *l = curlwp;
	struct proc *p = l->l_proc;
	ksiginfo_t ksi;
	size_t i;
	int stopped;

	*signo = 0;
	if (wasm_current_child < 0)
		return WASM_SIGINT_NONE;
	c = &wasm_children[wasm_current_child];
	if (c->c_exited)
		return WASM_SIGINT_NONE;
	stopped = (c->c_block && c->c_block_reason == WASM_CBLOCK_STOP);

	/*
	 * Console Ctrl-Z arrives as a per-child flag (no native sigpend
	 * slot, mirroring the c_sigterm console path): fold it into this
	 * drain as a posted SIGTSTP so the disposition, mask deferral,
	 * the stop bookkeeping below and the CLD_STOPPED post to the
	 * parent are identical to a kill-originated SIGTSTP.
	 */
	if (c->c_sigtstp) {
		c->c_sigtstp = 0;
		mutex_enter(p->p_lock);
		sigaddset(&p->p_sigpend.sp_set, SIGTSTP);
		mutex_exit(p->p_lock);
	}

	mutex_enter(p->p_lock);
	for (i = 0; i < __arraycount(wasm_native_sigs); i++) {
		int sig = wasm_native_sigs[i];
		sigpend_t *sp;
		uint32_t disp;
		int action;

		if (sigismember(&l->l_sigpend.sp_set, sig))
			sp = &l->l_sigpend;
		else if (sigismember(&p->p_sigpend.sp_set, sig))
			sp = &p->p_sigpend;
		else
			continue;
		if (sig != SIGCONT && sig != SIGSTOP) {
			sigset_t *sm = wasm_mask_home(p);
			if (sigismember(sm != NULL ? sm : &l->l_sigmask, sig))
				continue;	/* masked: defer to next boundary */
		}
		disp = (c->c_i486 != NULL) ?
		    (uint32_t)((struct i486_vm *)c->c_i486)->sig_handler[sig] : 0;
		action = wasm_native_decide(sig, disp, stopped);
		if (action == WASM_SIGINT_NONE)
			continue;		/* e.g. held-until-resume: not now */
		(void)sigget(sp, &ksi, sig, NULL);	/* consume; owns ksiginfo */
		/* A resume discards any stop still queued (mirror kpsignal2). */
		if (sig == SIGCONT) {
			sigdelset(&l->l_sigpend.sp_set, SIGTSTP);
			sigdelset(&l->l_sigpend.sp_set, SIGSTOP);
			sigdelset(&p->p_sigpend.sp_set, SIGTSTP);
			sigdelset(&p->p_sigpend.sp_set, SIGSTOP);
		}
		mutex_exit(p->p_lock);

		*signo = sig;
		switch (action) {
		case WASM_SIGINT_KILL:
			c->c_termsig = sig;
			return WASM_SIGINT_KILL;
		case WASM_SIGINT_STOP:
			c->c_block = 1;
			c->c_block_reason = WASM_CBLOCK_STOP;
			c->c_stopsig = sig;
			c->c_stop_reported = 0;
			/* Reflect the stop in the process state so ps(1) and
			 * procfs report T (STAT column), as a real stopped job
			 * does; the SIGCONT resume below restores SACTIVE. */
			c->c_proc->p_stat = SSTOP;
			/* ps renders the proc's synthetic idle LWP (the
			 * only entry in p_lwps, never scheduled); stamp it
			 * LSSTOP so the STAT column reports T, as a real
			 * stopped job does. */
			{
				struct lwp *cl = LIST_FIRST(&p->p_lwps);
				if (cl != NULL)
					cl->l_stat = LSSTOP;
			}
			/* CLD_STOPPED: the job-control parent must learn the
			 * job stopped so its reaper reports [1]+Stopped and
			 * clears the pipeline even with no further keystroke. */
			wasm_child_post_chld(c->c_parent);
			return WASM_SIGINT_STOP;
		case WASM_SIGINT_IGNORE:
		case WASM_SIGINT_RESUME:
			/*
			 * A resume consumes the stop: reflect it in the
			 * process state (ps T -> R) at the moment SIGCONT is
			 * actually delivered, exactly where a real kernel
			 * wakes the stopped proc.  Not at slice entry: the
			 * pump's failed resume attempts also enter there,
			 * while the job is still stopped.
			 */
			if (action == WASM_SIGINT_RESUME &&
			    c->c_proc->p_stat == SSTOP) {
				struct lwp *cl = LIST_FIRST(&p->p_lwps);
				c->c_proc->p_stat = SACTIVE;
				if (cl != NULL && cl->l_stat == LSSTOP)
					cl->l_stat = LSSLEEP;
			}
			/* A resumed child with a SIGCONT handler still runs it. */
			if (action == WASM_SIGINT_RESUME && disp > 1)
				return WASM_SIGINT_HANDLER;
			return WASM_SIGINT_IGNORE;
		default:			/* HANDLER */
			return WASM_SIGINT_HANDLER;
		}
	}
	mutex_exit(p->p_lock);
	/* re-stamp the stop on the synthetic LWP: a pump resume attempt
	 * may have epoch-touched it while the job is still stopped. */
	if (stopped) {
		struct lwp *cl = LIST_FIRST(&p->p_lwps);
		if (cl != NULL && cl->l_stat != LSSTOP)
			cl->l_stat = LSSTOP;
	}
	return WASM_SIGINT_NONE;
}

/*
 * wasm_child_wait: shared wait4/wait6 service over the child table.
 * options carries WNOHANG: a caller that asks not to block (bash's
 * SIGCHLD reaper, tmux's event loop) must get 0 back at once when its
 * children are still live -- blocking it on CBLOCK_CHILD instead froze
 * the shell mid-prompt and tmux's input relay for the whole lifetime
 * of any backgrounded job.
 */
static int
wasm_child_wait(idtype_t idtype, id_t id, int options, int *status,
    register_t *rvp)
{
	struct wasm_child *c;

	if (idtype != P_ALL && idtype != P_PID)
		return EOPNOTSUPP;
	for (;;) {
		int live = 0, got = -1, report_stop = 0;
		for (int i = 0; i < WASM_CHILD_MAX; i++) {
			c = &wasm_children[i];
			if (c->c_proc == NULL)
				continue;
			/* only this caller's own children are waitable */
			if (c->c_parent != curlwp->l_proc->p_pid)
				continue;
			if (idtype == P_PID &&
			    (pid_t)id != c->c_proc->p_pid)
				continue;
			/*
			 * A job stop is reported once (WUNTRACED), separately
			 * from the child's eventual death: the child stays
			 * stopped and unreaped, so a later kill of it yields a
			 * second, WIFSIGNALED status -- never coalesced.
			 */
			if (c->c_block && c->c_block_reason == WASM_CBLOCK_STOP &&
			    !c->c_stop_reported && (options & WUNTRACED)) {
				got = i;
				report_stop = 1;
				break;
			}
			if (!c->c_exited) {
				live++;
				continue;
			}
			got = i;
			break;
		}
		if (got >= 0) {
			c = &wasm_children[got];
			if (report_stop) {
				if (status != NULL)
					*status = (int)W_STOPCODE(c->c_stopsig);
				*rvp = c->c_proc->p_pid;
				c->c_stop_reported = 1;	/* report each stop once */
				return 0;			/* leave it stopped */
			}
			if (status != NULL)
				*status = c->c_termsig != 0 ?
				    (int)c->c_termsig :	/* WIFSIGNALED */
				    (int)W_EXITCODE(c->c_exitcode & 0377, 0);
			*rvp = c->c_proc->p_pid;
			wasm_child_reap(c);
			return 0;
		}
		if (live == 0)
			return ECHILD;
		if (options & WNOHANG) {
			*rvp = 0;	/* live children, nothing to reap */
			return 0;
		}
		/*
		 * A child of ours that has never run: execute it as a
		 * nested slice right here.  The caller may itself be a
		 * running child slice (a shell waiting on pipeline
		 * children), and the host scheduler only starts
		 * top-level slices; nesting wasm_run_child keeps the
		 * whole family on one wasm stack, where a JSPI suspend
		 * inside the child unwinds (and resumes) through the
		 * parent's frames intact.
		 */
		for (int i = 0; i < WASM_CHILD_MAX; i++) {
			c = &wasm_children[i];
			if (c->c_proc == NULL || c->c_started)
				continue;
			if (c->c_parent != curlwp->l_proc->p_pid)
				continue;
			wasm_run_child(i);
			live = 0;	/* re-scan: it exited or ran */
			break;
		}
		if (live == 0)
			continue;
		if (wasm_concurrency && wasm_current_child >= 0) {
			/* A child waiting on a blocked child: end the slice
			 * (retry on resume) so the host can run the waited
			 * child; only init suspends the epoch via JSPI. */
			wasm_children[wasm_current_child].c_block = 1;
			wasm_children[wasm_current_child].c_block_reason =
			    WASM_CBLOCK_CHILD;
			wasm_children[wasm_current_child].c_wait_wuntrace =
			    (options & WUNTRACED) != 0;
			return WASM_BLOCK;
		}
		if (wasm_jspi == 0)
			return EWOULDBLOCK;
		wasm_host_wait(WASM_WAIT_CHILD);
	}
}

/*
 * wasm_child_post_sig: post a native signal to a guest kill(2) target by
 * marking it pending on the child(ren) the pump will reschedule
 * (wasm_native_child_intr) so each reaches its syscall boundary, where
 * wasm_child_native_intr applies the disposition.  This is the guest's only
 * signal-posting path (bash's `kill`, `fg`/`bg` -> SIGCONT, ^Z from the tty is a
 * separate ISIG path that lands the same way).  No decision here: posting and
 * delivery are deliberately split so the disposition logic stays in one place
 * (the drain), per the lockstep invariant.  kill(2) pid semantics: >0 one proc,
 * 0 and <-1 the target process group, -1 every proc.  Signals outside the
 * routable set are accepted but not delivered (slice 3 generalises this).  A
 * SIGCONT drops the target's pending stop signals first, as kpsignal2 does, so
 * a stop queued just before the CONT cannot re-stop the job right after resume.
 */
int
wasm_child_post_sig(pid_t pid, int sig)
{
	struct proc *self = curlwp->l_proc;
	int i, matched = 0;

	if (sig == 0)
		return 0;			/* signal 0: error checks only */
	if (sig < 0 || sig >= 32)
		return EINVAL;
	if (sig != SIGINT && sig != SIGQUIT && sig != SIGTSTP &&
	    sig != SIGSTOP && sig != SIGCONT && sig != SIGTERM && sig != SIGHUP &&
	    sig != SIGCHLD)
		return 0;			/* accepted, not routable yet */

	pid_t cont_parent = 0;

	for (i = 0; i < WASM_CHILD_MAX; i++) {
		struct wasm_child *c = &wasm_children[i];
		struct proc *p = c->c_proc;
		int hit;

		if (p == NULL || c->c_exited)
			continue;
		if (pid > 0)
			hit = (p->p_pid == pid);
		else if (pid == 0)
			hit = (p->p_pgrp != NULL && self->p_pgrp != NULL &&
			    p->p_pgrp->pg_id == self->p_pgrp->pg_id);
		else if (pid == -1)
			hit = 1;
		else
			hit = (p->p_pgrp != NULL &&
			    p->p_pgrp->pg_id == (pid_t)(-pid));
		if (!hit)
			continue;
		matched = 1;
		mutex_enter(p->p_lock);
		if (sig == SIGCONT) {
			sigdelset(&p->p_sigpend.sp_set, SIGTSTP);
			sigdelset(&p->p_sigpend.sp_set, SIGSTOP);
			/* Resume of a genuinely-stopped job: its parent is owed
			 * CLD_CONTINUED so `jobs` flips to Running and the job
			 * is not shown as stopped any more.  Defer the post past
			 * the loop so we never nest the parent's p_lock inside
			 * this child's p_lock. */
			if (c->c_block && c->c_block_reason == WASM_CBLOCK_STOP)
				cont_parent = c->c_parent;
		}
		sigaddset(&p->p_sigpend.sp_set, sig);
		mutex_exit(p->p_lock);
	}
	if (cont_parent != 0)
		wasm_child_post_chld(cont_parent);	/* CLD_CONTINUED */
	return matched ? 0 : ESRCH;
}

/*
 * svc: syscall entry for user modules (ABI v1).  The host wires this
 * as every user module's env.svc import.  Numbers are the real NetBSD
 * SYS_* numbers; argp points to the matching sys_*_args struct in the
 * shared linear memory (wasm32 words match syscallarg_t exactly).
 * The call goes straight into the kernel's sys_* implementation --
 * the same function a trapframe dispatch would reach -- so user
 * programs share the real VFS, fd table, and credentials.
 *
 * Deviations: SYS_exit from a child unwinds its slice (the exit code
 * is picked up by wasm_run_child); SYS_exit from init reboots into
 * the host, matching what returning from _start already does.
 * WASM_SYS_spawn and SYS_wait6 are served from the child table
 * above rather than the MI exit paths, which assume real LWPs.
 *
 * Exported for the host (--export-all).
 */
void	wasm_user_reboot(void);		/* exec_wasm32.c */

/*
 * wasm_ts_deadline_ms: absolute timespec deadline to the ms form the
 * poll shim tracks; NULL (wait forever) and out-of-range become -1.
 */
static int
wasm_ts_deadline_ms(const struct timespec *ts)
{
	int64_t ms;

	if (ts == NULL)
		return -1;
	ms = (int64_t)ts->tv_sec * 1000 + ts->tv_nsec / 1000000;
	return ms > INT_MAX || ms < 0 ? -1 : (int)ms;
}

/*
 * wasm_poll_slice: the blocking shape shared by poll, __pollts50 and
 * __pselect50.  The epoch model cannot cv_sleep in-kernel (no runnable
 * LWP wakes the slice), so probe non-blocking and, on no events,
 * suspend in the host so it can run other pending processes (a peer
 * that would make an fd ready), then retry -- the same shape as the
 * SYS_read pipe path.  A finite timeout (ms) gets a monotonic
 * deadline; -1 waits forever.  Before suspending, deliver a pending
 * SIGCHLD to polling reapers (see wasm_i486_sigchld_before_block).
 * fds points to host-visible storage.  Returns 0 with *rvp = ready
 * count, an errno, or WASM_BLOCK / WASM_SIGDELIVERED (which callers
 * pass straight back to the dispatcher).
 */
static int
wasm_poll_slice(struct lwp *l, struct sys_poll_args *la, int to,
    register_t *rvp)
{
	struct timespec deadline, nowts;
	register_t rv = 0;
	int have_deadline = 0;
	int error;

	if (to > 0) {
		getnanouptime(&deadline);
		deadline.tv_sec += to / 1000;
		deadline.tv_nsec += (long)(to % 1000) * 1000000L;
		if (deadline.tv_nsec >= 1000000000L) {
			deadline.tv_sec++;
			deadline.tv_nsec -= 1000000000L;
		}
		have_deadline = 1;
	}
	for (;;) {
		SCARG(la, timeout) = 0;	/* non-blocking probe */
		error = sys_poll(l, la, &rv);
		if (error != 0 || rv != 0 || to == 0 || wasm_jspi == 0)
			break;
		if (wasm_i486_sigchld_before_block(0))
			return WASM_SIGDELIVERED;
		if (have_deadline) {
			getnanouptime(&nowts);
			if (nowts.tv_sec > deadline.tv_sec ||
			    (nowts.tv_sec == deadline.tv_sec &&
			     nowts.tv_nsec >= deadline.tv_nsec)) {
				rv = 0;	/* timed out, no events */
				break;
			}
		}
		if (wasm_concurrency && wasm_current_child >= 0) {
			wasm_children[wasm_current_child].c_block = 1;
			wasm_children[wasm_current_child].c_block_reason =
			    WASM_CBLOCK_POLL;
			wasm_children[wasm_current_child].c_block_activity =
			    wasm_activity;
			return WASM_BLOCK;
		}
		wasm_host_wait(WASM_WAIT_CHILD);
	}
	*rvp = rv;
	return error;
}

/*
 * wasm_fdset_poll: the fd_set<->pollfd translation shared by __pselect50
 * and __select50.  Scans the (pointer-translated) guest readiness sets,
 * waits through wasm_poll_slice, then rewrites each set to keep only the
 * ready fds and reports the count in *rvp.  `to` is the relative timeout
 * in ms (see wasm_poll_slice; -1 waits forever).  Returns WASM_BLOCK /
 * WASM_SIGDELIVERED for the caller to pass straight back to the
 * dispatcher, an errno, or 0 with *rvp set.
 */
static int
wasm_fdset_poll(struct lwp *l, fd_set *in, fd_set *ou, fd_set *ex,
    int nd, int to, register_t *rvp)
{
	struct sys_poll_args la;
	struct pollfd pf[WASM_PSELECT_MAXFD];
	register_t rv = 0;
	int nfd = 0, i, error;

	if (nd < 0 || nd > WASM_PSELECT_MAXFD * 32)
		return EINVAL;
	for (i = 0; i < nd && nfd < WASM_PSELECT_MAXFD; i++) {
		short ev = 0;

		if (in != NULL && FD_ISSET(i, in))
			ev |= POLLIN;
		if (ou != NULL && FD_ISSET(i, ou))
			ev |= POLLOUT;
		if (ex != NULL && FD_ISSET(i, ex))
			ev |= POLLPRI;
		if (ev == 0)
			continue;
		pf[nfd].fd = i;
		pf[nfd].events = ev;
		pf[nfd].revents = 0;
		nfd++;
	}
	SCARG(&la, fds) = pf;
	SCARG(&la, nfds) = nfd;
	error = wasm_poll_slice(l, &la, to, &rv);
	if (error == WASM_BLOCK || error == WASM_SIGDELIVERED)
		return error;
	if (error == 0 && rv > 0) {
		int w, n = 0;

		for (w = 0; w * __NFDBITS < nd; w++) {
			fd_mask kr = 0, kw = 0, ke = 0;

			for (i = 0; i < nfd; i++) {
				fd_mask bit;
				short re = pf[i].revents;

				if (re == 0 ||
				    (pf[i].fd / __NFDBITS) != w)
					continue;
				bit = (fd_mask)1 <<
				    (pf[i].fd % __NFDBITS);
				if (in != NULL && (re & (POLLIN |
				    POLLERR | POLLHUP |
				    POLLNVAL)) != 0) {
					kr |= bit;
					n++;
				}
				if (ou != NULL && (re & (POLLOUT |
				    POLLERR | POLLHUP)) != 0) {
					kw |= bit;
					n++;
				}
				if (ex != NULL && (re & (POLLPRI |
				    POLLERR | POLLHUP)) != 0) {
					ke |= bit;
					n++;
				}
			}
			if (in != NULL)
				in->fds_bits[w] &= kr;
			if (ou != NULL)
				ou->fds_bits[w] &= kw;
			if (ex != NULL)
				ex->fds_bits[w] &= ke;
		}
		rv = n;
	}
	*rvp = rv;
	return error;
}

/*
 * wasm_kevent_slice: the blocking shape for __kevent100 (nvim/libuv, and
 * libevent if kqueue ever beats poll).  i386 and wasm32 agree on the
 * byte layout of struct kevent and struct timespec (32-bit pointers,
 * int64 "data" at 4-byte alignment in both), and the kernel's
 * copyin/copyout are memcpy over the guest address space, so the
 * (already pointer-translated) args go straight to sys___kevent100.
 *
 * Blocking mirrors wasm_poll_slice: force timeout {0,0}, probe, and if
 * nothing is ready return WASM_BLOCK so the host re-runs the slice when
 * input, peer activity, a net frame, or the caller's timeout wakes it
 * (see WASM_CBLOCK_KEVENT).  EVFILT_TIMER fires because wasm_clock_tick
 * advances the guest clock every svc entry and every wake check, and the
 * kernel's timer knotes land on the kqueue ready list.
 *
 * One subtlety beyond poll: kevent is STATEFUL.  The changelist is
 * applied on the first pass; a retry that re-applied it would turn every
 * EV_DELETE into a spurious ENOENT event the second time.  So c_block
 * records c_kev_pending = kq fd, and a retry that finds it set passes
 * nchanges=0.  It is cleared when the call finally returns events,
 * times out, or errors.
 */
static int
wasm_kevent_slice(struct lwp *l, const struct sys___kevent100_args *a,
    register_t *rvp)
{
	struct timespec deadline, nowts, ts0 = { 0, 0 };
	struct wasm_child *c = wasm_current_child >= 0 ?
	    &wasm_children[wasm_current_child] : NULL;
	register_t rv = 0;
	const struct timespec *ts = SCARG(a, timeout);
	int64_t to_ms;
	int have_deadline = 0, reapplied = 0, error;

	/* caller timeout: NULL or negative = infinite; 0 = pure non-blocking */
	if (ts == NULL || ts->tv_sec < 0)
		to_ms = -1;
	else
		to_ms = ts->tv_sec * 1000 + ts->tv_nsec / 1000000;

	if (to_ms > 0) {
		getnanouptime(&deadline);
		deadline.tv_sec += to_ms / 1000;
		have_deadline = 1;
	}

	for (;;) {
		struct sys___kevent100_args la = *a;

		if (c != NULL && !reapplied && c->c_kev_pending ==
		    SCARG(a, fd)) {
			/* retry after a block: the changelist is already in
			 * the kernel; probe for events only. */
			SCARG(&la, nchanges) = 0;
			reapplied = 1;
		}
		SCARG(&la, timeout) = &ts0;
		error = sys___kevent100(l, &la, &rv);
		if (error != 0 || rv != 0 || to_ms == 0 || wasm_jspi == 0) {
			if (error != 0 || rv != 0 || to_ms == 0) {
				if (c != NULL && c->c_kev_pending ==
				    SCARG(a, fd))
					c->c_kev_pending = -1;
			}
			break;
		}
		if (wasm_i486_sigchld_before_block(0))
			return WASM_SIGDELIVERED;
		if (have_deadline) {
			wasm_clock_tick();
			nanouptime(&nowts);
			if (nowts.tv_sec > deadline.tv_sec ||
			    (nowts.tv_sec == deadline.tv_sec &&
			     nowts.tv_nsec >= deadline.tv_nsec)) {
				rv = 0;	/* timed out, no events */
				if (c != NULL && c->c_kev_pending ==
				    SCARG(a, fd))
					c->c_kev_pending = -1;
				break;
			}
		}
		if (wasm_concurrency && wasm_current_child >= 0) {
			c->c_block = 1;
			c->c_block_reason = WASM_CBLOCK_KEVENT;
			c->c_block_activity = wasm_activity;
			c->c_block_wake = have_deadline ?
			    (uint64_t)deadline.tv_sec * 1000000u +
			    (uint64_t)deadline.tv_nsec / 1000u : UINT64_MAX;
			c->c_kev_pending = SCARG(a, fd);
			return WASM_BLOCK;
		}
		wasm_host_wait(WASM_WAIT_CHILD);
	}
	*rvp = rv;
	return error;
}

/*
 * wasm_write_slice: the blocking shape for write()/writev(), the mirror of
 * the SYS_read shim in the dispatch.  A blocking write to a full pipe,
 * socket or pty cv_sleeps inside the kernel, and no runnable LWP can wake
 * that sleep in the epoch model: the slice never returns, so `cat bigfile |
 * wc -c` strands forever once the pipe buffer fills (a reader's read only
 * bumps wasm_activity -- there is no kernel wakeup that reaches here).
 * Force FNONBLOCK for fd types whose writers can block, let the kernel
 * return EWOULDBLOCK (or a partial write the guest will continue), and
 * retry as a WASM_BLOCK child woken by activity -- which a draining reader
 * now produces (see the SYS_read bump at the tail of wasm_user_svc).
 * Fds that were already non-blocking keep their honest EWOULDBLOCK (libuv
 * depends on it) -- except pty slave fds: the tmux pane hands the login
 * shell an O_NONBLOCK stdout, and stdio writers (cat of the 57 KB boot
 * motd) treat EAGAIN as fatal and strand the art mid-file, so retry
 * those transparently: on a real system the pane slave is blocking and
 * the writer sleeps.
 */
static int
wasm_write_slice(struct lwp *l, int nr, const void *uap, register_t *rvp)
{
	register_t rv = 0;
	int error;

	for (;;) {
		const struct sys_write_args *wa = uap;	/* fd slot shared */
		file_t *fp;
		int isblockable = 0, ispty = 0, wasnb = 0, wasnbio = 0;

		fp = fd_getfile(SCARG(wa, fd));
		if (fp != NULL) {
			struct vnode *vp = fp->f_vnode;

			ispty = fp->f_type == DTYPE_VNODE && vp != NULL &&
			    vp->v_mount != NULL &&
			    strcmp(vp->v_mount->mnt_stat.f_fstypename,
				"ptyfs") == 0;
			isblockable = fp->f_type == DTYPE_PIPE ||
			    fp->f_type == DTYPE_SOCKET || ispty;
			if (isblockable) {
				wasnb = (fp->f_flag & FNONBLOCK) != 0;
				fp->f_flag |= FNONBLOCK;
				if (fp->f_type == DTYPE_SOCKET) {
					struct socket *so = fp->f_socket;
					solock(so);
					wasnbio = (so->so_state &
					    SS_NBIO) != 0;
					so->so_state |= SS_NBIO;
					sounlock(so);
				}
			}
			fd_putfile(SCARG(wa, fd));
		}
		error = (nr == SYS_write) ?
		    sys_write(l, uap, &rv) : sys_writev(l, uap, &rv);
		if (isblockable) {
			fp = fd_getfile(SCARG(wa, fd));
			if (fp != NULL) {
				if (!wasnb)
					fp->f_flag &= ~FNONBLOCK;
				if (fp->f_type == DTYPE_SOCKET && !wasnbio) {
					struct socket *so = fp->f_socket;
					solock(so);
					so->so_state &= ~SS_NBIO;
					sounlock(so);
				}
				fd_putfile(SCARG(wa, fd));
			}
		}
		if (error != EWOULDBLOCK || wasm_jspi == 0 ||
		    (wasnb && !ispty))
			break;
		if (wasm_i486_sigchld_before_block(1)) {
			rv = 0;
			error = EINTR;
			break;
		}
		if (wasm_concurrency && wasm_current_child >= 0) {
			wasm_children[wasm_current_child].c_block = 1;
			wasm_children[wasm_current_child].c_block_reason =
			    WASM_CBLOCK_POLL;
			wasm_children[wasm_current_child].c_block_activity =
			    wasm_activity;
			return WASM_BLOCK;
		}
		wasm_host_wait(WASM_WAIT_CHILD);
	}
	*rvp = rv;
	return error;
}

int
wasm_user_svc(int nr, int argp)
{
	const void *uap = (const void *)(uintptr_t)argp;
	register_t rv = 0;
	struct lwp *l = curlwp;
	int ispty = 0;
	int error;

	/* Keep the host-backed clock's timehands fresh (see clock.c). */
	wasm_clock_tick();

	/* Flush loopback frames queued by earlier syscalls (see drain). */
	wasm_net_drain();

	if (wasm_sock_trace && wasm_sock_svc_p(nr))
		printf("[sock] pid %d svc %d enter\n",
		    (int)curlwp->l_proc->p_pid, nr);

	/* Ctrl-C pending (native guest: SIGINT is always fatal here). */
	if (wasm_child_sigterm_check() == WASM_SIGINT_KILL) {
		wasm_engine_throw();	/* to wasm_run_child */
		/* NOTREACHED */
	}

	/*
	 * Each case reinterprets argp as the specific args struct;
	 * the user side declares the identical layout.
	 */
	switch (nr) {
	case SYS_read:
		/*
		 * Blocking read: the console driver returns EWOULDBLOCK
		 * when its input ring is empty.  With JSPI, suspend the
		 * epoch in the host (which resolves when input arrives)
		 * and retry; the whole chain from the host's promising
		 * entry to wasm_host_wait is wasm frames, as JSPI
		 * requires.
		 *
		 * Pipes take the same route with a different wait
		 * reason: a pipe reader that cv_sleeps inside sys_read
		 * strands the slice (no runnable LWP can wake it in the
		 * epoch model) while the child that would feed the pipe
		 * waits for the host to start it.  Read pipes with
		 * FNONBLOCK forced on and let the host scheduler run
		 * pending children before the retry.
		 */
		ispty = 0;
		for (;;) {
			const struct sys_read_args *ra = uap;
			file_t *fp;
			int ispipe = 0, wasnb = 0, wasnbio = 0;

			fp = fd_getfile(SCARG(ra, fd));
			if (fp != NULL) {
				struct vnode *vp = fp->f_vnode;

				ispty = fp->f_type == DTYPE_VNODE &&
				    vp != NULL && vp->v_mount != NULL &&
				    strcmp(vp->v_mount->mnt_stat.f_fstypename,
					"ptyfs") == 0;
				/*
				 * /dev/tty is the ctty node: a cdev mknod'd into
				 * the tmpfs /dev, so the ptyfs fstype test above
				 * misses it.  A read on it resolves per-process in
				 * the ctty driver to either the caller's real pty
				 * (a tmux pane) or the console (a never-had-a-ctty
				 * process); either way a blocking read cv_sleeps,
				 * which no runnable LWP can wake in the epoch
				 * model.  Treat the ctty node like a pty: force
				 * FNONBLOCK and let the pty host-wait retry below
				 * re-run it, exactly as the ptyfs slave fd and the
				 * console already do.
				 */
				if (!ispty && fp->f_type == DTYPE_VNODE &&
				    vp != NULL && vp->v_type == VCHR) {
					struct vattr va;
					extern const struct cdevsw
					    ctty_cdevsw;
					extern const struct cdevsw
					    *cdevsw_lookup(dev_t);

					if (VOP_GETATTR(vp, &va,
					    curlwp->l_cred) == 0 &&
					    cdevsw_lookup(va.va_rdev) ==
					    &ctty_cdevsw)
						ispty = 1;
				}
				ispipe = fp->f_type == DTYPE_PIPE ||
				    fp->f_type == DTYPE_SOCKET || ispty;
				if (ispipe) {
					wasnb = (fp->f_flag & FNONBLOCK) != 0;
					fp->f_flag |= FNONBLOCK;
					/*
					 * A socket read honours so_state SS_NBIO,
					 * not f_flag (soo_read -> soreceive tests the
					 * socket state; same trap as do_sys_accept,
					 * see the SYS_accept comment).  Without it a
					 * blocking socket read with an empty rcvbuf
					 * cv_sleeps in sbwait: no runnable LWP can
					 * wake it in the epoch model, so the slice
					 * never returns and the host event loop
					 * starves (seen as ssh hanging after its
					 * banner, relay connect never firing).
					 */
					if (fp->f_type == DTYPE_SOCKET) {
						struct socket *so = fp->f_socket;
						solock(so);
						wasnbio = (so->so_state &
						    SS_NBIO) != 0;
						so->so_state |= SS_NBIO;
						sounlock(so);
					}
					}
				fd_putfile(SCARG(ra, fd));
			}
			error = sys_read(l, ra, &rv);
			if (ispipe) {
				fp = fd_getfile(SCARG(ra, fd));
				if (fp != NULL) {
					if (!wasnb)
						fp->f_flag &= ~FNONBLOCK;
					if (fp->f_type == DTYPE_SOCKET &&
					    !wasnbio) {
						struct socket *so = fp->f_socket;
						solock(so);
						so->so_state &= ~SS_NBIO;
						sounlock(so);
					}
					fd_putfile(SCARG(ra, fd));
				}
			}
			if (error != EWOULDBLOCK || wasm_jspi == 0 || wasnb)
				break;
			if (ispipe) {
				if (wasm_i486_sigchld_before_block(1)) {
					rv = 0;
					error = EINTR;
					break;
				}
				if (wasm_concurrency && wasm_current_child >= 0) {
					wasm_children[wasm_current_child].c_block = 1;
					wasm_children[wasm_current_child].c_block_reason =
					    WASM_CBLOCK_POLL;
					wasm_children[wasm_current_child].c_block_activity =
					    wasm_activity;
					return WASM_BLOCK;
				}
				wasm_host_wait(WASM_WAIT_CHILD);
			} else if (wasm_concurrency && wasm_current_child >= 0) {
				/* A child reading the terminal (e.g. a tmux
				 * client owning the tty): block and let the
				 * host re-run it when input arrives, rather
				 * than suspending the epoch -- only init
				 * idles the whole epoch on console input. */
				wasm_children[wasm_current_child].c_block = 1;
				wasm_children[wasm_current_child].c_block_reason =
				    WASM_CBLOCK_CONSOLE;
				return WASM_BLOCK;
			} else {
				/* Blocked reading the console: this is the
				 * prompt reader.  Ctrl-C must discard the
				 * line, not terminate us (see fg_intr). */
				wasm_console_reader = 1;
				wasm_host_wait(WASM_WAIT_INPUT);
				wasm_console_reader = 0;
			}
		}
		break;
	case SYS_write:
	case SYS_writev:
		/* blocking writes: see wasm_write_slice */
		error = wasm_write_slice(l, nr, uap, &rv);
		if (error == WASM_BLOCK || error == WASM_SIGDELIVERED)
			return error;
		break;
	case SYS_open: {
		struct sys_open_args oa;
		const char *op;
		static const char *const stdalias[3] = {
			"/dev/stdin", "/dev/stdout", "/dev/stderr"
		};
		int k;
		int dfd = -1;
		const char *q;

		oa = *(const struct sys_open_args *)uap;
		op = (const char *)(uintptr_t)SCARG(&oa, path);
		if (op != NULL) {
			/*
			 * /dev/std{in,out,err} and /dev/fd/<N>: the fdesc(5)
			 * namespace.  mtree ships the std paths as symlinks
			 * into /dev/fd, but this kernel generation has no
			 * in-tree fdescfs or devfs (qemu systems get it
			 * through their own /dev) and tmpfs-over-/dev hides
			 * whatever the image baked, so programs that reopen
			 * their descriptors by name get an error -- notably
			 * BSD sort, which opens "/dev/stdin" whenever its
			 * input is not a regular file (dies exit 2 on every
			 * `cmd | sort'), and bash process substitution,
			 * which opens "/dev/fd/63"-style paths for every
			 * <(...) (killed powerline's job segment with
			 * "bash: /dev/fd/63: Device not configured").
			 * Answer them with a dup of the descriptor: fdesc's
			 * open plus mode adjustment simplified to the
			 * descriptor's actual (superset) mode; O_CLOEXEC
			 * from the caller is not reproduced (fdesc does),
			 * which only ever leaks a pipe fd to a grandchild.
			 */
			for (k = 0; k < 3; k++)
				if (strcmp(op, stdalias[k]) == 0)
					dfd = k;
			if (dfd < 0 && strncmp(op, "/dev/fd/", 8) == 0) {
				for (q = op + 8, dfd = 0;
				    *q >= '0' && *q <= '9'; q++)
					dfd = dfd * 10 + (*q - '0');
				if (q == op + 8 || *q != '\0' ||
				    dfd >= (1 << 20))
					dfd = -1;	/* not numeric */
			}
			if (dfd >= 0) {
				struct sys_dup_args sa;

				SCARG(&sa, fd) = dfd;
				error = sys_dup(l, &sa, &rv);
				break;
			}
			/*
			 * The single-terminal console model has no meaningful
			 * locking: /dev/tty and /dev/console are tmpfs nodes
			 * whose flock blocks.  tmux opens /dev/tty with
			 * O_EXLOCK in the client and again in the server
			 * (tty_open); the client's flock then wedges the
			 * server's open on the lockf cv -- no clock
			 * interrupt, no wakeup, silent hang.  Drop the
			 * advisory-lock flags for those two paths.
			 */
			if (strcmp(op, "/dev/tty") == 0 ||
			    strcmp(op, "/dev/console") == 0) {
				SCARG(&oa, flags) &= ~(O_EXLOCK | O_SHLOCK);
			}
		}
		error = sys_open(l, &oa, &rv);
		break;
	}
	case SYS___mount50:
		/* name/path/data pointers are translated by the i486 ptrmask
		 * before this is reached (see wasm_i486.c). */
		error = sys___mount50(l,
		    (const struct sys___mount50_args *)uap, &rv);
		break;
	case SYS_unmount:
		error = sys_unmount(l, (const struct sys_unmount_args *)uap,
		    &rv);
		break;
	case SYS_close:
		error = sys_close(l, (const struct sys_close_args *)uap, &rv);
		break;
	case SYS_getpid: {
		register_t rvs[2] = { 0, 0 };
		error = sys_getpid_with_ppid(l, uap, rvs);
		rv = rvs[0];
		break;
	}
	case SYS_chdir:
		error = sys_chdir(l, (const struct sys_chdir_args *)uap, &rv);
		break;
	case SYS___getcwd:
		error = sys___getcwd(l, (const struct sys___getcwd_args *)uap,
		    &rv);
		break;
	case SYS_unlink:
		error = sys_unlink(l, (const struct sys_unlink_args *)uap, &rv);
		break;
	case SYS_mkdir:
		error = sys_mkdir(l, (const struct sys_mkdir_args *)uap, &rv);
		break;
	case SYS_rmdir:
		error = sys_rmdir(l, (const struct sys_rmdir_args *)uap, &rv);
		break;
	case SYS_access:
		error = sys_access(l, (const struct sys_access_args *)uap, &rv);
		break;
	case SYS_dup2:
		error = sys_dup2(l, (const struct sys_dup2_args *)uap, &rv);
		break;
	case SYS_readlink:
		error = sys_readlink(l, (const struct sys_readlink_args *)uap,
		    &rv);
		break;
	case SYS_fchdir:
		error = sys_fchdir(l, (const struct sys_fchdir_args *)uap, &rv);
		break;
	case SYS_rename:
		error = sys_rename(l, (const struct sys_rename_args *)uap, &rv);
		break;
	case SYS_link:
		error = sys_link(l, (const struct sys_link_args *)uap, &rv);
		break;
	case SYS_symlink:
		error = sys_symlink(l, (const struct sys_symlink_args *)uap,
		    &rv);
		break;
	case SYS_linkat:
		error = sys_linkat(l, (const struct sys_linkat_args *)uap, &rv);
		break;
	case SYS_symlinkat:
		error = sys_symlinkat(l,
		    (const struct sys_symlinkat_args *)uap, &rv);
		break;
	case SYS_renameat:
		error = sys_renameat(l,
		    (const struct sys_renameat_args *)uap, &rv);
		break;
	case SYS_unlinkat:
		error = sys_unlinkat(l,
		    (const struct sys_unlinkat_args *)uap, &rv);
		break;
	case SYS_mkdirat:
		error = sys_mkdirat(l, (const struct sys_mkdirat_args *)uap,
		    &rv);
		break;
	case SYS_faccessat:
		error = sys_faccessat(l,
		    (const struct sys_faccessat_args *)uap, &rv);
		break;
	case SYS_fchmod:
		error = sys_fchmod(l, (const struct sys_fchmod_args *)uap, &rv);
		break;
	case SYS_fchown:
		error = sys_fchown(l, (const struct sys_fchown_args *)uap, &rv);
		break;
	case SYS_chmod:
		error = sys_chmod(l, (const struct sys_chmod_args *)uap, &rv);
		break;
	case SYS_chown:
		error = sys_chown(l, (const struct sys_chown_args *)uap, &rv);
		break;
	case SYS_mknodat:
		/* NetBSD 11 has no SYS_mknod: libc mknod(2) routes to
		 * mknodat(AT_FDCWD,...).  basicrc's MAKEDEV needs it to
		 * create /dev nodes. */
		error = sys_mknodat(l, (const struct sys_mknodat_args *)uap,
		    &rv);
		break;
	case SYS___dup3100:
		/* NetBSD 11 libc dup2(2) is __dup3(fd, fd2, 0), not the
		 * legacy SYS_dup2 above -- MAKEDEV's `exec 3>&1` dies
		 * without it, so /dev never populates. */
		error = sys___dup3100(l, (const struct sys___dup3100_args *)uap,
		    &rv);
		break;
	case SYS___setitimer50:
		error = sys___setitimer50(l,
		    (const struct sys___setitimer50_args *)uap, &rv);
		break;
	case SYS___mknod50: {
		/* pax (MAKEDEV's /dev extractor) uses the legacy __mknod50,
		 * not mknodat, to create the device nodes.  COMPAT_50 is not
		 * built into the wasm kernel, so translate to mknodat here. */
		const struct compat_50_sys_mknod_args *ma = uap;
		struct sys_mknodat_args na;

		SCARG(&na, fd) = AT_FDCWD;
		SCARG(&na, path) = SCARG(ma, path);
		SCARG(&na, mode) = SCARG(ma, mode);
		SCARG(&na, PAD) = 0;
		SCARG(&na, dev) = SCARG(ma, dev);
		error = sys_mknodat(l, &na, &rv);
		break;
	}
	case SYS_lchmod:
		error = sys_lchmod(l, (const struct sys_lchmod_args *)uap, &rv);
		break;
	case SYS_lchown:
		error = sys_lchown(l, (const struct sys_lchown_args *)uap, &rv);
		break;
	case SYS___lutimes50:
		error = sys___lutimes50(l,
		    (const struct sys___lutimes50_args *)uap,
		    &rv);
		break;
	/*
	 * Privilege / scheduling / sync syscalls.  rc's "Starting local
	 * daemons" and login drop privileges (setgroups/setgid/setuid/
	 * seteuid/setegid) and nice daemons (setpriority); without these
	 * routed the default -EINVAL made every daemon fail, so init bailed
	 * to shutdown -> halt -> reboot(2) (also EINVAL) -> single-user.
	 */
	case SYS_sync:
		error = sys_sync(l, uap, &rv);
		break;
	case SYS_getgroups:
		error = sys_getgroups(l,
		    (const struct sys_getgroups_args *)uap, &rv);
		break;
	case SYS_setgroups:
		error = sys_setgroups(l,
		    (const struct sys_setgroups_args *)uap, &rv);
		break;
	case SYS_setpriority:
		error = sys_setpriority(l,
		    (const struct sys_setpriority_args *)uap, &rv);
		break;
	case SYS_getpriority:
		error = sys_getpriority(l,
		    (const struct sys_getpriority_args *)uap, &rv);
		break;
	case SYS_setuid:
		error = sys_setuid(l, (const struct sys_setuid_args *)uap, &rv);
		break;
	case SYS_setgid:
		error = sys_setgid(l, (const struct sys_setgid_args *)uap, &rv);
		break;
	case SYS_seteuid:
		error = sys_seteuid(l, (const struct sys_seteuid_args *)uap,
		    &rv);
		break;
	case SYS_setegid:
		error = sys_setegid(l, (const struct sys_setegid_args *)uap,
		    &rv);
		break;
	case SYS_setreuid:
		error = sys_setreuid(l, (const struct sys_setreuid_args *)uap,
		    &rv);
		break;
	case SYS_setregid:
		error = sys_setregid(l, (const struct sys_setregid_args *)uap,
		    &rv);
		break;
	case SYS_reboot:
		error = sys_reboot(l, (const struct sys_reboot_args *)uap, &rv);
		break;
	case SYS_fpathconf:
		error = sys_fpathconf(l,
		    (const struct sys_fpathconf_args *)uap, &rv);
		break;
	case SYS___getdents30:
		error = sys___getdents30(l,
		    (const struct sys___getdents30_args *)uap, &rv);
		break;
	case SYS___stat50:
		error = sys___stat50(l, (const struct sys___stat50_args *)uap,
		    &rv);
		break;
	case WASM_SYS_spawn: {
		const struct wasm_spawn_args *sa = uap;
		int pid = wasm_child_spawn(
		    (const char *)(uintptr_t)sa->path,
		    (char *const *)(uintptr_t)sa->argv);
		return pid;
	}
	case SYS___wait450: {
		/* wait4(pid, status, options, rusage): pid -1 = any */
		const struct sys___wait450_args *wa = uap;
		pid_t pid = SCARG(wa, pid);

		error = wasm_child_wait(pid == -1 ? P_ALL : P_PID,
		    (id_t)pid, SCARG(wa, options), SCARG(wa, status), &rv);
		if (error == WASM_BLOCK)
			return WASM_BLOCK;
		break;
	}
	case SYS_wait6: {
		/*
		 * Served from the child table: the MI wait path
		 * assumes real LWPs and signal delivery, neither of
		 * which exists for host-instantiated children.  Only
		 * P_ALL and P_PID blocking waits are supported; the
		 * loop suspends the epoch (JSPI) until the host has
		 * run a pending child to completion.
		 */
		const struct sys_wait6_args *wa = uap;

		error = wasm_child_wait(SCARG(wa, idtype), SCARG(wa, id),
		    SCARG(wa, options), SCARG(wa, status), &rv);
		if (error == WASM_BLOCK)
			return WASM_BLOCK;
		break;
	}
	case SYS_lseek:
		error = sys_lseek(l, uap, &rv);
		break;
	case SYS_fcntl:
		error = sys_fcntl(l, uap, &rv);
		break;
	case SYS_getppid: {
		register_t rvs[2] = { 0, 0 };
		error = sys_getpid_with_ppid(l, uap, rvs);
		rv = rvs[1];
		break;
	}
	case SYS_getuid:
		error = sys_getuid(l, uap, &rv);
		break;
	case SYS_geteuid:
		error = sys_geteuid(l, uap, &rv);
		break;
	case SYS_getgid:
		error = sys_getgid(l, uap, &rv);
		break;
	case SYS_getegid:
		error = sys_getegid(l, uap, &rv);
		break;
	case SYS___sysctl:
		error = sys___sysctl(l, uap, &rv);
		break;
	case SYS_getrlimit:
		error = sys_getrlimit(l, uap, &rv);
		break;
	case SYS_setrlimit:
		error = sys_setrlimit(l, uap, &rv);
		break;
	case SYS___clock_gettime50:
		error = sys___clock_gettime50(l, uap, &rv);
		break;
	case SYS___gettimeofday50:
		error = sys___gettimeofday50(l, uap, &rv);
		break;
	case SYS___nanosleep50:
		error = sys___nanosleep50(l, uap, &rv);
		break;
	case SYS___fstat50:
		error = sys___fstat50(l, uap, &rv);
		break;
	case SYS___lstat50:
		error = sys___lstat50(l, uap, &rv);
		break;
	case SYS_lpathconf:
		error = sys_lpathconf(l, (const struct sys_lpathconf_args *)uap,
		    &rv);
		break;
	case SYS_pread:
		error = sys_pread(l, (const struct sys_pread_args *)uap, &rv);
		break;
	case SYS_pwrite:
		error = sys_pwrite(l, (const struct sys_pwrite_args *)uap, &rv);
		break;
	case SYS___acl_get_link:
		error = sys___acl_get_link(l,
		    (const struct sys___acl_get_link_args *)uap, &rv);
		break;
	case SYS___statvfs190:
		error = sys___statvfs190(l, uap, &rv);
		break;
	case SYS___fstatvfs190:
		error = sys___fstatvfs190(l, uap, &rv);
		break;
	case SYS_kill: {
		const struct sys_kill_args *ka = uap;
		error = wasm_child_post_sig(SCARG(ka, pid), SCARG(ka, signum));
		break;
	}
	case SYS_dup:
		error = sys_dup(l, uap, &rv);
		break;
	case SYS_umask:
		error = sys_umask(l, uap, &rv);
		break;
	case SYS_getpgrp:
		error = sys_getpgrp(l, uap, &rv);
		break;
	case SYS_setpgid:
		error = sys_setpgid(l, uap, &rv);
		break;
	case SYS_setsid:
		error = sys_setsid(l, uap, &rv);
		break;
	case SYS___setlogin:
		error = sys___setlogin(l, uap, &rv);
		break;
	case SYS_revoke:
		/* The console is the wasm nullcons: revoking it has no
		 * meaning and VOP_REVOKE on its spec vnode faults.  init's
		 * setctty() ignores the return, so a no-op is correct. */
		error = 0;
		break;
	case SYS_fsync:
		error = sys_fsync(l, uap, &rv);
		break;
	case SYS_sched_yield:
		error = 0;
		break;
	/*
	 * libuv sizes its thread pool at startup from __sched_getaffinity (and
	 * probes __sched_getparam); __sched_setaffinity/setparam are the matching
	 * setters.  In the default arm they returned -EINVAL, which libuv surfaces
	 * as "operation not permitted" (Neovim logs it at startup; it is unrelated
	 * to the /sbin/init spawn bug that actually stalls the TUI).  The kernel
	 * already tracks each LWP's real (single-CPU) affinity and priority, so
	 * route to the in-tree handlers: getaffinity reports one usable CPU,
	 * getparam reports SCHED_OTHER/priority 0, the setters succeed.
	 */
	case SYS__sched_setparam:
		error = sys__sched_setparam(l, uap, &rv);
		break;
	case SYS__sched_getparam:
		error = sys__sched_getparam(l, uap, &rv);
		break;
	case SYS__sched_setaffinity:
		error = sys__sched_setaffinity(l, uap, &rv);
		break;
	case SYS__sched_getaffinity:
		error = sys__sched_getaffinity(l, uap, &rv);
		break;
	/*
	 * ioctl: the i486 shim (wasm_i486_syscall) handles the tty ioctls
	 * itself (nullcons has no termios) and routes the network family
	 * (group 'i': SIOC*) here with the data pointer already translated
	 * to a host address.  sys_ioctl -> ifioctl/in_control drives the
	 * real interface and inet stack (lo0, SIOCSIFADDR, SIOCGIFCONF...).
	 */
	case SYS_ioctl:
		error = sys_ioctl(l, uap, &rv);
		break;
	/*
	 * Unix-domain sockets, kqueue, pipe2 and getvfsstat: pass the
	 * (already pointer-translated) args struct straight to the kernel.
	 * The kernel's socket layer (uipc_socket + uipc_usrreq) and event
	 * layer (kern_event) are compiled in; only the i486 shim lacked the
	 * route.  kevent (svc 345) is deliberately absent: its struct
	 * kevent100 ABI differs from the kernel's and needs marshalling.
	 */
	case SYS___socket30:
		error = sys___socket30(l, uap, &rv);
		break;
	case SYS_bind:
		error = sys_bind(l, uap, &rv);
		break;
	case SYS_listen:
		error = sys_listen(l, uap, &rv);
		break;
	case SYS_shutdown:
		error = sys_shutdown(l, uap, &rv);
		break;
	case SYS_connect: {
		/*
		 * Blocking connect: the epoch model cannot cv_sleep in
		 * sowait (no runnable LWP wakes the slice), and the SYN-ACK
		 * from the host bridge only reaches the guest when the
		 * slice re-enters a syscall (wasm_net_drain).  So initiate
		 * the connect non-blocking (SS_NBIO -> EINPROGRESS) and,
		 * while the handshake is in flight, end the slice
		 * (WASM_BLOCK) so the host runs the bridge and re-runs us;
		 * on re-entry poll the socket state until it is connected
		 * or has failed.  A loopback connect completes inside the
		 * first sys_connect (error==0) and returns immediately, so
		 * the existing loopback path is unchanged.
		 */
		const struct sys_connect_args *ca = uap;
		int fd = SCARG(ca, s);
		file_t *fp;
		struct socket *so;

		for (;;) {
			short sostate;
			int err;

			fp = fd_getfile(fd);
			if (fp == NULL) {
				error = EBADF;
				break;
			}
			if (fp->f_type != DTYPE_SOCKET) {
				fd_putfile(fd);
				error = ENOTSOCK;
				break;
			}
			so = fp->f_socket;
			solock(so);
			if (so->so_state & SS_ISCONNECTED) {
				err = so->so_error;
				so->so_error = 0;
				sounlock(so);
				fd_putfile(fd);
				error = err;		/* 0 on success */
				rv = 0;
				break;
			}
			if (so->so_state & SS_ISCONNECTING) {
				err = so->so_error;	/* failure so far? */
				if (err != 0) {
					so->so_error = 0;
					sounlock(so);
					fd_putfile(fd);
					error = err;
					break;
				}
				sounlock(so);
				fd_putfile(fd);
			} else {
				/* fresh: initiate non-blocking */
				sostate = so->so_state;
				so->so_state |= SS_NBIO;
				sounlock(so);
				fd_putfile(fd);
				error = sys_connect(l, uap, &rv);
				fp = fd_getfile(fd);
				if (fp != NULL) {
					so = fp->f_socket;
					solock(so);
					so->so_state &= ~SS_NBIO;
					(void)sostate;
					sounlock(so);
					fd_putfile(fd);
				}
				if (error == 0 ||
				    (error != EINPROGRESS &&
				     error != EWOULDBLOCK))
					break;
			}
			if (wasm_concurrency && wasm_current_child >= 0) {
				wasm_children[wasm_current_child].c_block = 1;
				return WASM_BLOCK;
			}
			wasm_host_wait(WASM_WAIT_CHILD);
		}
		break;
	}
	/*
	 * Blocking accept (accept/paccept): the epoch model cannot cv_sleep
	 * in sowait (no runnable LWP wakes the slice), so put the listening
	 * socket in non-blocking mode (SS_NBIO -- do_sys_accept checks the
	 * socket state, not the file flag) and probe; on EWOULDBLOCK suspend
	 * in the host (WASM_BLOCK) so the peer child can run and connect,
	 * then retry -- the same shape as poll/read.  The accepted socket is
	 * left blocking by do_sys_accept (clrflags clears FNONBLOCK), so no
	 * fixup is needed there.  NetBSD nc uses paccept (svc 456); its
	 * sigmask is dropped (no async signals in the epoch model) to avoid
	 * sigsuspendsetup, which assumes a preemptive scheduler.
	 */
	case SYS_accept: case SYS_paccept: {
		const struct sys_accept_args *aa = uap;
		struct sys_paccept_args pa;
		const void *kua = uap;
		int fd = SCARG(aa, s);
		file_t *fp;
		struct socket *so;
		short sostate;
		int wasnb;

		if (nr == SYS_paccept) {
			pa = *(const struct sys_paccept_args *)uap;
			SCARG(&pa, mask) = NULL;
			kua = &pa;
		}
		for (;;) {
			fp = fd_getfile(fd);
			if (fp == NULL) {
				error = EBADF;
				break;
			}
			if (fp->f_type != DTYPE_SOCKET) {
				fd_putfile(fd);
				error = ENOTSOCK;
				break;
			}
			so = fp->f_socket;
			solock(so);
			sostate = so->so_state;
			wasnb = (fp->f_flag & FNONBLOCK) != 0;
			so->so_state |= SS_NBIO;
			sounlock(so);
			fd_putfile(fd);

			error = (nr == SYS_paccept)
			    ? sys_paccept(l,
				(const struct sys_paccept_args *)kua, &rv)
			    : sys_accept(l, aa, &rv);

			fp = fd_getfile(fd);
			if (fp != NULL) {
				so = fp->f_socket;
				solock(so);
				so->so_state = sostate;
				sounlock(so);
				fd_putfile(fd);
			}
			if (error != EWOULDBLOCK || wasm_jspi == 0 || wasnb)
				break;
			if (wasm_concurrency && wasm_current_child >= 0) {
				wasm_children[wasm_current_child].c_block = 1;
				return WASM_BLOCK;
			}
			wasm_host_wait(WASM_WAIT_CHILD);
		}
		break;
	}
	case SYS_sendto:
		error = sys_sendto(l, uap, &rv);
		break;
	case SYS_recvfrom:
		error = sys_recvfrom(l, uap, &rv);
		break;
	case SYS_readv:
		error = sys_readv(l, uap, &rv);
		break;
	case SYS_getsockname:
		error = sys_getsockname(l, uap, &rv);
		break;
	case SYS_getpeername:
		error = sys_getpeername(l, uap, &rv);
		break;
	case SYS_setsockopt:
		error = sys_setsockopt(l, uap, &rv);
		break;
	case SYS_getsockopt:
		error = sys_getsockopt(l, uap, &rv);
		break;
	/* sendmsg/recvmsg: the msghdr and its nested iovec/control pointers
	 * are already marshalled to host addresses by the inline case in
	 * wasm_i486_syscall; just hand it to the kernel. */
	case SYS_sendmsg:
		error = sys_sendmsg(l, uap, &rv);
		break;
	case SYS_recvmsg:
		error = sys_recvmsg(l, uap, &rv);
		break;
	case SYS_flock:
		error = sys_flock(l, uap, &rv);
		break;
	case SYS_socketpair:
		error = sys_socketpair(l, uap, &rv);
		break;
	case SYS_pipe2:
		error = sys_pipe2(l, uap, &rv);
		break;
	case SYS_kqueue:
		error = sys_kqueue(l, uap, &rv);
		break;
	case SYS___kevent100:
		/* kevent must block like poll, so it goes through
		 * wasm_kevent_slice rather than sys_* direct -- but route it
		 * only for libuv (nvim), which cannot run without kqueue.
		 * As soon as kevent() succeeds, libevent (tmux) switches its
		 * entire loop from poll to kqueue, and that switch is not
		 * proven here: after the server double-fork its reinit
		 * registers EV_ADD/READ on fd -1 (evsig socket never made)
		 * and the DELETE storm that follows empties the kqueue,
		 * wedging the server.  While kevent() answers ENOSYS, tmux
		 * stays on the poll shim the whole battery covers. */
		if (strcmp(l->l_proc->p_comm, "nvim") != 0) {
			error = ENOSYS;
			break;
		}
		error = wasm_kevent_slice(l, uap, &rv);
		if (error == WASM_BLOCK || error == WASM_SIGDELIVERED)
			return error;
		break;
	case SYS_minherit:
		/* ssh uses MINHERIT_ZERO on secret buffers (explicit_bzero);
		 * the kernel implements it, the shim just lacked the route. */
		error = sys_minherit(l, uap, &rv);
		break;
	case SYS_pathconf:
		/* nvim/libuv queries _PC_PATH_MAX through this (fpathconf is
		 * routed above); kern/vfs_syscalls.c implements it. */
		error = sys_pathconf(l, uap, &rv);
		break;
	case SYS___getvfsstat90:
		error = sys___getvfsstat90(l, uap, &rv);
		break;
	case SYS_poll: case SYS___pollts50: {
		/*
		 * Blocking poll: see wasm_poll_slice for the shape.
		 * tmux's libevent uses this after kqueue probing.
		 * __pollts50 (ssh's KEX timeout) carries the deadline as a
		 * timespec instead of ms; the sigmask is dropped (no async
		 * signals in the epoch model, see SYS_paccept).
		 */
		struct sys_poll_args la;
		int to;

		if (nr == SYS___pollts50) {
			const struct sys___pollts50_args *pa = uap;

			SCARG(&la, fds) = SCARG(pa, fds);
			SCARG(&la, nfds) = SCARG(pa, nfds);
			to = wasm_ts_deadline_ms(SCARG(pa, ts));
		} else {
			la = *(const struct sys_poll_args *)uap;
			to = SCARG(&la, timeout);
		}
		error = wasm_poll_slice(l, &la, to, &rv);
		if (error == WASM_BLOCK || error == WASM_SIGDELIVERED)
			return error;
		break;
	}
	case SYS___pselect50: {
		/*
		 * pselect(nd, in, ou, ex, ts, mask): bash 5.3's readline
		 * waits for console input through this, so an
		 * unimplemented svc logs the shell out at its first
		 * prompt.  The i386 fd_set words are 32-bit fd_mask,
		 * identical to this (wasm32) kernel's, so the guest sets
		 * are scanned and rewritten in place by wasm_fdset_poll.
		 * mask is dropped (no async signals, see SYS_paccept); ts
		 * is taken as a relative timeout, which is what readline
		 * passes (NULL = wait forever).
		 */
		const struct sys___pselect50_args *pa = uap;

		error = wasm_fdset_poll(l, SCARG(pa, in), SCARG(pa, ou),
		    SCARG(pa, ex), SCARG(pa, nd),
		    wasm_ts_deadline_ms(SCARG(pa, ts)), &rv);
		if (error == WASM_BLOCK || error == WASM_SIGDELIVERED)
			return error;
		break;
	}
	case SYS___select50: {
		/*
		 * select(nd, in, ou, ex, tv): vim's ncurses front-end
		 * blocks here waiting for console input, so an
		 * unimplemented svc spins the engine at full tilt and
		 * injected keystrokes never reach the program.  Same
		 * fd_set<->pollfd path as __pselect50 (wasm_fdset_poll);
		 * the only difference is a relative timeval rather than an
		 * absolute timespec (NULL tv = wait forever).
		 */
		const struct sys___select50_args *sa = uap;
		const struct timeval *tv = SCARG(sa, tv);
		int64_t to = -1;

		if (tv != NULL) {
			to = (int64_t)tv->tv_sec * 1000 +
			    (tv->tv_usec + 999) / 1000;
			if (to > INT_MAX)
				to = INT_MAX;
		}
		error = wasm_fdset_poll(l, SCARG(sa, in), SCARG(sa, ou),
		    SCARG(sa, ex), SCARG(sa, nd), (int)to, &rv);
		if (error == WASM_BLOCK || error == WASM_SIGDELIVERED)
			return error;
		break;
	}
	/*
	 * POSIX per-process interval timers, stubbed to succeed.  vim 9's
	 * mch_settimeout() calls timer_create()/__timer_settime50() to arm
	 * its ESC-vs-Alt timeout; with no handler the svc returned
	 * -EINVAL and vim popped "E1286: Could not set timeout" on every
	 * ESC.  The timer never fires (no SIGEV delivery), so ESC
	 * detection falls back to the plain read/select path that already
	 * works -- the prompt is gone and nothing regresses.  Deliberately
	 * stateless: the id is a fixed sentinel the stubs ignore, enough
	 * for vim's "already created" check to avoid re-creating.
	 */
	case SYS_timer_create: {
		const struct sys_timer_create_args *ca = uap;
		timer_t *idp = SCARG(ca, timerid);

		if (idp == NULL) {
			error = EFAULT;
			break;
		}
		*idp = 1;	/* non-zero sentinel; stubs ignore the value */
		error = 0;
		break;
	}
	case SYS___timer_settime50: {
		const struct sys___timer_settime50_args *ta = uap;
		struct itimerspec *ov = SCARG(ta, ovalue);

		if (ov != NULL)
			memset(ov, 0, sizeof(*ov));	/* report disarmed */
		error = 0;
		break;
	}
	case SYS___timer_gettime50: {
		const struct sys___timer_gettime50_args *ga = uap;
		struct itimerspec *vp = SCARG(ga, value);

		if (vp != NULL)
			memset(vp, 0, sizeof(*vp));	/* disarmed */
		error = 0;
		break;
	}
	case SYS_timer_delete:
		error = 0;
		break;
	case SYS_exit:
		if (wasm_current_child >= 0) {
			struct wasm_child *c = &wasm_children[wasm_current_child];
			const struct sys_exit_args *ea = uap;

			c->c_exitcode = SCARG(ea, rval);
			wasm_engine_throw();	/* to wasm_run_child */
			/* NOTREACHED */
		}
		printf("wasm: init exited via SYS_exit\n");
		wasm_user_reboot();	/* not reached */
		/* FALLTHROUGH */
	default:
		printf("wasm: svc %d unimplemented\n", nr);
		return -EINVAL;
	}

	if (wasm_sock_trace && wasm_sock_svc_p(nr))
		printf("[sock] pid %d svc %d -> %d\n",
		    (int)curlwp->l_proc->p_pid, nr,
		    error != 0 ? -error : (int)rv);

	/* A child that moved data may have made a poll-blocked peer readable:
	 * bump the activity counter so wasm_child_runnable re-runs it.  Not
	 * bumped on poll itself, so a blocked child does not wake itself.
	 * writev matters as much as write: the tmux server feeds the pane pty
	 * with writev(), so without it the pane shell blocked reading its
	 * slave is never woken by the keystrokes the server delivers.
	 * Reads matter the other way round: a child blocked writing (cat of a
	 * 57KB ANSI art into the full pty outq, or into a full pipe) only
	 * resumes once its reader drains -- and that drain is invisible
	 * unless the reader's read() bumps.  Without it /bin/cat /etc/smol.ansi
	 * stalls after the first buffer (~12 lines of art) and
	 * /bin/cat bigfile | wc -c deadlocks forever.  Gated on rv > 0 so a
	 * blocked reader polling empty never wakes itself. */
	switch (nr) {
	case SYS_write: case SYS_writev: case SYS_sendto: case SYS_sendmsg:
	case SYS_connect: case SYS_accept: case SYS_close: case SYS_exit:
		wasm_activity++;
		break;
	case SYS_read: case SYS_readv:
		if (error == 0 && (ssize_t)rv > 0)
			wasm_activity++;
		break;
	}

	return error != 0 ? -error : (int)rv;
}
