# HANDOFF — smolBSD-in-WASM (wasm32 kernel port + in-kernel i486 interpreter + browser/node harness)

*Written 2026-12-13, **status-updated 2026-12-24**. Covers the effort from
2026-11-25 to 2026-12-24 (HEAD `94ba2cee41f`, branch `supasmol-wasm`; run
`git log --oneline supasmol-wasm` for the exact set — 113 `wasm:`/`wasm/harness:`
commits), so a fresh session — human or agent — can resume without re-deriving
anything. Since 12-13: the **ctty / readpassphrase ssh-prompt saga (§17) is
CLOSED** (C1/C2/C3, user-accepted); a **harness console-freeze fix** landed
(`94ba2cee41f`); a **publish helper + 3-host ingress topology** is in place
(§18, one re-run pending on the user's side); the **page-tables / software-MMU
proposal was drafted then shelved** (§14.9); and the box was remapped again (§3).*

**Sources of truth (in order):**
- This document (state, decisions, roadmap, gotchas).
- `wasmrun/HOWTO.md` — operational harness doc. **Read it at the start of
  every session touching wasmrun/browser/kernel-boot work.** Current absolute
  location: **`/work/wasmrun/HOWTO.md`** (see §3; the old `/homeimil/...` home
  is gone).
- Session corpus: maki session `ChP5htUbUg462jFjnAgVu` (155 MB, imported;
  resume with `maki -r ChP5htUbUg462jFjnAgVu`). Per-topic memory notes live at
  `/home/maki/.local/state/maki/projects/work-1f92008dc8753ba3/memories/`
  (tags `wasm`, `debug`, `signals`, `kernel`, `ctty`, `ssh`, `smolbsd`,
  `browser_harness`, …) — the names appear inline below.
- Git: `git log supasmol-wasm --oneline` (all commits `wasm:` /
  `wasm/harness:`, one commit = one validated fix).

---

## 1. What was built, one paragraph

A **wasm32 (wasi-ABI) NetBSD kernel port** — `sys/arch/wasm` — that runs a
real NetBSD kernel inside a WebAssembly instance (fixed 2 GB linear memory,
JSPI suspend/resume instead of threads), mounts a **raw GPT/FFS smolBSD
root image staged into guest memory**, runs `init(8)`, and — the centerpiece
— contains an **in-kernel i486 (x86 32-bit) instruction interpreter**
(`emul_i486`) so it executes stock **i386 binaries** (dynamically linked,
via `ld.elf_so`) that no wasm host could run natively. On top of it: a
cooperative multi-process "epoch" scheduler, a syscall bridge (svc ABI +
guest-pointer marshalling), paravirtual console/pty/NIC, a **node CLI host,
a boot-measurement host, and a browser host** (xterm.js + WebSocket relay),
and enough tty/job-control/signal correctness that **tmux, vim, ksh, bash
and the nbakery developer image are fully interactive** — in a browser tab.
Boot to prompt: ~3.5 s. The whole guest is one `WebAssembly.Instance`.

## 2. Timeline (all dates 2026)

| Dates | Milestone |
|---|---|
| 11-25 → 11-26 | First linked `netbsd.wasm`; boot to `init(8)` exec via md(4)+FFS; epoch scheduler; flat memory map; linked-in wasm32 userland (`binfmt_wasm32`) |
| 11-27 → 11-28 | Multi-process children + `wait6`; JSPI blocking; real svc ABI; **in-kernel i486 interpreter boots a stock i386 image**; dynamic linking; E5 JIT tier explored and **removed** (perf finding); console EOF/line-discipline |
| 11-29 → 11-30 | Concurrency: cooperative slice preemption, blocking-poll suspend+retry, unix sockets/kqueue/pipes; **pty support → tmux runs**; stateful console termios; `wio0` paravirtual NIC (raw IPv4 ↔ JS host); lo0/PF_INET |
| 12-01 → 12-02 | x87 FPU emulator + fixes (`ps` hang); `*at` syscalls; ssh-through-bridge fixes (socket read, pollts, rx wake); pipe-stall + fg-group ^C; `tmux` busy-spin fix |
| 12-03 → 12-04 | **Host harness committed** (`sys/arch/wasm/harness/`); 2 GB memory + offset-staged root images; bsdshell boot (privilege/mount marshalling, /dev seeding, procfs, /dev/std*, /dev/fd) |
| 12-05 → 12-06 | nested tmux; pselect/kevent slices for nvim headless; exit-FNONBLOCK poisoning fix; /dev/fd stat-mirror fix; font/term polish; ^C-during-CPU-bound fix (macrotask yield); tmux colour rewrite |
| 12-07 | **The interactive-TTY saga**: native-signal drain (tmux ^C), per-proc sigmask ownership, SA_RESTART, SIGCHLD delivery, exec SIG_IGN inherit, stop/continue (job control at full parity with reference), select50 + timer stubs → **vim fully usable**, nvim headless green |
| 12-08 | i486 **speed campaign phase 1: ×1.65 shipped**; boot attribution; **block-cache (trace-JIT-lite) campaign → NO-GO, concept retired** with banked harvest; browser 2 GB reload-race fix; public-deploy decision (ingress, relay-off) |
| 12-09 | **sshd hang hunt → sigaction copy-out fix `5e585ff6126`** (HEAD); "hang" reclassified as measured RSA-keygen slowness (×250–494); 4.6 s "metronome" closed as *no mechanism identified*; canary deployed |
| 12-10 → 12-13 | housekeeping: smolBSD license headers `72c80215caa`, ghost-home header symlinks → real files `2a2b28d2167`, two-host build doc `8b15812615b`; **sigaction `oldact` fix re-landed `311998c4494`**; box remap (`/work` becomes the live tree) |
| 12-14 → 12-22 | **ctty / readpassphrase ssh-prompt saga (§17) — CLOSED**: `f4d5dc0cffa` (block delivered signal during guest handler) → `02a4feed02c` (tty-posted SIGTSTP → Ctrl-Z) → **C1 `d09525bb91b`** (console fallback in ctty driver) → **C2 `fae92b735ff`** (per-process /dev/tty) → **C3 `9c99818767e`** (downgrade flush tcsetattr so ssh prompts appear). User browser full-login verified; `userland` peer ACCEPTED |
| 12-22 → 12-24 | **harness console-freeze fix** `94ba2cee41f` (pump yields on a 2 ms time budget, not only every 32 slices → `yes`/nvim spin no longer starves xterm); **publish tooling** `wasmrun/publish-smolwasm.sh` + browser symlinks made relative (§18); **page-tables / software-MMU proposal drafted & shelved** (§14.9) |

## 3. Where everything lives (post-move paths!)

Remapped AGAIN after 12-13: **`/homeimil` is now GONE.** `/work` is the live
NetBSD-src checkout and is a bind of the host path `/home/imil/src/NetBSD-src`
(memory `container-work-mount.md`) — HEAD `94ba2cee41f`, working tree clean
apart from the build dir `sys/arch/wasm/compile/` (untracked, keep). The
**`smolBSD` image tree is a SIBLING of `NetBSD-src` on the host**
(`/home/imil/src/smolBSD/images`): reachable when working on the host (or via
the `smith`→`tatooine` sshfs mount, §18) but **NOT inside the `/work` container
bind** — so `browser/*.img` / `browser/netbsd` symlinks look **dangling inside
the container** yet resolve on the host. **Do not** rewrite them to absolute
paths; that is exactly what broke uploads (§18). Agent home is now `/home/maki`.

| What | Where |
|---|---|
| Kernel tree (live) | `/work/sys/arch/wasm/{wasm,include,conf,compile,harness,webboot}` (== host `/home/imil/src/NetBSD-src/...`) |
| Built artifact | `/work/sys/arch/wasm/compile/WASM/netbsd` (**2 171 878 B**, HEAD `94ba2cee41f` == C3 tip build; serve it, don't copy it) |
| **Working harness** | `/work/wasmrun/` — run.mjs, run_boot.mjs, serve.mjs, net_relay.mjs, browser/, HOWTO.md, **publish-smolwasm.sh** (§18) |
| Root images | host `/home/imil/src/smolBSD/images/*.img` — **owned by `userland` (intercom peer, named `work` in older notes); NEVER rebuild or write** (see §10). Host sibling tree, not in the `/work` bind |
| Session corpus / memories | `/home/maki/.local/state/maki/projects/work-1f92008dc8753ba3/` (memories + session jsonl) |

**⚠ Harness drift (verify current per-file state before syncing):** as of 12-13
these working-copy harness files were **ahead** of the committed in-tree
`sys/arch/wasm/harness/` — `browser/index.html` (2 GB allocation retry loop,
boot-overlay progress card, `fail()`/`unhandledrejection` fatal surfacing →
xterm), `serve.mjs` (`--bind`/`--no-relay`/`--max-age`, ETag/304), `run.mjs`
(+39), and `run_boot.mjs` (BOOTATTR fork, working-copy only). The index.html
**pump-yield** fix has since been committed (`94ba2cee41f`); confirm what still
needs syncing with `git status`/`git log` (the *served* set lives at
`/work/wasmrun/browser/`, which §18 also publishes — it may be ahead of the
tracked tree). Harness commits are allowed (pattern `wasm/harness: <text>`),
validation-first; commit **only the harness files**, never `git add -A`.
`sys/arch/wasm/webboot/` is a **legacy** first-gen web-boot experiment
(committed `boot.js`/`kernel_worker.js`/`netbsd.wasm`) — superseded by
`harness/browser/`, do not revive without checking §8 first.

## 4. Kernel architecture (`sys/arch/wasm`)

- **MD layer** (`wasm/wasm_machdep*`, `wasm_main.c`, `wasm_loader.c`,
  `wasm_console*` = nullcons, `wasm_loader.c` = root-image + svc dispatch +
  child table). Compile: `compile/WASM/{netbsd config, Makefile}` — build
  with `/homeimil/tmp/maki/build-kernel.sh` (`buildrc=0` and 0 `error:`
  lines = green; `rm -f <changed>.o netbsd` first).
- **Memory map**: fixed 2 GB `WebAssembly.Memory`; root FFS region
  `[1.5 GB, 2 GB)`; kernel + guests below. No MMU semantics: guests get one
  flat RWX region — **`mprotect`/`munmap` are no-ops**, `mmap(MAP_FIXED)`
  overwrites code (this single fact caused the block-cache staleness bug
  class, §9).
- **Epoch scheduler**: ONE host LWP runs every guest slice;
  `curlwp->l_proc` is repointed per slice; per-proc LWPs in `p_lwps` are
  **synthetic** (for ps/kvm only). Read `c->c_proc->p_sigpend` in the pump,
  NEVER `curlwp->l_sigpend` (cross-wake bug). `WASM_SLICE_STEPS=200000`
  (`wasm_i486.c` ~348). Block reasons: `YIELD1 CONSOLE2 CHILD3 SOCKET4
  POLL5 TIME6 KEVENT7`; runnable gate `wasm_child_runnable()`
  (`wasm_loader.c` ~1235) — waking a blocked child requires updating THIS
  gate (two-halves rule, `wasm_native_intr_scheduler_wake.md`).
- **JSPI**: blocking host operations suspend the wasm instance
  (`WebAssembly.promising`); every "blocking" kernel operation = suspend +
  retry slice. Host pump (run.mjs ~263-321) round-robins runnable children,
  16 ms backoff when none runnable, **macrotask yield every 32 slices**
  (`bf033915f73`) or console input starves during CPU-bound guests.
- **svc ABI + guest-pointer table**: i486 guests trap svc; `i486_ptrmask[]`
  (`wasm_i486.c`, 513 entries) marks which syscallarg slots are guest
  pointers to translate (`I486_PTR(k)`, 0-based, NULL slots skipped —
  so OUT params MUST be registered). Dispatch `wasm_user_svc()`
  (`wasm_loader.c switch(nr)`); `error!=0 ? -error : rv`;
  default prints `svc N unimplemented`.
- Boot identity: the artifact carries `smolsig` BUILD stamps; boot log
  "1472 MB of memory"; `wasm_dump_children` (0x1c), syscall trace hook
  (0x1d) available via syscall-number hooks (see `nvim_wasm_stall.md`).

## 5. The i486 interpreter (`emul_i486.c` + `wasm_i486.c`)

Monolithic `switch(op)` (op 1818..2978, nested `switch(op2)` ~2370)
interleaving fetch+decode+execute. Hot helpers `always_inline`
(`55db8e3c6d1`, `e67b8e94ffd`): `fetch8/16`, `rd_mem/wr_mem` (single
flat-range check + size-specific memcpy; **bounds-check BEFORE write ⇒
atomic fault**), `decode_modrm`, `alu_exec`, `cond_taken`, flag setters.
`struct i486_state` = POD regs[8]+eip+eflags (snapshot-safe). Generic
`rd/wr` accessors **assume sz ∈ {1,2,4}** (documented `3c42fd386ea`); FPU
uses its own `fp_load/fp_store` (x87 ≤80 bit) and `x_rd/x_st` (SSE 16 B).

- x87 emulator (`6cc2af5779d`, fixed `0511611fd34`/`2a3b6de8a40` stack
  effects + FSTSW C3 = `ps` hang); SSE2 subset for nvim (`18c8e3d49ab`) +
  pshuf family (`a28e56036ba`, was nvim's SIGSEGV 139).
- `wasm_i486_load/fork/exec/snapshot/run_child` in `wasm_i486.c`;
  `struct wasm_i486_task` (:133) embeds `vm` **by value** — `snapshot`
  memcpy's the whole task (save/restore child-owned pointers around it,
  `chbase` pattern ~2721).
- Fault model: `i486_run` non-OK ⇒ `i486_vm->fault_va` ⇒ exec returns 139
  (SIGSEGV) unconditionally (no refault loop).
- Steady-state interpret ≈ 16 ns/step post-phase-1; guest step counter
  `vm->steps` (cumulative per child; `wasm_child_steps(idx)` import).

**Signal architecture (the decoupled model)** — `wasm_i486_signal_model_decoupled.md`:
emul_i486 has **no `e_sendsig`, `l_sigactions` stays EMPTY**. Guest
dispositions live in `vm->sig_handler[32]` (0=DFL, 1=IGN, >1=handler VA),
filled by the `SYS___sigaction_sigtramp`/compat sigaction shims. Delivery =
`i486_deliver_signal()` pushes signo + sets eip=handler +
`sig_return_eip=SIGRET`. Disposition map by svc number: **46**
compat_13_sigaction13 (flags@8), **291** compat_16 sigaction14 (flags@20),
**340** `__sigaction_sigtramp` (5 args; tramp/ver never consulted) — all
three now **copy out `osa`** (`5e585ff6126`, §12).
Native→guest path: tty.c ISIG posts native signals to `p_sigpend`; drained
at the guest syscall boundary by `wasm_child_native_intr` (honours guest
mask) + the scheduler wakes POLL/TIME/KEVENT-blocked children with an
actionable native signal (`wasm_native_intr_ready` predicate in the gate).
Console (non-tty) ^C uses the separate `wasm_fg_intr`/`c_sigterm` path
(PATH A vs PATH B split, `console_input_cit.md`).

## 6. Bridge coverage highlights (Dec 3–6 cluster)

`/dev/std{in,out,err}` + `/dev/fd/N` by descriptor (`96bd436802b`,
`e4079d87650`); mount/getvfsstat marshalling + `/dev/md0a` seeding +
procfs (`a5b92001c54`→`0839d0b1ae2`); `WASM_BLOCK` honoured in marshalled
iovec syscalls (`63841b0b46a`); nonblocking-retry write slice + pre-set
O_NONBLOCK pty retry (`39d55c40ac8`, `f975e9e6e2b`); **exit-time FNONBLOCK
stamp restricted to DTYPE_VNODE** (`7aad74ea8c9` — stamping shared pipe
fps poisoned pax → MAKEDEV storm, `wasm_exit_nonblock_stamp.md`); /dev/fd
stat mirror alias-index bug (`56017ba3ce9`, `devfd_shim_makedev_noise.md`);
sched setter routing (`cdb7cbda07c`); `p_path` published on execve
(`592a577a1d8` — nvim `uv_exepath` re-exec'd /sbin/init without it).

## 7. Console, tty, tmux, job control (the 12-07 saga, CLOSED)

Read `wasm_tmux_caret_isig_rootcause.md` → `wasm_slice2_stop_findings.md` →
`wasm_slice4_monitor_mode_rootcause.md` → `coordination_handoff_jobcontrol_closed.md`
in that order for the full arc. Net result, all committed and at parity
with `userland`'s qemu reference (peer was named `work` then; `59fe553a26d` + `ac7f3465e28` +
`c81e8030bcb` + `8910829f06e` + `58f7551f843` + `af0bf7748d0`):

- monitor mode ON; per-job groups; **^Z stops/reports/glues**; ^C→130;
  async SIGCHLD reaper; spontaneous Done/Terminated; EINTR-free reads;
  child `PL_CONTROLT` inherit (`8910829f06e` — `isctty` needs it;
  `p_session` is a `p_pgrp->pg_session` macro).
- **NetBSD signal numbers (measured)**: SIGSTOP=17 (`kill -STOP`→145),
  SIGTSTP=18 (^Z→146), SIGCONT=19, SIGCHLD=20, SIGWINCH=28. Earlier
  "SIGTSTP=17" notes were WRONG.
- The red herrings that cost days, recorded so nobody repeats them: "parent
  never tcsetpgrp's the child" (handoff is child-side in
  `giveup_terminal`), `shopt -q monitor` lying, `pipeline_pgrp` pinning by
  powerline PS1, "monitor mode never enabled" (inferred, never measured —
  RETRACTED; fixed by mask-home + SA_RESTART).

## 8. Harness (the real operational doc is `wasmrun/HOWTO.md`)

One kernel, three hosts, all parsing `rootimg.h` + staging the raw GPT
image at its offset into `WASM_ROOTIMG_ADDR`:

- `run.mjs` — interactive node CLI (daily driver).
- `run_boot.mjs` — same + `BOOTATTR {json}` on `ZZ42ZZ` (boot attribution).
- `serve.mjs <port> [--bind addr] [--no-relay] [--max-age s]` +
  `browser/index.html` — browser host: fetch kernel + image, boot overlay,
  xterm.js, fonts; `http://localhost:8000/?root=<name>[&net=1]`.
  JSPI browser required (Chrome/Edge 137+, FF 153+, Safari 27+; node ≥ 25).
- `net_relay.mjs` — userspace IPv4 relay (guest `wio0` ring ↔ host
  TCP/UDP/ICMP, `createRelay`); `test_relay.mjs` self-tests it.
- `browser/` contains **only symlinks** → build tree + canonical images →
  rebuild = browser serves it live, no staging. (After the move these
  absolute links point at `/homeimil/src/NetBSD-src/...` — content-
  identical to `/work` today; repoint at `/work` when convenient.)

**Browser gotchas already solved** (`wasmrun_browser_reload_2gb_race.md`):
same-tab reload black-screen = fixed-2 GB `WebAssembly.Memory` alloc racing
the previous page's GC → **retry loop (10×, 300·attempt ms) + fatal
surfacing** in index.html (in the working copy only, §3!). Boot in top-level
await swallows errors unless you hook `onerror`/`unhandledrejection`.
serve.mjs ignores `Range:` (always 200 full body) — hash-compare accordingly.

**Public deploy** (decided 12-08, pending user go): serve it behind the
existing TLS reverse proxy on the public-facing host, **relay OFF** for
launch (`/relay` is an open TCP/UDP proxy → SSRF-class risk);
`rsync -a` is a trap (absolute symlinks dangle) — use `rsync -avL`; skip
`img/`, `run*.mjs`, `nv.*`; ≈115 MB. **Status: not yet re-rsynced after
Dec-8 harness fixes; container run-flags pending; `serve.mjs` is NOT
currently running on this box** — restart: `cd /homeimil/tmp/maki/wasmrun
&& nohup node serve.mjs 8000 &` (never kill a live one).

## 9. Performance story (all measurements; nothing to redo)

Read `i486_speedup_campaign.md` + `i486_blockcache_final_verdict.md` for
full detail. Summary:

- **Phase 1 SHIPPED ×1.65** (W1 ksh-arith 44.6→27–28 s): inlining commits
  `e67b8e94ffd` + `55db8e3c6d1`. Dead by measurement: -O3 (Δ0),
  computed-goto (clang already lowers to `br_table`), lazy flags (0.16/step,
  Δ0), bulk-memory/rep (not in top-15), steps-store batching (worse).
  Still ~223× off native-KVM.
- **Boot attribution** (run_boot.mjs BOOTATTR): host pre-guest **76 ms**;
  boot-to-prompt **3535 ms / 31.2 M steps / 113 ns-per-step** vs 16 ns CPU
  ⇒ **~85 % of boot is syscall-bridge/JSPI-suspend/host-I/O, NOT
  interpretation**. ⇒ the "~10 ms boot" headline is a BRIDGE project
  (parked; first step = per-svc wall-time histogram). **ns/step divergence
  = suspend-fraction detector** (standing diagnostic: CPU-bound ns/step vs
  workload ns/step).
- **Block-cache / trace-JIT-lite campaign: FINAL NO-GO, concept retired.**
  M1 0.58× (thrash), M1.5 0.97× with CLEAN counters ⇒ per pre-registered
  gate the concept dies permanently: replay at mean block length 2.65 costs
  per-insn what the interpreter costs; **the 89 % decode-elimination ceiling
  is real but unreachable via replay — only GENERATED CODE that eliminates
  DISPATCH can beat the interpreter**. Trace-JIT is **demand-gated**; any
  future decoder attempt MUST ship the **host differential test** (insn
  length + next-eip + branch target == interpreter step) with its patch.
  Patches archived: `~/tmp/maki/blc_m1_experiment.patch`, `blc_m15_...`.
  Banked correctness harvest (reusable in ANY decoder): rel8 sign-extension
  bug class; **flush-on-mmap/MAP_FIXED invalidation is mandatory** (flat
  model: ld.elf_so overwrites cached code; staleness = timing-lottery
  heisenbug); negative caching for uncovered heads; probe only at
  control-transfer targets + frequency gate; per-vm arena NEVER global
  keyed on vm pointer (pointer reuse across process death).
- **Measurement protocol (with `userland`, shared noisy host)**: decisions on
  in-session ratios only; absolutes only in gated `CLAIM 15`/`CLEAR` quiet
  windows with MemAvailable+load stamps; green gate is `ILDONE=<N>` **and**
  `fault rv=` count 0 (a stats dump can print inside a crash-loop); NEVER
  quote background output before the completion notification (twice burned).

## 10. Images, identity, and the `userland` channel

- Images (`bsdshell-i386`, `nbakery-i386`, `rescue-i386`) are built and
  owned by the intercom peer **`userland`** — the smolBSD *userland* half
  of the split (platform/images side); it was named **`work`** throughout
  the 2026-11/12 session corpus, so every `work` mention in the memory
  notes and in this file's §2/§7/§12 history means the same peer. It has
  a KVM reference rig + guest-exact binaries and gates every design.
  **We never rebuild or write images; kernel/harness only.**
- **Identity = smolsig trailer** (`tail -c 56`), NOT md5/mtime (booting
  churns WAPBL/utmpx; mkimg UUID stamps). Build sigs: bsdshell `33d49ab7`,
  nbakery `d8d71e26` (Dec-7); bsdshell rebuilt 08/12 (EDITOR vi→emacs fix,
  validated 5/5 OOB — `bsdshell_ksh_vi_mode_editor.md`).
- `nbakery-i386.img` is a **single shared inode** (dev 65025 inode 139232,
  474 566 200 B; shared-inode verified on the OLD single-host topology —
  read "shared?" below): userland's rw qemu boots mutate what our hosts
  read.
  Protocol: boots `-snapshot`; writes only under an announced
  `REPUBLISH <name> <bytes> sha256=<full-file> dirty-state:<state>`
  — label form canonical (`key:value` survives commas inside the
  state token; live announcements since 2026-12-09 already parse
  this way); the line deliberately carries **no smolsig trailer** —
  bytes+sha256 strictly dominate it, trailer identity lives in the
  text above — and **sha256 is computed after guest-off + the
  ~70 s FFS settle, never before**. **An ack means: re-hashed or
  pulled copy == the announced sha256, mtime quoted.** Guest must
  be OFF before "done
  writing". (2026-12-13: hosts are now DIFFERENT machines; same
  inode/dev numbers are consistent-with but not proof of a shared
  volume (dm-1 can exist twice). Frozen-state parity proven both
  sides: sha256 `6890bdc80c614298…6ff17c`. First-use discriminator:
  if our re-hash moves inside their settle window ⇒ shared volume,
  announce-only stands; else pull (`rsync` their file), verify
  against the announced sha256, then ack — we transport bytes,
  never author content. Current frozen mtime:
  **2026-12-09 10:17:11, keys-removed state** (ssh host keys deleted —
  first `sshd onestart` in a fresh boot regenerates them: see §12 L2).
- CI gap: ghcr has **no i386 leg** (amd64 + aarch64 only) — i386 images
  arrive only via userland's file channel; `smoler.sh pull` becomes reproducible
  only if an `ARCH=i386` CI leg lands (owner call, open).

## 11. Networking

`wio0` paravirt NIC: raw-IPv4 ring in guest memory (`wasm_net_rxbuf`,
`wio_rx_drain`, `ip_pktq`) bridged by `net_relay.mjs` to real host
TCP/UDP/ICMP; `ifconfig wio0 inet 10.0.99.2/24 up` + default route
(POINTOPOINT, no ARP); loopback dsts never egress (guest exfil recipe in
`wasm_guest_tty_input_limit.md`); `?net=1` / `WASM_NET=1` enables,
`WASM_UDP=1` adds UDP. ssh through the bridge works (Dec-2 fixes).
Do not expose `/relay` without `--no-relay`-class thought (§8).

## 12. The sshd-hang hunt (2026-12-09) — closed thread (§17 is now the latest)

Memory `sshd_hang_nbakery.md` (rev 13 + final wording) is authoritative.

- **L1 = REAL BUG, FIXED, committed `5e585ff6126` (HEAD, pushed):**
  the guest sigaction svcs never copy-out the previous disposition → query
  returned 0 with stack-junk `osa` → libc RMW helpers
  (`siginterrupt`/`sigset`/`sighold`) re-registered the junk handler → any
  delivered signal jumped into garbage (byte-identical 139s; ^C in /bin/sh;
  `sshd onestart` hang class). Gates: 20+ boots green on both image states
  incl ^C-inside-live-keygen, both artifact conditions, watch6 ×2 no-fault.
- **L2 = NOT a bug:** the "hang" was RSA-2048 host-key generation —
  completes in **494 s / 17.88 G steps** (rc=0) vs KVM reference 2.0 s
  onestart ⇒ **×250–494** interpreted. Mitigation (image-side): pre-seeded
  keys ⇒ `onestart` 0.00 s. Use step counts, not wall, for ratios.
- **Metronome CLOSED as: *"no mechanism identified; every candidate (stale
  gate, crash-retry feed, pre-fix handler defect) is refuted or unsupplied
  by measurement; not reproduced in any later observation with working
  instrumentation."*** (One 4.6 s-period wake series observed once, post-fix,
  in an instrumented starved boot; 67→38 corrected count.) No fix owed.
  **Canary**: forced-keygen topology (`dbg_rk.py`: delete host keys in
  guest + timed `onestart`) + recoverable MTR tags (EXIT/POST/REAP/BEFOREBLK
  at park/post sites; text in the memory note) name or clear any future
  parked-parent wake in ONE boot. Decision: raw MTR prints stay OUT of the
  tree; a sysctl/DTRACE-gated variant would be the upstream shape.

