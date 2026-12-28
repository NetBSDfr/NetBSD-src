# Improving p9 on NetBSD — the smolBSD story

*Oct 2026 — branch `supasmol` of the NetBSD src tree, shipped through
smolBSD as the `smolbsd` kernel plus the `smolset` userspace overlay.*

---

## 0. Context

NetBSD ships a usable but little-exercised 9p client stack:

| layer | code | role |
|---|---|---|
| transport | `sys/dev/pci/vio9p.c` | virtio-9p (virtqueue) transport driver |
| protocol | `sys/dev/pci/virtio*` | generic virtio core |
| filesystem | `usr.sbin/puffs/mount_9p/` | userspace PUFFS filesystem, 9P2000(.u) dialect |
| wire codec | `nineproto.[ch]` | message encode/decode |

smolBSD runs NetBSD guests under QEMU with a virtio-9p share as a data
channel — and eventually as the root candidate — which put far more
traffic through this stack than typical NetBSD users: pipelined
write streams, 2000-file directories, SIGTERM-driven unmounts at boot
remount, symlinks, and host-owned files with real uids.

Almost everything below was first observed as a hang, panic or wrong
byte in that environment. Upstreaming is on hold (project policy), so
the work ships as: kernel `assets/<arch>/smolbsd` + overlay
`assets/<arch>/smolset.tar.xz` (contains the rebuilt `mount_9p`),
fetched like regular sets by smolBSD (`bmake kernfetch setfetch`).

Reference implementations consulted throughout: the Linux 9p client
(`fs/9p`, `net/9p`), the qemu `virtfs` server (multi-threaded
fsworkers), the OASIS virtio specification, and the 9P2000/9P2000.u/
9P2000.L protocol docs.

---

## 1. Kernel `vio9p`

### 1.1 The big one: no pipelining, and a deterministic 512-byte stall

**Symptom.** Any write stream beyond a couple of kilobytes (tar into
the share, `dd` in 1 MB blocks) stalled forever on the second 512-byte
chunk. Big directories panicked the kernel (`KASSERT` in
`vio9p_read`). One RPC in flight meant throughput ≈ one host round
trip per 512 bytes.

**Cause.** The driver had *one* pair of shared DMA buffers
(`sc_buf_tx/rx`), *one* dmamap pair, and *one* expected tag. The
virtqueue, however, is designed for pipelining: `mount_9p`'s frame
layer happily issues TWRITE tag 35 while RRESPONSE 34 is still in
flight, and qemu's fsworker threads even complete requests
*out of order*. With one shared buffer, a pipelined reply always
clobbers the request still being waited on. A previous attempt to
paper over this ("discard unreplied on write") actually *ate* a
still-wanted reply, producing the stall exactly at NetBSD's
`BUFSIZ = 512` chunk boundary.

**Fix — per-request slot pool (the pipelining rewrite).**
- `VIO9P_NREQ = 8` request slots; per-slot `kmem` buffers and
  per-slot tx/rx dmamaps.
- `sc_slot2pool[]` (sized `vq_num`, init −1) maps virtio
  descriptor-slot → pool slot. The cookie count equals `vq_num` when
  indirect descriptors are used, which is the virtio-defined bound on
  outstanding requests — hence the fixed pool.
- `write()`: block for a free slot (`cv_timedwait_sig`, 1 s; a signal
  returns EAGAIN and the caller dies = natural backpressure), publish
  `itag/inflight` **before** `virtio_enqueue_commit()`.
- `read()`: dequeue FIFO, sync the *dequeued slot's* rx map, and only
  accept the reply if `itag[pool] == rtag && inflight[pool]` —
  unknown replies are discarded and the loop continues (out-of-order
  tolerant). The accepted reply is staged in `sc_stage` and consumed
  in chunks (`buf_rx_len/offset`).
- Timeout = repoll the ring (the ring is the truth, the interrupt is
  a hint); `request_done()` became a pure `cv_broadcast` + `selnotify`
  with no state mutation at all.
