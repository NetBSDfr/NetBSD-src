# smoldocs — smolBSD project notes & design documents

Working documents for the smolBSD effort (microvm NetBSD guest,
virtio-mmio, virtio-gpu/virgl GLX on QEMU microvm — see the
`viogpu-glx` / `supasmol` branches).

This directory is for *ideas, designs and future-evolution notes*,
kept next to the sources they concern. Session-by-session operational
state lives in the handoff documents instead.

## Index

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
- `BUILD-wasm-kernel.md` — how to build the wasm32 kernel on **both**
  build hosts (Alpine container / Debian host): packages, the
  portable `wasm-kernel.sh` flow, the one-time `config(8)` build with
  its musl shim, the node ≥ 23 boot-test requirement, and the gotcha
  ledger (bmake `/usr/share/mk` decoys, stripped `musl-dev`, dead
  absolute-path symlinks, node-22 guest-fork bug).
- `HANDOFF-wasm.md` — the full smolBSD-in-WASM story (2026-11-25 →
  12-09, branch `supasmol-wasm`): the wasm32 kernel port, the in-kernel
  i486 interpreter, the epoch scheduler and svc bridge, tmux/vim job
  control, the node + browser harness, both performance campaigns
  (×1.65 shipped, block-cache retired NO-GO), the closed sshd hunt —
  plus the open-items menu and the gotcha ledger. Read it together
  with `~/tmp/maki/wasmrun/HOWTO.md` before touching wasm work.