## 13. Commit map (all on `supasmol-wasm`, pushed; `git log` for full texts)

`log --oneline supasmol-wasm` = 112 `wasm:` commits + supporting
(`uvm:` epoch-restart guard `df2a8016eee`, `ps(1)` gdtoa clamp
`ef2534e6799`). Anchors by phase: bring-up `fbad9cf937d`→`9907864dd75`→
`37015b0ed6e`; multi-proc/JSPI/svc `384b6d79ef4`→`5b16b7bf254`→`19615be7c5f`;
i486 core `138b486f3f6`→`e95a0bce197`→`e837d8689ab`→`167e35ed67b`→
`6cc2af5779d`; concurrency `b849d0fd64a`→`709a611d5c6`; pty/tmux
`bdcee9f5208`; NIC `11256230f22`; harness `c5d209c7737` + 2GB `6f690cabde0`;
boot/syscalls `23aeb69d676`→`a5b92001c54`→`698e4e9ea42`; nvim `777b849aaa6`→
`18c8e3d49ab`→`592a577a1d8`; signals/job-control cluster (§7)
`af0bf7748d0`→`59fe553a26d`; speed `e67b8e94ffd`,`55db8e3c6d1`,`3c42fd386ea`;
sigaction fix `5e585ff6126` (later re-landed as `311998c4494`). **Newest cluster
(12-10 → 12-24):** license headers `72c80215caa`, ghost-home files `2a2b28d2167`,
two-host build doc `8b15812615b`; ctty cluster `f4d5dc0cffa` → `02a4feed02c` →
**C1 `d09525bb91b` → C2 `fae92b735ff` → C3 `9c99818767e`** (§17, CLOSED);
harness pump-freeze fix `94ba2cee41f` (HEAD).

