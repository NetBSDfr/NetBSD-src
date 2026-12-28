# Upstream notes draft — smolBSD p9 campaign (2026-12-26/28)

Submission vehicles TBD (gnats / tech-kern); each item needs maintainer
review before sending. Repros all on amd64 microvm + DIAGNOSTIC kernel.
Status (2026-12-28): all fork-side fixes are shipped and published
(see `p9-handoff.md`); the items below are the remaining UPSTREAM
candidates — nothing here blocks the fork.

## 1. virtio: enqueue_prep KASSERT fires from viocon0's own attach
- `sys/dev/pci/virtio.c:1071` `virtio_enqueue_prep()` KASSERTs when a
  driver enqueues before its attach finished; **viocon(4)** enqueues
  the console banner burst while still inside `viocon_attach()`
  (device state 0, ~1025 calls at boot t=1.0028 on a stock SMOL-ish
  config with DIAGNOSTIC).
- Effect: any DIAGNOSTIC kernel with virtio console panics at boot —
  i.e. `virtio + DIAGNOSTIC + viocon` is unbootable. Our diag kernels
  work around it with printf-continue (fork-local), which is not
  upstreamable.
- Discussion points: is the KASSERT's invariant (no I/O before
  attach-complete) correct for console devices, which must print
  during boot by definition? Candidate shapes: exempt CONSDEV, or
  defer/eagerly queue early output, or establish vqs earlier so the
  invariant holds honestly.
- Evidence: full panic traces in rig records (p9-probe dir),
  reproducible on every boot since 11.1_STABLE branch point.

## 2. vfs_mount(): VFS_START failure leaks half-born mount
- `sys/kern/vfs_mount.c` (~line 908 era code): when `VFS_START()`
  fails, the mount is left on the mountlist with the caller's
  reference dropped — a `struct mount` that is `MNT_ACTIVE`-adjacent
  but never got start-completion; subsequent unmount/reboot walks it.
- Found as `VFS_START`-leak note during the puffs teardown audit;
  low frequency (needs failing start), but the fix shape is a
  straight unwind (`vfs_destroy`-style path) on the error leg.
- Needs: re-verify against current file before filing (fork drift —
  our tree is netbsd-11-era; line numbers quoted from
  `NetBSD-src/sys/kern/vfs_mount.c`).

## 3. puffs: self-call guard — return EDEADLK instead of self-deadlock
- Class: a puffs server whose cwd (or any kernel-side open anchored
  there) sits on the mount it serves, takes a fatal signal →
  `sigexit → coredump()` resolves the default core name —
  `kern.defcorename` = `"%n.core"` is a **relative** path →
  `vn_open → … → puffs_vnop_lookup` enqueues a LOOKUP on the
  **server's own** touser queue from inside the server's lwp. Nobody
  can serve it. Server, and then the whole machine, deadlocks.
- Repro (proven by probes; chain `vn_open → namei → namei_tryemulroot
  → lookup_once → VOP_LOOKUP → puffs_vnop_lookup`, caller frames
  `coredump+0x363 ← sigexit ← postsig ← lwp_userret`).
- Guard sketch: in `puffs_msg_enqueue()`, detect
  `curlwp->l_proc->p_pid == pmp->pmp_args->pmount_pid`-style owner
  (in our fork: mntpid == serving pid because detach forks BEFORE
  puffs_mount) and the queue is WANTREPLY → return EDEADLK instead of
  enqueuing. Discussion points: exact key (lwp vs pid vs putter
  identity), which optypes must be exempt (SYS_* control ops),
  whether `puffs_daemon` should just always chdir("/") (the simplest
  class-killer upstream might prefer).
- Also worth a line upstream: making `defcorename` absolute
  ("/cores/%n.core" + create dir?) would have downgraded this whole
  class to a failed dump.

## 4. puffs: FS_TTL node expiry can drop dirty writeback residue

- Symptom class (found via the mount_9p protocol fuzz suite's
  short-write row after PUFFS_KFLAG_CACHE_FS_TTL was enabled): a write
  that fails partway leaves dirty pages behind on purpose —
  `puffs_vnop_strategy()` maps a short write to `ERROUT(EIO)` and
  genfs_putpages keeps the remainder dirty. Without a cache TTL this
  self-heals: the vnode just goes on the freelist at inactive and the
  cleaner/syncer retries writeback until it converges (observed: the
  server file eventually completes).
- With FS_TTL, `puffs_vnop_inactive()` queues `PUFFS_SOPREQ_EXPIRE`
  (or recycles immediately) and `puffsop_expire()` vrele()s the vnode
  to reclaim — with the unwritten tail still dirty on the uobj. The
  generic reclaim path drops it. Result: a failing write whose tail
  was *going* to converge becomes permanently truncated, although the
  application did get its EIO. The window is (error, expiry].
- Discussion points: skip expiry-reclaim while the uobj has dirty
  pages (cheap: requeue later); or PUTPAGES PGO_SYNCIO before vrele
  (but that can block the sop thread behind a wedged server — worse);
  or make `PNODE_SOPEXP` respect `uobj` write-in-flight. Any of the
  three closes the class.
- Fork-local mitigation shipped in `mount_9p`: the daemon continues
  short R_WRITEs itself while the server makes progress (bounded), so
  the write converges inside one VOP and no dirty residue exists to
  race. The kernel hazard is generic to all TTL puffs filesystems, so
  the kernel-side fix is the one worth upstreaming.

## 5. legacy 9P client: Tread counts above negotiated msize (historical)

- Wire evidence from the rig (pf-maxreq rows, 2026-12-27/28): the
  pre-SMOL client issued `Tread count=65536` over a session whose
  negotiated msize was 16384, i.e. request sizes were picked from
  its own buffers, not from the negotiated limit. QEMU tolerated it
  (responds capped at its own msize), but a strict server may treat
  it as a protocol violation. Worth checking whether the lineage
  survives in current clients; our fork's client now caps requests
  at min(msize - headers) and validates responses against the same.

## 6. RESOLVED NON-FINDING (2026-12-28): "sync returns before writeback" — refuted

- Suspicion arose because `dd 8MB && sync` returns in ~0.05 s on the fsdev
  lane while an older method had suggested the wire needs ~0.2 s.
- Refuted with an independent host clock (bulkdrain-poll-20261228-1214
  hostlogs): the export file goes 0 -> full 8388608 B in 74.5 ms, three
  partial samples then stable, identical curve for a warm overwrite; guest
  dd returns at 0.052 s (tight delta +0.013..+0.019 s). The data had
  landed when sync returned. On the TCP lane, write+sync is synchronous
  too (guest 0.71 s == server drain span 0.707 s, bulkdrain-20261228-1205).
- Real explanation: the fast numbers were real — fsdev-lane bulk write is
  ~161 MB/s (8 MB in-process through an 8-slot pipelined virtqueue). The
  slow 40 MB/s figure came from an un-auditable older method and has been
  retired. Nothing to report upstream; retained here as a methodology
  caution (measure drains with an independent clock, never trust a
  single-ended timer).

## Context paragraph (shared)
All findings from a root-on-9p (puffs `mount_9p`) campaign on smolBSD
microvms; full symptom/cause/fix writeup lives in
`NetBSD-src/smoldocs/p9_improvement_smolBSD.md` §7. Userland-side
fixes already shipped fork-local (server placement off served mounts,
verified by kill-a-server boots).