- `close()`: clear the pool, `memset` slot2pool back to −1, keep the
  generation-guarded drain (§1.3).

**A gotcha that cost one boot:** clearing `sc_req_inflight[pool]`
*before* the itag comparison makes every reply look stale ("discarded"
→ `server invalid response to Tversion: 0`). Always compute `known`
first, clear after.

**Inspiration.** Linux `fs/9p/virtio.c` (per-request sg lists,
virtqueue cookies as request handles) and the virtio spec's split
virtqueue model; the 8-deep pool mirrors the Linux client's fixed
request array (`p9_req_t pool`) and, at one remove, Plan 9's
`rendezvous`-per-message idiom.

### 1.2 Short replies, slot leaks, and interrupt hygiene

**Symptoms / causes / fixes.**
- A RREAD shorter than the requested chunk returned `EINVAL`: fixed
  to `len = MIN(len, uio_resid)` — a short reply is legal in 9p.
  (Inspiration: Linux `p9_parse_header` tolerance.)
- Failed `virtio_enqueue_reserve()` without `virtio_enqueue_abort()`
  leaked descriptor slots until the ring deadlocked: added the abort.
  (Pure NetBSD virtio-core API discipline.)
- `request_done()` used to set the reply state unconditionally, so
  stale interrupts clobbered fresh requests: now only when state ==
  REQUESTING; a spurious REPLIED with an empty queue returns to
  REQUESTING instead of confusing the waiter.

### 1.3 Stale replies across sessions, and the boot-remount race

**Symptom.** Intermittent boot failure at the rw-root remount:
`server invalid response to Tversion: 0` (answered by a leftover
`R_CLUNK` of the previous session). Also intermittent total hangs.

**Cause.** PUFFS unmount = SIGTERM the server, reap, close. Two races:
1. Replies of the old virtqueue session survived close() and leaked
   into the next mount's Tversion exchange.
2. The kill/reap ordering means `close()` of the old mount can run
   *after* `open()` of the new one — so a naive drain-at-close ate
   the **new** session's first reply.

**Fix.**
- `sc_expect_tag` matching (tag at offset 5 of the 9p header, LE) +
  a bounded drain-at-close (≤10 rounds, `mutex_exit` + `tsleep`
  between rounds).
- **`sc_gen` generation counter**: `open()` bumps it; the old
  `close()` notices the bump and aborts its drain. This is the piece
  that fixed the boot remount.
- `read()`'s wait loop must let the process die: a `cv_timedwait_sig`
  return of ERESTART/EINTR (signal) → return EAGAIN and unwind;
  EWOULDBLOCK (timeout) → keep waiting. An earlier "swallow
  everything" version made mounts unkillable, which deadlocked the
  whole remount path (`close()` never ran → next mount rejected
  EAGAIN "already requesting") — and `MALLOC_OPTIONS=GU` turned it
  into timing roulette, which is why the same test passed and failed
  unpredictably for days.