## 14. Open / parked / latent (resume menu, roughly by value)

1. **Sync the harness drift** (§3): commit working-copy `browser/index.html`,
   `serve.mjs`, `run.mjs`, `run_boot.mjs`, HOWTO as `wasm/harness:` commits
   (needs user OK; validate by booting all images from the in-tree copy).
2. **Public deploy** (now tool-ised → §18): `wasmrun/publish-smolwasm.sh` is
   written and the browser symlinks are **relative** (the fix for the earlier
   failed uploads). **One re-run on tatooine is pending on the user side** —
   the agent cannot reach that host. relay-OFF first launch + `serve.mjs`
   restart still stand (§8); nginx `/relay` WebSocket upgrade for `?net=1`.
3. **Slice-3 signal convergence** (design, not bug): populate real
   `l_sigactions` + `e_sendsig` in emul_i486 so kernel `issignal/postsig`
   become usable; make nullcons a real tty and retire the `wasm_fg_intr`
   descendant-walk. Prereq for anything wanting stock-NetBSD signal
   semantics (also subsumes the latent below if pursued).
4. **nvim interactive**: DEADLOCKED (not perf) — libuv `--embed` re-init
   after daemonize registers kevent on fd −1 ⇒ ENOENT wedge, UI's 4-byte
   RPC read blocks forever (`nvim_wasm_stall.md` CORRECTION). Fix = real
   kqueue/IPC work. `nvim --headless` all green; don't re-chase via
   scheduler/perf.
