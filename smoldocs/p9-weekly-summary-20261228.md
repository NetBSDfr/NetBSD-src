# 9p on smolBSD — one week of progress (2026-12-21 .. 2026-12-28)

Summary companion to the full narrative (`p9_improvement_smolBSD.md`)
and the fuzz suite (`p9-fuzz/`). All numbers rig-measured
(qemu microvm + host fsdev / fuzzsrv TCP lane), records under
`smolBSD/maki/p9-probe/`. Superseded figures are listed as superseded,
not quietly dropped.

## Where we started (Monday baseline)

Shipped stack: stock `vio9p` kernel driver + stock `mount_9p`, msize
16 K, zero caching, no symlink support on the wire paths we exercised,
every server error surfacing as "Protocol error". Known-bad behaviors:
bulk transfers hit a deterministic 512-byte stall (no request
pipelining), the whole guest could wedge from one wrong opcode
(QEMU marks a virtio device *broken* permanently), server death could
hang the guest, and protocol-malicious replies could overrun kernel
buffers or silently truncate files.

## Benchmarks, before -> after

Metadata (500-file benches, same-boot A/B, shipped no-cache 16 K
client vs current TTL+64 K stack — `perf-ttl-20261228-1034`):

| bench                     | before    | after     | win  |
|---------------------------|-----------|-----------|------|
| ls_warm (2nd pass)        | 2.45 s    | 0.26 s    | 9.4x |
| ls_cold (first pass)      | 2.11 s    | 0.84 s    | 2.5x |
| stat_par (500, parallel)  | 8.83 s    | 0.03 s    | penalty eliminated |
| cat_small (per op)        | 1.69 ms   | 0.82 ms   | 2.1x |
| unlink500                 | 2.48 s    | 1.72 s    | 1.4x |
| varu hot stat (per op)    | 1.0 ms    | 0.6 ms    | 1.7x |
| write500 (create)         | —         | parity    | writes deliberately uncached |

Bulk data (8 MiB, same-boot A/B, guest dd self-report corroborated
by an independent host-side size poller — `ab-bulk-20261228-1223`,
`bulkdrain-poll-*`, `coldread-20261228-1232`):

| bench (8 MiB)             | before       | after              | win |
|---------------------------|--------------|--------------------|-----|
| bulk write (dd+sync)      | ~95 MB/s (16K)| ~145-191 MB/s (64K)| **1.67x** (host clock: 0.120 s -> 0.072 s) |
| bulk cold read            | unmeasurable (method bug) | **186.4 MB/s** | first honest figure |
| controls                  | —            | ffs 364.7 / tmpfs 599.2 MB/s | pipe now ~45% of ffs |

Staleness contract (user-signed-off): host-side changes become visible
within `-o ttl=N` seconds (default **1**); changes through the mount
invalidate immediately; `ttl=0` restores exact no-cache behavior.

Structural floor unchanged: one daemon, ~870 metadata ops/s, 1.1-1.5 ms
RTT (multi-threaded daemon parked by decision).

## Correctness & safety work (all runtime-verified on the rig)

Kernel `vio9p` (earlier this week):
- request pipelining + 512-byte stall fix (`§1.1`), short-reply and
  slot-leak handling, stale-reply/boot-remount race, signed-char bug,
  stalled-server request reaper + Rlerror decode (`2b1d6e2fc5c`),
  serve reads without a prior open (`43f36b84382`).
- livelock/doorbell hunt: 9P2000.L readlink opcode was 72 (= Tmkdir!)
  and permanently broke the qemu device -> 22/23; IST_EDGE for
  virtio-mmio; doorbell coalescing fix (`§6.3`).

Userspace `mount_9p`:
- lost stat fields, symlinks, stale attribute mirror (truncation,
  APPEND), real error codes instead of blanket EPROTO (`§2`).
- protocol hardening (`8b7f7db6238`): server-supplied counts validated
  before use, frame sizes bounded (EPROTO on absurd), client min-caps
  server's msize echo, readdir record guard, getstat leak fix.
  14/14 fuzz rows + 6 failure-injection rows green; hostile-server
  gold contrasts show hangs/OOMs became bounded errors.
- server-death campaign (`078d7020b86`, `e4d5bb7a9fe`): daemon
  placement off served mounts (the real fix), coredump self-LOOKUP
  deadlock, autounmount livelock, mlockall belt.
- perf round (today): msize 16K->64K paired with the kernel
  (`ee259f33753`), attribute/name cache TTLs (`6d306d92c38`),
  short-R_WRITE continuation preventing lost dirty tails under the
  TTL (`05969c5f62c`).

## Method honesty (what the numbers are worth)

Three measurement verdicts this week were later refuted and are
recorded as such in `§6.5`: the 40.0/28.6 MB/s bulk figures
(un-auditable timing, retired), a "page-cache artifact" call on
dd+sync (refuted by host-clock polling: sync genuinely waits), and
"cold" reads that were warm (`iflag=direct` passes its capability
gate yet is silently ignored on 9p mounts; cold reads require
host-seeded files). Suite rules updated so each bug class is caught
once, not repeatedly.

## Shipping status

- **Kernels published** (2026-12-28 ~15:15 UTC), site digests matching
  the locally verified build objects exactly: amd64 `smolbsd` =
  SMOL #51 (`ed772119…`), amd64 `smolbsdx` (`b8bd541a…`), i386
  `smolbsd` (`1fc9efb8…`); aarch64 kernel deliberately unchanged.
  A standard unmodified image build now passes the kernel+sidecar
  validation (kernfetch), closing the release mismatch.
- Client: amd64 `smolset.tar.xz` republished (site tar `dfb6d7fb…`,
  packaged `mount_9p` md5 `bc3d07b2…`). The publish flow rebuilds the
  set via `mksmolset.sh`; `bc3d07b2` is proven equivalent to the
  previously verified `090df951` (same compiler, byte-identical
  normalized disassembly; only embedded `__FILE__` path forms
  differ), and becomes the shipped-client baseline.
- Final gate on a freshly built production image (true pre-boot hash
  `bb1c2868…`, subject hashes taken before the writer is quiesced are
  meaningless — image md5 is boot-unstable): installed client
  `bc3d07b2` by direct in-image probe, production lane auto-mounted
  at boot, read/write smoke verified on both ends, guest
  `uname -a` `(SMOL) #51` (`finalgate-fg-20261228-1530.raw.txt`).
- aarch64 set republished 15:41 UTC (`mount_9p` md5 `da5893d2…`,
  TTL era): the earlier stale publish traced to the hand-built
  `wsfb_drv.so` list entry (present in the list but in no shipped
  tar) aborting the set build before the tar was written, so the
  publish script re-uploaded whatever tar `obj/` held; the entry is
  now commented with a hazard note, and the manual `wsfb_drv.so`
  build remains open backlog. Notably the concurrent amd64 rebuild
  reproduced the client `bc3d07b2…` bit-for-bit: the rebuild path is
  deterministic and the baseline stands unchanged.
- Whole week's work pushed to `supasmol`.
- Upstream-notes draft: 5 candidate upstream items + 1 resolved
  non-finding (`/tmp/intercom/p9-verify/upstream-notes-draft.md`).
