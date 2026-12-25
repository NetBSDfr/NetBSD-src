# smoldocs — smolBSD project notes & design documents

Working documents for the smolBSD effort (microvm NetBSD guest,
virtio-mmio, virtio-gpu/virgl GLX on QEMU microvm — see the
`viogpu-glx` / `supasmol` branches).

This directory is for *ideas, designs and future-evolution notes*,
kept next to the sources they concern. Session-by-session operational
state lives in the handoff documents instead.

## Index

- `kernel-contribution-guide.md` — the law for kernel work in this
  fork: KNF digest, license tiers, autoconf/driver skeleton, `files.*`
  grammar, SMOL-config gating rules, per-API reference with the
  this-tree-vs--current trap table, commit conventions, pre-submission
  checklist. Written 2026-12-24 from `share/misc/style` + `sys/`.

- `evolution-drm-native-context.md` — replacing virgl with DRM
  **native context** (native radeonsi/radv in guest, host-driver
  ioctls over the virtqueue): why, what upstream requires, the
  NetBSD port budget, and the staged validation plan. Idea validated
  2026-10-29, not started.

## Related documents

- `HANDOFF-viogpu-glx.md` — full session log of the GLX bring-up
  (checked out from the `viogpu-glx` branch root): the compat-shim
  bugs, vioinput, virgl, FPS/backend findings, hard-won gotchas.
- `p9_improvement_smolBSD.md` — the NetBSD 9p story: vio9p +
  mount_9p correctness work, test loop, shipping, and (§6) the
  perf round — TTL attribute caching, msize 128K, edge-IRQ and
  readlink opcode fixes, with before/after numbers.
- `p9-handoff.md` — operational state after the 2026-11-11 perf
  round (r25): what's committed, what remains for the aarch64
  resume machine, and the machine gotchas that cost hours.