5. **Latent, none on fire**: wide-settle ^C killing login shell (retest
   post-`59fe553a26d`); init's extra fd-2 TIOCGPGRP reader (name it if
   cheap); null-console fg-semantics split (harmless for jc); bsdshell
   post-exit `dmesg` → svc 201 noise (cosmetic).
6. **Perf**: trace-JIT demand-gated ONLY (with differential test, §9);
   boot-latency bridge project parked (per-svc histogram first);
   stream root image directly into wasm memory (drop 475 MB JS copy).
7. **CI `ARCH=i386` leg** — owner decision; unblocks reproducible gates.
8. **Metronome canary** — only if a parked WAIT parent wakes again (§12).
9. **Real page tables for the i386 guest (software MMU) — DRAFTED, SHELVED**
   (user: "not now", 2026-12-24). Guest is VA==PA today: one flat `i486_mem`
   per task, `mprotect` a no-op, every page RWX (`emul_i486.c:41`,
   `wasm_i486.c:631`), fork = ~64 MB memcpy (`:121`). Plan: per-task
   **Sv32-style 2-level radix page tables + a TLB**, walked in software (WASM
   has no MMU; the format is internal because iSH-model guests never touch
   their own tables) → enforced R/W/X, **COW fork**, demand-zero, guard pages,
   per-process isolation. Biggest risk: the kernel's guest
   `copyin`/`copyout`/`uiomove` take the identity `kcopy` branch
   (`wasm_i486.c:45`) and must walk once present frames go non-contiguous.
   Full plan: `~/.local/state/maki/plans/eager-brief-ghoul.md`. The wasm
   kernel's OWN `pmap.c` stays VA==PA (impossible to page under WASM); booting
   a full i386 *kernel* (would force real x86 paging) is out of scope.