**Inspiration.** Generation/reset semantics from the virtio spec
(device generations after reset), the drain-on-close pattern found in
NetBSD USB drivers, and PUFFS' own documented SIGTERM-then-reap
unmount contract (Antti Kantee's puffs design notes).

### 1.4 The signed-char bug

The reply buffer is `char *`; reading the tag byte sign-extended
anything ≥ 0x80 (legit tag 0x80 became 0xFF80 = 65408), so fresh
replies were misclassified as stale and discarded. Fixed with
`(unsigned char)` casts. Worth recording because the C rule is
famous and the bug still happened.

### 1.5 Debug knob

`VIO9P_DEBUG` (DLOG) makes the guest roughly 10× slower and logs
~10 MB/min — enabled it once, watched a 512-byte dmesg turn into a
24 KB one, shipped it compiled out.

---

## 2. Userspace `mount_9p`

### 2.1 Lost stat fields (the first bug found)

**Symptom.** `ls -l` through the share showed wrong/zero uid/gid for
host-owned files — stat was "losing" fields through the mount.

**Cause.** Two compounding problems in the 9P2000.u stat codec:
- `n_uid`/`n_gid`/`n_muid` in 9P2000.u are **4-byte numbers**, but a
  constant (`P9PROTO_NUNAME_UNSPECIFIED`) was typed small enough to
  make the parser take a name-only path (and truncate).
- Servers such as qemu with `security_model=none` put *numeric
  strings* ("1000") in the uid/gid *name* fields; mount_9p looked the
  names up in the password database, failed, and substituted nobody.

**Fix.**
- `nineproto.h`: uid types widened to `uint32`.
- `ustr2uid()`/`gstr2gid()`: numeric fallback when the name parses as
  a decimal id.
- `proto_getstat()`/`proto_make_stat()`: prefer the numeric
  `n_uid`/`n_gid` fields when they are ≠ `~0`, names as fallback —
  i.e. exactly the id-mapping policy Linux' client uses.

**Inspiration.** Linux `net/9p/idmap` behaviour and the 9P2000.u
rstat spec (numeric fields introduced precisely because names proved
unmappable across systems).

### 2.2 Symlinks did not exist

**Symptom.** `ln -s` on the share crashed or produced wrong types;
`ls -ld` gave EINVAL; `readlink` returned empty.

**Cause.** 9P2000.u encodes a symlink as a *file* whose mode carries
the `CPERM_SYMLINK` bit and whose target is written to the file;
qemu persists it as the `user.virtfs.symlink.target` xattr. A plain
TREAD of such a file returns **0 bytes**, and the QID `QTLINK` bit
was being ignored, so nothing ever became `VLNK`. 9P2000.u has no
TREADLINK at all.

**Fix.**
- `qid2vattr()`: `QTLINK` → `VLNK` (also fixes `ls -ld` and
  `stat -f %T`).
- `symlink()`: Tcreate with `perm | CPERM_SYMLINK`, Twrite the
  target, clunk, walk — mirroring Linux `v9fs_vfs_symlink` for dotu
  sessions byte for byte.
- `readlink()`: plain TREAD first; when it yields nothing, send the
  **9P2000.L `TREADLINK(72)`/`RREADLINK(73)`** — qemu answers those
  even on a `.u` negotiated session, as does a modern Linux server.

**Inspiration.** Linux `fs/9p` dotu symlink path; the 9P2000.L spec
(`Rreadlink`); qemu's `virtfs` local backend for the xattr detail.

### 2.3 Stale attribute mirror (truncation, bad APPEND)

**Symptom.** After `write`, `cat` showed an older, shorter file;
`>>` appends landed at a stale offset; `chmod` didn't stick to the
next `stat` unless remounted.

**Cause.** The puffs kernel keeps **no attribute cache** unless
`PUFFS_KFLAG_CACHE_FS_TTL` is set, so every `VOP_GETATTR` reaches the
filesystem — and the filesystem answered from its own stale mirror
(`pn_va`): the write path never updated `va_size/va_bytes` (reads are
bounded by the mirror), so PUFFS_IO_APPEND wrote at the old size and
subsequent reads truncated at it.

**Fix.** `write()` now updates the mirror (`va_size`, `va_bytes`);
`setattr()` refreshes the mirror with a `do_getattr()` after TWSTAT.
(An attr-cache TTL was *not* enabled: freshness beats speed for a
network fs whose server may change files under us.)

**Inspiration.** Linux' client-side revalidation on every `-EIO`-free
operation plus `cache=` mount option semantics; puffs man-page
documenting `PUFFS_KFLAG_CACHE_FS_TTL` as explicitly opt-in.

### 2.4 Errors were all "Protocol error"

**Symptom.** ENOENT, EACCES, ENOTEMPTY … every server-side failure
surfaced to the guest as `Protocol error` (EPROTO).

**Cause.** `Rerror` with a *string* (9P2000.u/2012 style) was mapped
wholesale to EPROTO.

**Fix.** An error-string → `errno` table covering the spellings both
Linux and NetBSD servers emit (case-insensitive prefix match), plus a
leak fix for the Rerror payload. `open(2)` on a missing file now
returns ENOENT.

**Inspiration.** Linux `net/9p/protocol.c::v9fs_errno_from_errstr()`
(plus a NetBSD strerror list for the local-server case).

### 2.5 Hardening and style

- `puffs_pn_new()` failures and the `makep9pnode` abort replaced by
  proper `err(1,)` diagnostics (a silent-death crash was ultimately a
  NULL `pni_vtype` deref via `puffs_newinfo_setvtype()` in the symlink
  op — found by removing the abort).
- Frame-buffer recycling only where a `p9pbuf` is reused (fresh
  `p9pbuf_makeout()` output buffers already start at the right
  offset).
- KNF audit of all touched files (80 columns, canonical comment
  forms, file-local label style).

---

## 3. How it was tested

A guest test loop (`service/p9test`, untracked dev service) boots a
smolBSD image whose boot-time mount_9p is swapped for the candidate,
remounts, and runs `test.sh` through the share itself:

- `stat` of a host-owned file (`0750`, uid/gid 1000) → §2.1
- host→guest and guest→host `ln -s` / `readlink` → §2.2
- host *appends during the run*, guest must see it → §2.3 mirror
- 2000-file directory `ls` → §1.1 (the old KASSERT panic)
- 10× `umount`/`mount` loop → §1.3 (close/open races)
- guest `dd` + tar into the share → §1.1 (pipelining)

Reports are written back over the 9p share; the VM auto-halts; serial
logs on the host. Runs 15→20 tracked the progression: first
ever `test.sh` completion (run "dbg", pipelining), KNF build green
(run16), VM-built binary shipped via smolset (run19), host-toolchain
build shipped via smolset (run20) — all green including 10/10
remounts.

**Visible effects today** (published kernel + smolset):

```sh
time dd if=/dev/zero bs=1m count=128 of=/mnt/t bs=1m  # was: stall
( dd ... f1 & dd ... f2 & ls -lR /mnt )               # concurrent OK
mkdir /mnt/bigdir; seq 2000 | (cd /mnt/bigdir && xargs touch)
ls -l /mnt/bigdir | tail -1                           # was: KASSERT panic
cat /mnt/nope                                         # was: Protocol error
stat -f 'uid=%u gid=%g perm=%p' /mnt/hostfile         # was: wrong fields
```

**Failure visibility on this rig** (measured 2026-12-27, qemu 11.0.2
`-fsdev local,security_model=none`): the fsdev pins the export *root*
by descriptor — renaming the top directory away (or rmdir'ing it, the
fd keeps it alive) is permanently invisible to the live mount. Every
path *below* the root, however, is resolved per operation: chmod 000
on the export root makes creates and reads fail instantly with
EACCES-class errors, zero hangs, automatic recovery on restore. So
fault injection must target below-root identity (subdir mv, chmod) —
or kill the server process, which `-fsdev local` cannot do since the
fsdev lives inside qemu; genuine server-death semantics are TCP-lane
only. Records (all verdict=PASS, smolBSD rig logs):
`safety-fi-mv-20261227-1117` (silent — root pinned by dirfd, the change
detector), `-fi-chmod-1124` (fast EACCES below root, auto-recover),
`-fi-subdir-read-1133` and `-fi-subdir-write-1137` (visible and
*localized* in both directions: the read-fault row left the writer
60/60 clean, the write-fault row left the reader 17/17 correct-hash,
every recorded-good file re-hashed intact after restore). Zero data
loss, zero hangs, zero daemon deaths across the whole series — the
shipped stack's (mount_9p 23cf65bd, kernel #59) honest-failure behavior
is clean. Row contracts and the TCP fault server (`fuzz/rows.md` +
`fuzz/fuzzsrv.py`, currently /tmp/intercom/p9-verify scratch, to be
versioned with the suite's results).

---

## 4. Shipping (how the fixes reach a guest)

- **Producer** (`supasmol`): `./mksmolset.sh <arch>` builds only the
  binaries listed in `diverges/<arch>.list` (currently
  `usr.sbin/puffs/mount_9p`) with `nbmake`, installs into the
  bootstrap DESTDIR, and tars the result → `obj/smolset.<arch>.tar.xz`.
- **Publish site**: `assets/{amd64,i386,aarch64}/` holds `smolbsd` (kernel,
  renamed — it carries more than upstream now), its `smolbsd.sha256`,
  and `smolset.tar.xz`.
- **Consumer** (smolBSD): `kernfetch` validates kernel + sha256;
  `setfetch` resolves each set from KDIST → NetBSD daily → local, and
  `smolset.tar.xz` is extracted **last** so it overrides the stock
  `mount_9p`. Images therefore ship the fixed stack with no other
  deviation from stock NetBSD sets.
- GitHub Actions builds base+rescue images per arch on every push and
  publishes them; the whole fetch path (kernel, sha, smolset) is
  exercised by that pipeline.

## 5. Deliberately not done

- No 9P2000.L dialect negotiation beyond TREADLINK (no .L walk
  variants, xattrs, locks).
- No direct `P9DIRREAD`-style bulk readdir (the .u TREADDIR chunking
  through the slot pool is fast enough for now).
- Upstreaming parked: the work rides in smolBSD until the NetBSD
  community has appetite for it.

---

## 6. Performance: caching, a fatter pipe, and what fell out

The correctness work made 9p *usable*; a file-heavy workload still
paid full protocol cost per operation. A `stat` of every file in a
2000-file directory meant 2000 × (WALK + STAT + CLUNK) round trips,
each one an interrupt — with zero caching, even `ls` twice in one
second did twice the work. Two levers, both shipped this round.

**Status (2026-12-28):** both levers described in §6.1–6.2 are
**landed** again, on top of the blocker fix that forced the first
revert: msize 16 K → 64 K paired across kernel+client
(`ee259f33753`), and the attribute/name TTL cache re-landed as
`-o ttl=N` (`6d306d92c38`, namecache now default-on, `-C` retired).
The 2026-12-27 revert of the old round (`fffb8361bf7`) had fired the
reclaim assert with readdir dir-fids open; `de0a74e3a04` clunks
surviving dirfids instead of asserting. Fresh rig-verified numbers
are in §6.5; the §6.4 table and its status note stand as the
historical record of the first caching era.

### 6.1 Attribute caching with a TTL (decision reversal; re-landed 2026-12-28, see §6.5)

§5 used to say "no attr caching (staleness > speed)". That was right
when there was nothing to tune; there now is. mount_9p sets
`PUFFS_KFLAG_CACHE_FS_TTL` with a 1-second default (`-o ttl=N`,
`ttl=0` restores the old no-cache behaviour). The kernel puffs layer
keeps attributes fresh for TTL seconds; the daemon still mirrors
writes, so self-invalidation is unchanged. Worst case staleness for
host-side changes is now bounded and *chosen*: 1 second, by default,
down from "forever, in the old mirror code" and up from "nothing".
(The re-land dropped the A3-era stats/SIGINFO machinery and its
mount-time print; the mount takes the TTL from `-o ttl=N` silently.)

### 6.2 msize 16 KB → 128 KB (re-landed at 64 KB, `ee259f33753`; the client also min-caps the server's echoed msize — validate-counts patch)

`P9P_DEFREQLEN` (client) and `VIO9P_MAX_REQLEN` (kernel) move
together: one 128 KB READ replaces eight 16 KB ones. The kernel pool
grows to 8 slots × 2 × 128 KB ≈ 2 MB. QEMU's server performs no
msize capping (it rejects only < 8192 and the transport limit is
~4 MB), and the client adopts whatever the server echoes at
TVERSION, so a stingier server just gets a smaller pipe. The real
win is bulk data; the microbench below barely notices, being
latency-bound.

What actually landed is **64 KB, not 128**: the kernel is the wall
(uio cap, ring DMA, `VIO9P_NREQ` slots), so `VIO9P_MAX_REQLEN` and
`P9P_DEFREQLEN` moved 16 K → 64 K together, their comment pinning
them as a must-match pair. The pool stays 8 × 2 × 64 KB ≈ 1 MB.

### 6.3 The bug hunt: three fixes found via stalls

Shipping this required debugging two reproducible guest hangs, which
turned out to be three separate bugs:

1. **Wrong TREADLINK opcode (the real one).** mount_9p sent 9P2000.L
   readlink as type 72. In the Linux extension enum **72 is
   `Tmkdir`** — readlink is **22**. QEMU tried to decode the
   fid-only payload as a mkdir, failed, and called
   `virtio_error()` — which marks the entire device *broken*
   permanently; from then on the queue was ignored and the guest
   wedged at its first symlink. One line in `nineproto.h` (22/23).
2. **Level-interrupt livelock.** QEMU drives the virtio-mmio line
   change-only; a lost deassert left the ioapic pin latched asserted
   while the device ISR read 0, and the IST_LEVEL stub re-EOI'd at
   ~50 k/s, starving softints. virtio-mmio is spec'd edge-triggered
   (`pic=off` microvm notwithstanding): `intr_establish` now uses
   `IST_EDGE`.
3. **Lost doorbells.** With an ioeventfd doorbell and a host that
   coalesces unchanged levels, a kick or a completion signal can
   vanish silently. The read path re-kicks the queue when its 1 s
   wait expires with requests in flight (`virtio_kick_vq()`, new
   core helper; idempotent, cheap, never observed firing in healthy
   runs — insurance, not a crutch).

### 6.4 Numbers (p9test microvm, KVM, host fsdev; before → after)

`before`: stock pipelined stack, no cache, msize=16384.
`after`: TTL=1 s cache, msize=131072. Same bench.sh through the
same share; wall seconds, lower is better:

| bench (files)            | before | after |
|--------------------------|--------|-------|
| stat_glob (2000 stats)   |  1.32  | 0.54  |
| cat_small (2000 r/w/c)   |  2.30  | 1.78  |
| ls_cold (2000, first)    |  0.57  | 0.56  |
| ls_warm (2000, second)   |  0.70  | 0.10  |
| write500 (create)        |  0.65  | 0.69  |
| unlink500                |  0.67  | 0.43  |
| cat_8k (200 × 8 KB)      |  0.27  | 0.25  |
| dd_1m (1 MB read)        |  0.03  | 0.03  |

The cache is the headline: repeated metadata traffic gets 2.4–7×
(`ls` warm is nearly free); writes are untouched (uncached on
purpose); cold passes are unchanged, as they must be. msize is
invisible at this scale — every bench number is round-trip
latency, and QEMU's fsdev is a local directory — but it is the
lever for bulk payloads, which is what real file syncing does.

**Status note (2026-12-27):** every number in this section was
measured with the attr-cache stack (`fedcb2a8286`), which was
reverted two days later (`fffb8361bf7`) and exists in no shipped
binary; warm passes now cost the same as cold. The current
baselines are the `perf-baseline{,2}-20261227` runs: stat ≈1.3 ms/op
(±10%), single-thread ceiling ≈880 stat-ops/s, parallel metadata
−18–20% (one daemon, confirmed twice), bulk write 28.6 MB/s vs
tmpfs 114 / ffs 200 (bulk figures since superseded — see §6.5). The table stays as a record of what client-side
attr caching bought — keep it in mind for the A3 re-design.

A whole `test.sh` (all of §3) now finishes in ~50 s of guest time,
down from a run that used to take minutes before caching existed
(also a caching-era figure).

### 6.5 Consolidated baselines (2026-12-28, current stack)

Rig identity behind these numbers: kernel SMOL #46 (`fb609bb716d9`)
in image `08d0443226e4` — whose `/usr/sbin/mount_9p` is **still the
shipped pre-64K `23cf65bd`** (a new-client image re-bake is an open
shipping step); every newer client was /tmp-staged behind an md5
gate in-guest, so the measurements below are valid. All records
under `maki/p9-probe/`.

A/B same-boot, TTL=1 + 64K client (`dc67635c`) vs shipped no-cache
16K (`23cf65bd`) — `perf-ttl-20261228-1034.summary.txt`,
`perf-ttlvaru-20261228-1041.raw.txt`:

| bench                  | no-cache 16K | TTL 1 + 64K | ratio  |
|------------------------|--------------|-------------|--------|
| ls_warm (500 files)    |     2.45 s   |    0.26 s   | 9.4×   |
| ls_cold (500 files)    |     2.11 s   |    0.84 s   | 2.5×   |
| stat_par (500, parallel) |     8.83 s   |    0.03 s   | penalty gone |
| cat_small (per op)     |    1.69 ms   |   0.82 ms   | 2.1×   |
| unlink500              |     2.48 s   |    1.72 s   | 1.4×   |
| varu hot stat (per op) |     1.0 ms   |    0.6 ms   | 1.7×   |
| write500               |          —   |     parity  | writes stay uncached |

Cite-with-care, from the same runs: same-binary COLD control pairs
agree within 10 ms — cache-neutrality proof only, never as a per-op
roundtrip cost (they are fork/exec dominated); `stat_glob` under
TTL is warm-contaminated and is not cited per-op. The varu 1.7× is
a hot-loop figure, not a structural win.

Bulk data — final, independent-clock verified (same-boot A/B
`ab-bulk-20261228-1223`, host size-polling `bulkdrain-poll-*`, cold
read `coldread-20261228-1232`; kernel `fb609bb716d9`, client
`6d306d92c38` + write-continuation):

| 8 MiB (dd bs=65536 count=128 && sync) |                              |
|---------------------------------------|------------------------------|
| shipped 16 K client                   | ~95 MB/s (host t100 0.120 s) |
| 64 K client                           | ~145–191 MB/s (host t100 0.072 s) |
| **msize64k win**                      | **1.67×** (host clock)       |
| cold 8 MiB read, 64 K client          | **186.4 MB/s**               |
| controls (same boot)                  | ffs 364.7 · tmpfs 599.2 MB/s |

The pipe now carries roughly 45% of ffs on writes and the same
magnitude on cold reads. The method history of these cells is on
record because every intermediate verdict was wrong:

1. perf-64k's 40.0 MB/s (and §6.4's 28.6) came from an un-auditable
   timing variant — retired, do not re-cite.
2. dd+sync's fast (~0.05 s) numbers were then "disqualified as
   page-cache copies" — refuted by the host-clock poller: the export
   file reached full size *before* dd returned (74.5 ms), sync waits
   for the drain, the fast numbers were real.
3. the first "cold" reads were warm: `iflag=direct` passes a
   capability gate yet is silently IGNORED on 9p mounts
   (direct-on-warm == warm == 8.4 GB/s), and a guest-written file is
   never re-read from the server at all (srvlog: 0 Tread frames).
   Cold reads require a host-seeded file the guest never opened.
   All read figures from `#3250267f0`-era runs, including one
   briefly-proud "190.6 MB/s cold read", are retracted.

Standard methods from here: writes = dd+sync with a host-poller spot
check; cold reads = host-seeded files only; capability gates always
pair with a behavior test.

Structural ceiling that caching does not remove: one daemon,
≈870 metadata ops/s, 1.1–1.5 ms RTT floor; parallel metadata was
0.81× serial pre-cache (lever 3, multi-threaded daemon, parked by
decision).

---

## 7. Server death at root-on-9p (the B5b campaign)

root-on-9p means a userspace puffs server (`mount_9p`) serves `/`.
The hostile test: while two p9 sessions are up (A on `/mnts`, B on
`/mnt9p`, which becomes `/` after pivot), `kill` server A. Family
symptom, +1.0–1.1 s later: every userland process frozen (baseline)
or an alive-but-dead console drowning in `Process (pid 1) got sig 11`
(tens of thousands of lines). Root-caused with ten probe kernels
(`DIAGUNMOUNT` scaffolding, deliberately never committed) and one
userland signal-tracer build; every claim below has a boot record.

### 7.1 The server's executable must not live on any served mount

**Symptom.** Killing A kills B ~1.05 s later — not from I/O on a dead
transport, but a fatal signal (SIGSEGV, or SIGILL when only the
binary's *layout* changed) landing exactly on the next serviced
request. A SIGSEGV handler inside the traced binary printed zero
bytes: it died fetching its own first instruction.

**Cause.** B's text pages were demand-paged *through A's mount*
(B was exec'd from `/mnts/sbin/mount_9p`). When A dies, `/mnts` is
force-unmounted; pages of B's binary not yet resident become
unpageable forever. B keeps serving from resident code until the
first *cold* code path runs (the sleep-exit servicing was the
reproducible trigger), the fetch fails, and the signal is posted at
userret. SEGV vs ILL is which fault shape the dead object produces
(fault vs garbage-filled fetch) — hence layout-dependence.

**Fix.** Placement: the server binary — and everything it or init
execs after the pivot — comes from the RAM disk, never from a served
export. Boot-verified: after kill-A, B idles `kqueue`-serving, init
runs its degradation path to completion, zero signals, the boot log
is 1.2k lines instead of 500k. Optional belt: `mlockall` in
mount_9p. (Generalised: a filesystem's servant must not be a client
of the filesystem's own liveness chain.)

### 7.2 `coredump()` self-LOOKUP — the actual deadlock

**Symptom.** With the server's cwd on its own mount, B's death does
not kill B, it *hangs* B: exactly one LOOKUP (optype 0) sits enqueued
on the dead server's own `touser` queue; nothing can ever serve it.
The probe chain: `vn_open → namei → namei_tryemulroot → lookup_once →
VOP_LOOKUP → puffs_vnop_lookup`, deeper frames `coredump+0x363 ←
sigexit ← postsig ← lwp_userret`.

**Cause.** The fatal signal's default action is terminate-with-core:
`sigexit → coredump()` opens the core file. The default name,
`kern.defcorename = "%n.core"`, is a **relative** path — resolved
against the process cwd, which for a daemonised puffs server is
exactly the export it serves (`puffs_daemon(pu, 1, 1)` keeps the
inherited cwd). The LOOKUP enters the server's own message queue
while the server is inside the call. Deadlock, and every other user
process chains behind it.

**Fix.** Don't die (7.1). Independently: keep server cwd off its own
mount, disable the dump (`ulimit -c 0`) or pin `kern.defcorename` to
an absolute path on a local fs. Kernel hardening worth upstreaming:
a self-call guard in `puffs_msg_enqueue` returning `EDEADLK` when the
request targets the calling server's mount.

### 7.3 Live-root autounmount → init livelock

**Symptom.** With cwd off-export (7.2 evaded), B exits "cleanly"
and the machine becomes catatonic: `dounmount: enter /` completes,
then init SIGSEGVs forever at ~10 k lines/s, never reaching `exit1`
(zero hits at the exit1-entry probe).

**Cause.** B's `exit1` fd-teardown drops the last references to the
mount B served; the kernel autounmounts the **live root** (the
unmount machinery itself is innocent — completes under
DIAGNOSTIC+LOCKDEBUG with every step traced). init's own text and
script pages live on that mount; every re-fault faults. The
DIAGNOSTIC-only `pid <= 1` guard in `postsig` *swallows* init's
SIGSEGVs, converting a panic into an infinite livelock.

**Fix.** Unreachable once servers don't die; the structural fix is
kernel policy (autounmount should not rip out a mounted-on root
during ordinary process teardown) and ultimately an in-kernel p9
client, which deletes the whole server-at-root class.

### 7.4 Honest scope

Placement (7.1) covers the auxiliary-server-loss class verified on
the rig. It does **not** cover the product threat that matters more:
the host cutting B's own backend (`vio9p0` dies) — B gets EIO on its
transport, exits via the framev error path, and 7.3 reopens. That
scenario belongs to the kernel policy item above and to the in-kernel
p9 client. Belts considered but not mandatory: `mlockall`, absolute
`kern.defcorename`, `ulimit -c 0` for servers, puffs `EDEADLK`
self-guard.