## 15. Gotchas ledger (things that cost hours; each has a memory note)

**Host/rules**: 4 GB box — fixed 2 GB wasm memory ⇒ ONE boot at a time,
serial, background tasks only (120 s foreground timeout orphans the node
child → ghost ENOMEM/init-fork-loop); sweep `ps -eo pid,rss,etime,args |
grep -E '[r]un\.mjs|[r]un_boot'`; NEVER kill `serve.mjs`; never parallel
probes (OOM-killed the agent session twice); never quote background output
before completion; never `git checkout <old-commit>` to A/B — it clobbers
`compile/WASM/netbsd` that `browser/netbsd` symlinks (rebuild HEAD after);
`git checkout -- file` reverts good uncommitted work too — commit validated
experiments immediately; NEVER `git add -A`.

**Publish/host (§18)**: three hosts — the script RUNS on **tatooine** (has
ingress access), the tree+images live on **smith** (no ingress), the web server
is **ingress**; smith's `/home/imil` is sshfs-mounted at `/home/imil/mnt/smith`
on tatooine. **Absolute symlinks do NOT follow an sshfs mount** — they resolve
against the mounting host's own root and dangle; `browser/` links are RELATIVE
on purpose, never revert them. Inside the `/work` bind the image links look
dangling (`../../../smolBSD` climbs out to `/smolBSD`) but resolve on the host —
don't trust `ls -lL` under `/work` for them. `-L` is rsync/cp's deref flag, NOT
an scp option. `publish-smolwasm.sh` aborts on any missing/dangling file (can't
ship a half site) and only *prints* its staging dir (never auto-deletes).

**Guest scripting**: guest tty truncates command lines > ~110 chars ⇒ one
simple command per send; sentinels must be output-only (`echo R$((6*7))C$?`
⇒ match `R42C`; echoed text causes false positives); tmux repaint + 0x0f
powerline glyphs clobber intermediate lines ⇒ bake value into FINAL marker
line, `elapsed < duration` proves interrupts, never use `yes` (flood);
escape-response leak (`ESC[?1;2;4c`) garbles the NEXT command ⇒ send
Ctrl-U+Enter twice before critical input — rc=127 in probes = suspect stray
bytes first; ksh `set -o` output is column-padded (assert `^emacs\s+on`);
^A in ksh emacs = beginning-of-LINE (`Zecho` error is the PASS signature).

**Signals/tty**: NetBSD SIGSTOP=17/TSTP=18/CONT=19/CHLD=20/WINCH=28; ^Z
needs ≥2.5–3 s settle so the child owns the foreground; `trap '' INT`
changes only the CHILD disposition; SIGCONT resumes even if guest IGN'd it;
masked-pending signals need gate predicates sigmask-filtered or the pump
busy-spins.

**Kernel/interp**: `import_module("host")` attributes required on every host
import declaration (wasm-ld mismatch); `grep -c` exit 1 on zero matches
(build "fails" fine); svc numbers (verified vs `sys/sys/syscall.h`):
`__select50`=417, `__pselect50`=436, `__kevent100`=501, `__wait450`=449,
sigactions 46 (compat_13) / 291 (compat_16) / 340 (`__sigaction_sigtramp`),
timers 235/236/446/447;
`wasm_child_exited_count()` is **per-parent**, not global; flooded debug
logs mangle line prefixes ⇒ timestamps untrustworthy per-line; log
`grep -c 'fault rv='` on the CLEAN kernel first — dumps print even inside
crash-loops.

## 16. Resume checklist

```
1. Read  /work/smoldocs/HANDOFF-wasm.md (this file) — note §17 (ctty saga,
   CLOSED) and §18 (publish topology; one tatooine re-run pending)
2. Read  /work/wasmrun/HOWTO.md
3. git -C /work status (expect clean; HEAD 94ba2cee41f) && \
   stat -c%s /work/sys/arch/wasm/compile/WASM/netbsd   # 2171878
4. ps -eo pid,rss,etime,args | grep -E '[r]un|[s]erve'  # stray nodes?
5. Boot (serial, background): cd /work/wasmrun && \
   node run.mjs /work/sys/arch/wasm/compile/WASM/netbsd <img>.img
   # images live on the HOST at /home/imil/src/smolBSD/images (NOT in the
   # /work bind); stage/mount them where the run can read them
6. Green gates: boot banner + battery (MAKEDEV0 svc49-0 NBAKE-OK×3 ...) ;
   benches: ILDONE=N && 0× 'fault rv='
7. Images/questions -> intercom `userland`; never write *.img; smolsig id
8. Publish (public): on tatooine `cd /home/imil/mnt/smith/src/NetBSD-src/wasmrun
   && ./publish-smolwasm.sh` (§18); NEVER make browser links absolute
9. Commits: `wasm:` / `wasm/harness:` texts, validated-only, file-by-file add
```

## 17. ctty / readpassphrase ssh-prompt saga (12-14 → 12-22) — CLOSED

The browser `ssh`/`ssh-keygen` **hang** (frozen tab, 100 % CPU) was a
controlling-terminal defect, **not** the §12 keygen slowness. In the browser the
console is not a controlling tty the way `readpassphrase(3)` expects, so a
program reading its passphrase off `/dev/tty` / the ctty node mis-resolved its
ctty and spun instead of prompting. Fixed as the **C-series** (ctty driver /
`wasm_i486.c`):

- `f4d5dc0cffa` block the delivered signal during guest handler execution
  (handler re-entrancy — the readline/WCE class).
- `02a4feed02c` deliver tty-posted SIGTSTP so ^Z suspends the console job
  (job-control parity on the null console).
- **C1 `d09525bb91b`** fall back to the console in the ctty driver for procs
  without a ctty.
- **C2 `fae92b735ff`** resolve `/dev/tty` per-process so tmux pane programs
  reach their own pty.
- **C3 `9c99818767e`** downgrade the flush `tcsetattr` on the ctty node so the
  ssh passphrase prompt actually appears (`i486_fd_is_ctl_ctty` + pty-ioctl
  downgrade, `wasm_i486.c` +40/−1) — **the fix that closed the hang**.

**Validation**: `#1097` battery green; **the user's real browser interactive
login over the relay succeeded** (strongest signal in the series); the
`readpassphrase` gate row GREEN on the canonical nbakery image (`6890bdc8…`).
The `userland` peer content-reviewed the commits + run-report and **formally
ACCEPTED C3 — the C-thread is CLOSED** (verdict (b): the two read-open boundary
rows q1a/q1b were un-runnable in the harness for structural reasons — not
pending — one confounded by `cat`→`bat`; C3's own `ssh-keygen -p` row went
GREEN). Kernel artifact = served `#1097` = committed tip, `2 171 878 B`
(`b97d3298…`). Canonical nbakery image was **never written** (boots used
sha-verified scratch copies). **Do not re-touch** the `wasm_i486.c` ctty path
unless reviving C4 (§14).

## 18. Publish to ingress — 3-host topology (new; one re-run pending)

Serve `wasmrun/browser/` publicly at smolbsd.org so `rescue`/`bsdshell`/
`nbakery` boot in a tab. **Three hosts** (memory `smolwasm-publish-topology.md`):
- **tatooine** — the user RUNS the publish here; has ingress access.
- **smith** — holds `/home/imil/src/NetBSD-src` + `/home/imil/src/smolBSD/images`
  (sibling); **no** ingress access. On tatooine, smith's `/home/imil` is
  **sshfs-mounted at `/home/imil/mnt/smith`**.
- **ingress** — public web server; DEST `/home/imil/www/smolbsd/smolwasm/`.

**Bug that broke uploads + fix**: the 5 artifacts (`netbsd`, `rootimg.h`, 3×
`*-i386.img`) are symlinks; they were **absolute** (`-> /home/imil/...`), which
read *through the sshfs mount* resolve against **tatooine's own** `/home/imil/...`
(absent) → dangling → skipped by `cp -L`/`rsync -L`. **All 5 are now RELATIVE**
(`netbsd`/`rootimg.h` → `../../sys/...`; images → `../../../smolBSD/images/...`)
so resolution stays inside the mounted subtree. **Never revert to absolute.**
Inside the `/work` bind the image links look dangling (`../../../smolBSD` climbs
out to `/smolBSD`) but resolve on the host.

**Tool**: `wasmrun/publish-smolwasm.sh` (untracked scratch, mode 755; ask before
committing). No sha checks (content churns); **aborts before transfer** on any
missing/dangling required file (`ALLOW_MISSING=1` overrides); `cp -L` derefs into
a staging dir; rsync-preferred / scp fallback; `mkdir -p` DEST first; **prints
the staging dir on exit and does NOT auto-delete it** (remove it yourself).
Run from tatooine: `cd /home/imil/mnt/smith/src/NetBSD-src/wasmrun &&
./publish-smolwasm.sh`. **Status**: script final; browser links relative &
verified at the host path; **one re-run on tatooine PENDING (user side)**. Then
verify on ingress `ls -lL /home/imil/www/smolbsd/smolwasm/` (netbsd a regular
~2.17 MB file, 3 images, `fonts/`, `rootimg.h`). nginx must upgrade `/relay` to
WebSocket for `?net=1`; index pulls xterm from cdn.jsdelivr.net; ~690 MB total.
Relay-off first-launch decision still stands (§14.2, §8).

*End of handoff. The threads that defined this effort — sigaction copy-out
(fixed, `5e585ff6126`/`311998c4494`), keygen slowness (measured, mitigated),
metronome (closed, no mechanism identified), and the **ctty / readpassphrase
ssh-prompt hang (§17) — CLOSED (C1/C2/C3, user-accepted)** — are recorded with
their final, defensible wording in §12 and §17; do not let a future summary
soften "no mechanism identified" back into a live hypothesis, nor reopen the
ctty saga.*
