# Vulkan on smolBSD — venus (virtio-gpu) compute path for llama.cpp

Status: **Phase 0 done (2026-12-28); Phase 2 kernel work in progress.**
Goal: llama.cpp's Vulkan backend running headless in a smolBSD microvm,
accelerated via virtio-gpu-gl to the host through **venus** (Mesa virtio
Vulkan ICD + host virglrenderer). Guest Vulkan stack from pkgsrc
**binaries only — zero pkgsrc builds** (hard constraint; llama.cpp itself
is built from source, glslang not needed — committed SPIR-V headers).

Acceptance bar: llama.cpp-vk works; no dxvk, no X11 WSI. See
`evolution-drm-native-context.md` for the deferred native-context path.

## Host state (Phase 0b, verified 2026-12-28)

- Host is a Debian trixie **KVM guest**, no PCI GPU, no `/dev/dri` —
  the plan's "radeon ICD" assumption does not hold here. Host Vulkan =
  **llvmpipe** (Mesa 25.0.7, `vulkaninfo --summary` OK). venus still
  exercises the full protocol path (guest venus → host virglrenderer →
  llvmpipe); perf baselines are llvmpipe-native, not radeon.
- qemu **11.0.2** (shared with the VM-machine session — MUST NOT be
  upgraded under it): `qemu-system-modules-opengl` installed from
  snapshot.debian.org as the exact version-matched deb
  `1:11.0.2+ds-2~bpo13+1` (SHA256 verified vs archive Packages index),
  plus trixie `libvirglrenderer1` 1.1.0-2 and `vulkan-tools`.
  `-device virtio-gpu-gl-device,help` lists `venus=` and `blob=`. ✓ H1
  Do NOT `apt --fix-broken`/`-t trixie-backports` qemu here: resolver
  force-upgrades the whole stack to 11.1.4 and drops qemu-user-static.
- virglrenderer 1.1.0 ↔ guest Mesa venus protocol window: verify at M3
  (enumeration fails loudly on skew).

## Binary availability matrix (Phase 0c, 2026-12-28)

Official pkgsrc binary sets, `pub/pkgsrc/packages/NetBSD/{x86_64,aarch64}/`
(11.0 / 11.0_2026Q3 / 11.1 listings are byte-identical, ~27k pkgs):

| Component | Binary (x86_64 + aarch64) | Notes |
|---|---|---|
| vulkan-loader | ✓ 1.4.357.0nb2 | |
| vulkan-tools (vulkaninfo) | ✓ 1.4.357.0nb1 | |
| glslang | ✓ 1.4.357.0nb1 | not needed (committed SPIR-V) |
| spirv-tools / spirv-headers | ✓ 1.4.357.0 | not needed |
| vulkan-headers | ✓ 1.4.357.0 | |
| **Vulkan ICD (lavapipe or venus)** | **✗ absent** | only `MesaLib-21.3.9nb5` (pre-vulkan, xsrc-era); no mesa-2x, no `libvulkan_radeon/lvp/virtio` |
| libdrm (pkgsrc) | ✗ | base/xsrc supplies it |

pkgsrc-EdgeBSD: **no binary repository exists** (ftp.edgebsd.org serves
releases only; `/pub/pkgsrc/` 404). Pierre's Vulkan userland is
confirmed unpushed (2026-12-28).

**Go/no-go:** loader/tools = pure installs. M1 (lavapipe baseline) and
M3 (venus ICD) are **blocked on an ICD source**: Pierre's binaries
(Phase 0a) or an explicit user exception. Kernel Phase 2 is
binary-independent and proceeds regardless.

## Kernel: what smolBSD's drm2 lacks for venus (Phase 2)

Guest kernel = drm2/virtio ≈ Linux 5.14 vintage. Missing uABI:
`VIRTIO_GPU_F_CONTEXT_INIT`, blob resources
(`DRM_VIRTGPU_RESOURCE_CREATE_BLOB`), timeline fences
(`DRM_VIRTGPU_CREATE_TIMELINE`, submit in/out-fence arrays via
`linux_sync_file`). Crib: `edgebsd-11` branch (Linux 5.15 sync, has
blobs; no context_init/timeline). Details: see Phase-2 notes below.

### 2.1 blob resources — ported 2026-12-28 (`venus-netbsd`)

Kernel-side blob support lands as three coordinated pieces:

- **Transport shm-region API (MI, new)**: `struct virtio_shm_region` +
  `get_shm_region` op in `struct virtio_ops` (`sys/dev/pci/virtiovar.h`)
  with core dispatch `virtio_get_shm_region()` (`sys/dev/pci/virtio.c`).
  virtio-mmio v2 reads the virtio-1.2 `SHM_SEL/LEN/BASE` registers
  (`len==~0` = absent; `len==0` also rejected — pre-1.2 devices read the
  absent registers as zero); virtio-pci 1.0 walks
  `VIRTIO_PCI_CAP_SHARED_MEMORY_CFG` (type 9, 24-byte
  `struct virtio_pci_shm_cap` in `virtio_pcireg.h`, 64-bit offset/length)
  and resolves BAR base from config space. Legacy v1/0.9 transports:
  NULL op → false. Exposed to drm2 through the LinuxKPI compat layer as
  `virtio_get_shm_region()` (`virtio_compat.c`; macro-renamed
  `*_compat` to dodge a symbol clash with the NetBSD core — `#undef`
  needed inside the shim).
- **virtgpu blob driver**: ported semantics from **Linux v6.1**
  (NOT edgebsd-11, whose blob support is incomplete/unlinking):
  `RESOURCE_CREATE_BLOB`/`MAP_BLOB`/`UNMAP_BLOB` cmds (`virtgpu_vq.c`),
  `virtgpu_vram.c` (new file: private GEM + drm_mm over the host-visible
  region), guest/HOST3D_GUEST default blobs ride the shmem object with
  the guest's own pages, `DRM_VIRTGPU_RESOURCE_CREATE_BLOB` (0x0a) +
  `blob_mem` in `GET_INFO` + `blob_mem`/`blob_alignment` params
  (`virtgpu_ioctl.c`), feature negotiation `VIRTIO_GPU_F_RESOURCE_BLOB`
  (`virtgpu_drv.c` feature table), feature banner + `drm_mm` lifecycle
  (`virtgpu_kms.c`).
- **NetBSD mmap model**: no `io_remap_pfn_range`; the driver-level
  `gem_uvm_ops` (`virtio_gpu_gem_uvm_fault`) dispatches on `is_vram`:
  host-visible faults `pmap_enter` the region's guest-physical pages
  (no `struct vm_page` backing); guest-type blobs fault the GEM shmem
  pages. `mode_dumb_mmap` waits on `resp_wq` for `map_state`.

**Host-visible region reality check (settled)**: qemu implements the
SHM region **only on PCI** (`virtio-gpu-pci.c`, hostmem → BAR4 + shm
cap); virtio-mmio has **never** implemented `SHM_SEL` — upstream qemu
answers `len=-1` ("region absent", 2020 crash fix still present in
11.1.2). Consequences:

- smolBSD **microvm** (virtio-mmio): `has_host_visible` stays `-` in
  the banner; HOST3D host-only blobs return ENODEV; venus must run on
  **HOST3D_GUEST default blobs** (guest shadow pages — the same path
  Linux uses on qemu-mmio). A microvm host-visible window would need a
  smolBSD qemu host fork (host-side extension; guest side is already
  spec-correct via the SHM_SEL path above).
- **PCI testing** (q35 + `virtio-gpu-gl-pci,hostmem=…`) gets
  `host_visible=+` with the code above.

Verification: `build.sh -m amd64 kernel=SMOLX` (viogpu/virtiodrm are
SMOLX-only) + amd64 `SMOL` + i386 `SMOL` green; banner strings present
in the kernel binary. evbarm not rebuilt (no aarch64 toolchain here;
transport change is MI and endian-safe through `virtio_mmio_reg_read`).

Remaining (2.2 / 2.3): `VIRTIO_GPU_F_CONTEXT_INIT` (capset + ioctl) and
timeline fences (`CREATE_TIMELINE`, in/out-fence arrays through
`sync_file_create`) — each its own feature commit.

### 2.2 CONTEXT_INIT — ported 2026-12-28 (`venus-netbsd`)

Feature bit 4 (`VIRTIO_GPU_F_CONTEXT_INIT`). Mirrors Linux v6.x refs:

- **uapi**: `ring_idx` carved from the ctrl-header padding (with
  `VIRTIO_GPU_FLAG_INFO_RING_IDX`), `ctx_create.context_init` (low byte
  = capset id), `DRM_VIRTGPU_CONTEXT_INIT` (0x0b) with
  CAPSET_ID/NUM_RINGS/POLL_RINGS_MASK params, execbuf `ring_idx` +
  `VIRTGPU_EXECBUF_RING_IDX`, `VIRTGPU_PARAM_CONTEXT_INIT`,
  `VIRTGPU_EVENT_FENCE_SIGNALED`.
- **Deferred CTX_CREATE**: `driver_open` now only reserves the context
  id; the CTX_CREATE command goes out at the first CONTEXT_INIT ioctl
  or execbuffer, so the context can carry its capset id (`context_lock`
  + `context_created` in fpriv). `get_capsets` validates capset ids and
  builds `capset_id_mask` for CONTEXT_INIT validation.
- **Multi-ring fences**: fences get `ring_idx` + `fence_id` +
  per-context `base_fence_ctx + ring_idx` (dma-fence context from
  NUM_RINGS); submit stamps `FLAG_INFO_RING_IDX` when the ring context
  is not the default one. `event_process` switched to the per-context
  algorithm (signal only same-context earlier seqnos) — the old
  global-`last_seq` heuristic is wrong across rings; `signaled()` no
  longer guesses. POLL_RINGS_MASK delivers `VIRTGPU_EVENT_FENCE_SIGNALED`
  via `drm_event_reserve_init` when no out-fence fd is requested.
- NetBSD adaptations: `linux_mutex_init/_destroy` (compat name clash);
  `memdup_user` absent → kvmalloc + copy_from_user; no
  `virtio_gpu_notify` in this tree (vqs kick directly) so the ioctl
  omits it; the legacy `virtio_gpu_fence_alloc` call sites
  (transfer×3, attach, cursor plane) pass `(fence_drv.context, 0)`.
- Not ported (unneeded by venus): `VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs`
  (param 7).

Verified: amd64 SMOLX (banner `%ccontext_init`), amd64 SMOL, i386 SMOL.

Remaining (2.3): timeline fences (`DRM_VIRTGPU_CREATE_TIMELINE`,
in/out-fence arrays via `sync_file_create`).

### 2.3 timeline fences — NOT APPLICABLE (settled 2026-12-28)

The plan listed "timeline fences (`CREATE_TIMELINE`)" as the third uABI
delta, attributed to "Linux 6.0, Rob Clark series". Empirical check
(2026-12-28): `DRM_VIRTGPU_CREATE_TIMELINE` and `VIRTIO_GPU_F_TIMELINE`
exist in **no Linux release** — not v6.1, not v6.10, not v6.15, not
master. The Rob Clark series the plan refers to *is* the
context-init / command-rings / per-context-fences work, landed here as
**2.2**. A device timeline mode is still in virtio-spec/patch-review
limbo upstream.

Venus does not need a driver-specific timeline uABI either:
VK_KHR_timeline_semaphore on Mesa virtio rides generic DRM syncobj
timelines (drmSyncobjCreate/TimelineWait — no driver ioctl), and
in/out fence fds (`VIRTGPU_EXECBUF_FENCE_FD_IN/OUT`, `sync_file`) plus
ring-indexed fences (2.2) are already in place. 2.3 stays closed unless
Pierre's unpublished set or the finalized virtio 1.3 spec says
otherwise.

Consequence for M2 proof: ioctl test covers blob create/map/unmap,
CONTEXT_INIT params, ring submit + fence round-trip — no
CREATE_TIMELINE case.


### Phase 0a — coordination outcome (2026-12-28, Pierre Pronchery via user)

Answers: tested **lavapipe and radv**, targeting all ICDs; binaries will
land in pkgsrc, "2026Q4 branch soon"; extra **amdgpu firmware** imported
(some intel fw may be missing); stack = **DRM 3.42 / Mesa 26.0.8**.
rdna2 branches: dead WIP, ignore. He asked *"what's venus?"* — his kit
has **zero virtio/venus content**.

Consequences:

- Our kernel port (2.1/2.2) is **standalone work** — no duplicate
  porting risk, no shared kernel enablers to reconcile.
- **M1 Vulkan = lavapipe binaries, kernel-independent** (software ICD,
  no /dev/dri needed). smolBSD gets Vulkan the day his 2026Q4 binaries
  publish. radv is the hardware path (RDNA); irrelevant to microvms but
  part of his kit.
- Guest **venus ICD (Mesa vulkan_virtio) is NOT in his plan**. Follow-up
  ask (via user): enable `vulkan_drivers+=virtio` + ship
  `virtio_icd.json` in the 2026Q4 Mesa build — one options line on his
  side, unblocks our M3 binaries-only constraint. Fallback otherwise:
  explicit user exception for an ICD build.
- M3 check: pkgsrc Mesa 26.0.8 virtio ICD negotiates via
  VIRTGPU_PARAM_*/capsets (feature-based, not DRM-version-based) — must
  verify against our virtgpu driver on first contact.

## Host-side venus stack (built 2026-12-28)

Debian trixie's `libvirglrenderer1` has venus compiled out; we build
our own and LD_PRELOAD it per-qemu-process (system libs untouched —
standing host rule). Recipe:

```
git clone --branch virglrenderer-1.1.0 https://gitlab.freedesktop.org/virgl/virglrenderer.git
# Debian 13 renamed drm.pc -> libdrm.pc; wrapper in ~/.local/pc/drm.pc
PKG_CONFIG_PATH=$HOME/.local/pc meson setup build -Dvenus=true
ninja -C build
# lib: build/src/libvirglrenderer.so.1  (soname matches system)
```

Facts (verified on qemu 11.0.2 against this lib; source: qemu 11.1.2):

- Venus exposes **no API symbols**; qemu enables it via
  `virgl_renderer_init(VIRGL_RENDERER_VENUS | VIRGL_RENDERER_RENDER_SERVER)`
  then `virgl_renderer_get_cap_set(VENUS)`. `nm | grep venus` proves
  nothing — the test is whether venus realize succeeds.
- qemu gate (virtio-gpu.c): `venus=true` **requires `blob=true` and
  `hostmem=<size>`**.
- `venus=true,blob=true,hostmem=64M` **realizes on microvm
  (`-device virtio-gpu-gl-device`)** too: the hostmem mapping is unused
  without a PCI BAR/shm-region, guest runs HOST3D_GUEST blobs
  (`host_visible=-`). venus on smolBSD microvms is host-side viable.
- gl devices need a GL display backend: add
  `-x "-display egl-headless -device virtio-gpu-gl-device,..."` to
  startnb-style boots; run under `sg render` (render node perms).

## M2 outcome: fence panic root-caused and fixed (2026-12-28)

The CONTROL-run panic (`uvm_fault cr2=0xa` in `virtio_gpu_fence_event_process`,
first fence completion, 100% reproducible) was **not** in the virtio driver.
`__dma_fence_is_later()` (drm2/linux compat) computed the 32-bit-seqno
window as `(unsigned)a - (unsigned)b < INT_MAX` — **true when a == b**.
virtio's event walk (`is_later(signaled, curr)`) matched the signaled fence
against itself: inner loop signaled + `list_del` + `put` it, then the outer
path — upstream-identical — `list_del`'d the poisoned node again and wrote
through `0x2 + 8`. Fix = Linux `time_after32` semantics
(`(int32_t)((uint32_t)b - (uint32_t)a) < 0`); equality is false again.
Commit `4a6f5d53acf`. All in-tree callers (ttm, dma-resv, amdgpu, virtio)
rely on the strict contract, so this is a tree-wide compat fix.

Debug path (repro kept in p9-probe records d2-d8): SMOLXDBG scratch kernel
carrying walk/emits dumps + a release-time tripwire proved the node was
list-`del`'d inside its own event (poison `1/2` visible mid-function, no
release fired) — ruling out UAF. Two rig lessons:
- `build.sh kernel=` relinks but does **not** recompile stale objects
  after config-option changes — delete `*.o`/`vers.o` when changing options.
- SMOLXDBG with `DIAGNOSTIC` panics in autoconf at boot
  (`virtiodrm0` child search among 2 iattr children, subr_autoconf.c KASSERT);
  scratch debug kernels here must stay DIAGNOSTIC-free.

M2 verdict on production SMOLX (`ec48fd6e…`, record `venusm2-d7`): getparam,
get_caps, **execbuf fence_fd_out + poll signal** all pass against Debian
qemu 11.0.2 `virtio-gpu-gl-device`. CONTEXT_INIT / CREATE_BLOB / ring_idx
correctly `EINVAL` (host does not offer the bits — see Phase 0a host note);
they are the first things to flip once our own qemu 11.1.2 offers
`blob,context_init`. Two follow-up porting deltas staged: execbuf now drops
the alloc fence ref after `cmd_submit` (was a per-submission leak vs
upstream) and `sync_file_get_fence` type-checks the fd before deref.

## M2 CLOSED (2026-12-29) — the "host doesn't offer blob" diagnosis was WRONG

The blocker was on the **guest** side all along: `virtiodrm_config_attach`
negotiated only VIRGL|EDID|RESOURCE_UUID (`VIRTIODRM_FEATURES`,
virtio_compat.c), so RESOURCE_BLOB/CONTEXT_INIT were never acked — any
qemu, any version, `blob=true` looked inert. d10 (qemu **11.2.0** user-
supplied binary, mask unfixed) still showed `-resource_blob -context_init`;
d11 with the 2-bit mask fix (`0d4cd4ba21d`, kernel `766342a3…`) shows
`+resource_blob +context_init` and **m2test 0 failures / EXIT=0** —
CONTEXT_INIT, CREATE_BLOB GUEST, ring-1 EXECBUF + fence poll all green
(record `venusm2-d11-20261229-0533`). `-host_visible` remains expected
(no hostmem region configured on the device).

Host binary: `/home/imil/bin/qemu-system-x86_64`, self-built qemu 11.2.0,
gl device + CONFIG_VENUS embedded, runs against Debian libs (needs
`--L /usr/share/seabios --L /usr/share/qemu`; glboot-m4.sh adds this
automatically when `QEMU=` is set). Rebuild flags of record: stock
configure + `--disable-vnc-jpeg --disable-sndio --disable-brlapi` to
avoid Ubuntu-soname deps; do NOT pass `--enable-modules` (would split
the gl device into a shipped .so).

Next: host venus E2E — `-device virtio-gpu-gl-device,venus=true,blob=true,
hostmem=...` + guest mesa virtio (venus) ICD; virglrenderer venus-side
fallback build delegated to smolBSD-userland.

## LAVAPIPE MILESTONE (2026-12-29) — vulkaninfo GREEN in the guest

`vulkaninfo --summary` exits **0** in the SMOLX microvm (kernel
`766342a3…`) against **official pkgsrc 11.0_2026Q4 binaries only**:

    apiVersion    = 1.4.363
    deviceType    = PHYSICAL_DEVICE_TYPE_CPU
    deviceName    = llvmpipe (LLVM 22.1.8, 256 bits)
    driverID      = DRIVER_ID_MESA_LLVMPIPE
    driverInfo    = Mesa 26.3.2 (LLVM 22.1.8)
    conformanceVersion = 1.3.1.1

Record `vkinfo-e11b-20261229-0733.raw.txt`; full output kept at
`venus-ref/vkinfo.out`. Guest env: `LD_LIBRARY_PATH=/mnt/x11/usr/X11R7/lib:
/usr/pkg/lib`, `VK_ICD_FILENAMES=/usr/pkg/share/vulkan/icd.d/
lvp_icd.x86_64.json`. `/mnt` = 9p share of `venus-ref/` with `/usr/pkg` a
symlink to `/mnt/pkg`.

Install path that worked — **skip pkg_add entirely**: extract the pool
tars **host-side** into the share (`mesa-26.3.2, vulkan-loader/tools/
headers-1.4.363, wayland, libxkbcommon, zstd, expat, jsoncpp, libffi` —
XZ `.tgz`, pkg-root-relative members) + Xenocara closure from NetBSD-11.1
`xbase.tar.xz` into `/mnt/x11`. NetBSD `pkg_add -f` still hard-fails on
`+CONTENTS @pkgdep` deps not *registered* in the pkgdb (mesa→clang,
wayland→libepoll-shim, …); registration is not needed to RUN files —
`libvulkan_lvp.so` NEEDED resolves against the share (libLLVM.so.22.1 and
libepoll-shim.so.0 already present) + x11 + base. No `renderD` node needed
by lvp (`/dev/dri` cards exist but are untouched).

Gotchas found en route: (1) pkgsrc dep metadata lives at the END of
+CONTENTS (`@pkgdep`), there is no +REQUIRED_BY in the tgz; (2) 9p
loose-cache: after guest `rm -rf /mnt/pkg/pkgdb` the same boot still saw
"already recorded as installed"; (3) **intermittent virtio-9p stall** —
twice the guest blocked on a 9p op (once on first `ls` glob after boot,
once inside vulkaninfo's library reads) with qemu 9p threads idle ~2 %
CPU; a plain relaunch cleared it (e10/e11 lost, e8/e9/e10d/e11b fine);
(4) guest tar *writes* over 9p stalled solid (e10c) — host-side staging
sidesteps; (5) `QEMU=` env must be set for glboot (else qboot.rom death);
(6) orphaned p9-probe drivers SIGTERM whatever holds `qemu-base.pid` on
timeout — always `pgrep` before launch (killed e8 mid-run).

Remaining for true venus E2E (parked): qemu mmio+venus hostmem segfault
(`virtio-gpu-gl.c` adds hostmem subregion; container init PCI-only —
upstream bug, mmio/q35 both ruled out by user), pkgsrc virtio-ICD
question, venus-protocol version pairing — all queued for P.-E.
Pelloux-Prayer. llama.cpp Vulkan-on-lavapipe smoke test is the natural
next step now that a Vulkan device exists in-guest.

---

## 2026-12-29 evening milestone: venus-mmio gate OPEN + GLX regression CLOSED

Two upstreamable fixes landed since the parked state above:

1. **qemu v3 (mmio hostmem)** — hostmem container init factored into
   `virtio_gpu_base_hostmem_setup()` (idempotent; PCI reuses), plus
   `hostmem-base=` property and a SHM register block on virtio-mmio
   (SHM_SEL/LEN/BASE answer child id 1). Verified live e22b: guest sees
   `+host_visible` over **virtio-mmio**, zero kernel changes. Patch:
   `~/src/qemu-patch/venus-mmio-hostmem-v3.patch` (user builds, 11.2.0).
2. **kernel param 7** — `VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs` was missing
   from `virtio_gpu_getparam_ioctl`; Mesa's DRM winsys zeroes rejected
   params, so `param_supported_capset_ids` became 0 and the virgl winsys
   refused with "No virgl contexts available on host" → softpipe. The
   driver already computes `vgdev->capset_id_mask`; commit 0c96019
   exports it (uint64, upstream-aligned). **This was the whole GLX
   regression** — device-side, transport, Mesa and image were all fine.

Verdict (a1m, record xbaseS-a1m-20261229-1131): renderer
`virgl (virgl (NVIDIA GeForce RTX 3090/PCIe/SSE2))` — the double-wrap is
the truthful nested topology (this host is itself a qemu VM; rig GPU is
**NVIDIA**, October's AMD RX 7600 string was a different machine).

**Shipping recipe (GLX, final)**: smolset-last sets + xsrc-smol Mesa
monolith `73e169c2` + v3 qemu `7864f60e` + param-7 SMOLX `ab7a9517`
(`-m 512`). Diagnostics that cracked it: kernel logs "cap set" WITH a
space (grep patterns matching 'capset' miss it); Mesa winsys source of
truth is xsrc-smol `virgl_drm_winsys.c` (params loop :1206, refusal
:1173); venus ICD is unaffected by param 7 (uses GET_CAPS capset 4).

Upstream contacts: both patches go out via **Pierre Pronchery**
(EdgeBSD author — NOT Pelloux-Prayer; the note above naming him is
obsolete). venus ICD in-guest build (Mesa 21.3.7 venus-only) in flight;
A2 verdict = `vulkaninfo` showing "Virtio" on the v3 qemu venus line.

## 2026-12-29 night: b16 crt0.o red → comp-set ruling

In-guest ICD build progressed through binutils staging (b14: plain-name
compiles green; ld swap to binutils 2.47 proven executing) but b16 went
LP-red at link: `crt0.o: No such file or directory`. Host-side fact-check
ended the A-vs-B debate (peer proposed `-B/usr/lib` vs symlink farm — both
unbootable): **crt*.o exists nowhere in the image.** `sets/amd64/comp.tar.xz`
(83M) is the sole carrier of `/usr/lib/crt*.o`, `/usr/lib/libgnuctf.so.2`
(the DT_NEEDED that makes base `/usr/bin/ld` run — an earlier note claiming
it was "absent from sets" was wrong, it is in comp) and the plain-name
binutils; base/etc/xbase ship zero crt files. So the three apparent
"NetBSD 11.x guest gaps" are ONE root cause: **SETS lacked comp** — and
that is exactly why `service/maki/options.mk` and `service/build/options.mk`
install `comp.${SETSEXT}` for buildable services.

Fix: `service/xbase/options.mk` SETS now `base etc comp xbase xserver xfont
xetc mesavirt smolset` — comp sits before xbase because it only touches
`/usr/{bin,lib,include}` (never `/usr/X11R7`), leaving the load-bearing
mesavirt/smolset ordering untouched. Note: that options.mk is gitignored
by design (`.gitignore:26`, smoler-generated) — on-disk state + this doc are
its persistence layer. Legacy staging (binutils 2.47, 7 aliases, ld swap)
stays belt-and-suspenders.

## 2026-12-29 late night: b17 LP green, Unknown-OS ruling, libdrm wall

b17 (image b9792317 with comp): CRTGATE green (`ldd /usr/bin/ld` now
resolves `-lgnuctf.2` — base ld whole, confirming the comp-set root cause
in-guest) and the campaign's **first green LP** (compile+link). meson then
died on `Unknown OS smolbsd` at Mesa dist/meson.build:187 — inside
`if dri_drivers.contains('auto')`. Ruling: `-Ddri-drivers=` (explicit
empty), matching the pattern already used for gallium/vulkan/platforms.
Explicit-empty is the ONLY safe form: a native-file declaring
system=netbsd would make `system_has_kms_drm` TRUE and the auto branch
would SET five classic dri-drivers (i915/i965/r100/r200/nouveau). All
remaining `host_machine.system()`/kms_drm gates audited benign for smolbsd
(state trackers disabled anyway, x86 ASM off = perf only,
VK_USE_PLATFORM_DISPLAY_KHR unneeded by compute venus).

Next wall found and pre-empted host-side: **no set ships libdrm headers or
libdrm.pc** (xbase has only runtime `libdrm.so.3.8` + egl.pc; smolset the
patched .so alone; pkgsrc pool empty) — venus includes `<xf86drm.h>` and
`dependency('libdrm')` would go notfound (required:false ⇒ silent, then
link failure). Staged `venus-ref/libdrm-stage.tgz` md5 6e34979ae20506f08f369a6539f1c614
from `edgebsd-virgl-20261228/extras/libdrm-xsrc-smol-busid-fix.tar.gz`
(4cff57e4…, libdrm 2.4.134 — the exact runtime lineage of smolset's
libdrm.so.3.8): xf86drm{,Mode}.h, include/drm/*, flat include/libdrm/*,
generated libdrm.pc, `libdrm.so`→`libdrm.so.3.8` symlink; mode-audited
drwxr-xr-x root/root. b18 gate: meson must print
`Run-time dependency libdrm found: YES 2.4.134` (marker DEPLIBDRM).



## 2026-12-29 night: b18→b36 — ICD build chain CLOSED end-to-end (artifact landed)

Eight boot iterations closed every remaining toolchain wall; b33 was the
first real compile, b36 a clean one-shot producing the shipped artifact.
Wall sequence, each named and ruled same-day:

1. **X11 wall (b18)**: `Vulkan drivers require dri3 for X11` at
   dist/meson.build:570. Ruling: full headless — `-Dplatforms=
   -Dglx=disabled -Degl=disabled` (egl-native-platform=surfaceless).
   Every xcb dependency lives inside `if with_platform_x11`; venus is a
   **compute-only, WSI-free driver**, and llama.cpp's Vulkan backend runs
   headless anyway. DEPLIBDRM went green same boot
   (`Run-time dependency libdrm found: YES 2.4.134`).
2. **SOURCE WALL #1 — uname branding (b19)**: dist/meson.build:1522 tests
   `host_machine.system() != 'netbsd'`, which silently does NOT fire in
   smolBSD microvms (`uname -s` = `smolBSD` → meson system() = `smolbsd`),
   so `-DHAVE_PTHREAD_SETAFFINITY` landed and `src/util/u_thread.h` failed
   to compile under `__NetBSD__ && HAVE_PTHREAD_SETAFFINITY` (cpuset/
   CPU_SETSIZE/CPU_ISSET used before NetBSD's declarations at :188). Fix =
   SRCPATCH one-liner: `not in ['netbsd', 'smolbsd']`. Patch #1 of the
   xsrc-smol mesa series (beside the busid fix). **Lesson for upstream:
   uname branding silently disables every `==/!= 'netbsd'` gate in every
   downstream port.**
3. **python plain-name (b20)**: toolkit ships python3.13 only; meson's
   shebang works but `python3` lookups fail → PYALIAS symlink gate.
4. **mako wall + trap behind it (b21–b22)**: mako probe itself dies on
   py3.13 (`from distutils.version import StrictVersion`, PEP 632).
   Ruling: official PyPI trio staged — mako 1.4.3 + markupsafe 3.0.4 +
   setuptools 84.2.1 (its `distutils-precedence.pth` restores
   `import distutils`). No patching vendored trees for this.
5. **yacc wall (b23)**: Mesa's c99 branch searches ONLY `bison`/`byacc`;
   comp's `/usr/bin/yacc` is btyacc (invisible to the probe AND
   flag-incompatible). Primary: pkgsrc byacc bin staged
   (byacc-20260126.tgz, md5 32127056); fallback byacc-from-source
   bootstrap; ultimate fallback: tarball ships generated parsers, cc-only.

**Stall taxonomy rewritten (b24–b32).** The MASTAGE freeze (b27) turned out
to be **output-direction only**: input had been delivered at send-time and
the operation SUCCEEDED — the final bail-time grep captured `OKMASTAGE` in
the whole-burst flush. Three modes frozen: OUTSTALL-OUT (output freeze; all
instances recovered by recheck; worst rescue 784 s), INLOSS (input byte-drop
→ quote-parity shell jam, b30; MAX_CANON ruled out via AST, 328 B), and
FULL-freeze (none observed post-reclassification). No-X removes the
X-correlated windows (4/4 → 6/7 clean) but not the chardev/mux path freezes.
Permanent defenses: recheck gate + bail-time final grep + Ctrl-C pre-probe +
one idempotent retry + `check_contract.py` marker-contract pre-flight
(standard: 15 gates, 0 failures before any launch).

**No-X build-boot template CLOSED.** `kern.bootargs` does not exist in
NetBSD (OpenBSD-ism); platform-native knob = QEMU fw_cfg: `startnb -e
NOX=1` → `opt/org.smolbsd.var.NOX` → `/etc/include/qemufwcfg` exports exact
`$NOX`. xbase's hand-rolled rc never ran basicrc's loader — one-line source
added before the session.sh line. NOXGATE's three-way discrimination
(dmesg / ls / env) root-caused two further walls in ~2 min each. Build boots
now reach the shell in 65–85 s with X off.

**GREEN.** b33: `[144/144] Linking target src/virtio/vulkan/
libvulkan_virtio.so` in 49 s. One build-graph subtlety: the ICD json is a
meson `custom_target` (`virtio_icd.amd64.json` — `host_machine.cpu()` =
`amd64`, not `x86_64`) NOT in the `.so` dependency graph, so a targeted
ninja never builds it → dedicated ICD-JSON-BUILD discovery gate. The json's
`library_path` is baked from the setup-time prefix → PK2 rewrites it to the
`/usr/X11R7/lib/...` absolute path. b36: clean one-shot, 26 steps, ~5.5 min,
zero stalls, XFER md5 pair matched.

**ARTIFACT (master-verified host-side).** `/home/imil/src/venus-ref/
venusicd.tgz`, md5 `486c979312ca4abcf1a739103de3562c`, 275,129 B:
`usr/X11R7/lib/libvulkan_virtio.so` + `usr/X11R7/share/vulkan/icd.d/
virtio_icd.json` (api 1.2.195, absolute library_path), modes root/wheel only.
readelf: ELF64 DSO, SONAME correct; `vk_icdNegotiateLoaderICDInterfaceVersion`,
`vk_icdGetInstanceProcAddr`, `vk_icdGetPhysicalDeviceProcAddr` exported;
NEEDED includes libdrm.so.3, libexpat, **libstdc++.so.7** (C++ link despite
C sources; resolves to /usr/pkg/gcc14/lib). `-Wenum-int-mismatch` in
vn_physical_device.c (gcc 14 vs 21.3.7) audited benign.

## 2026-12-29 night: A2 goal-boot preflight — no loader exists, nested-host poisoning

Host-side preflight before the goal boot found **the guest has no Vulkan
loader and no tools**: zero vulkan files in every `sets/amd64/*.tar.xz`, no
vulkan-loader/vulkan-tools bins staged in repo/, no `libvulkan.so.1`
anywhere. Loader acquisition is out of scope tonight (cmake chain = A3
story); VKPROBE therefore became **loader-free**: `venus-ref/vkprobe.py`
(ctypes) dlopens the ICD directly, negotiates the ICD interface via
`vk_icd*`, creates a bare instance and enumerates physical devices — the
exact call sequence a loader would forward. PASS = negotiate rc 0 +
CreateInstance rc 0 + ≥1 device; deviceName is NOT judged (venus passes
through the host device's properties).

Second finding: **this build host is itself a nested VM** — the guest's
GLX renderer reads `virgl (virgl (NVIDIA GeForce RTX 3090))` — and its own
`/usr/share/vulkan/icd.d/virtio_icd.json` is broken
(`vkCreateInstance → ERROR_OUT_OF_HOST_MEMORY`), which the loader treats as
fatal and thus **all** host-side instance creation fails — including the
one virglrenderer's venus layer performs inside qemu. Standalone lavapipe
works (Vulkan 1.4.305, llvmpipe/LLVM 19). Lever if the probe fails on
INCOMPATIBLE/INIT: launch qemu with
`VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` so the host-side
venus lands on lavapipe. Host virglrenderer = 1.1.0 **with venus compiled
in**; secondary suspect stays venus wire-protocol version (Mesa 21.3.7 ICD
vs 1.1.0 host) — fallback is a newer ICD from the staged mesa-virtio tree,
the b36 chain is a scripted 5.5-minute rebuild.

A2 run1 (boot script: `glboot-xa2.sh` — xbase image + exact venus device
line `virtio-gpu-gl-device,venus=true,blob=true,hostmem=256M,hostmem-base=
0xe0000000`, egl-headless, X on) went **CAPSET id 4 TRUE** (kernel venus
ready) and the **GLX guard is green**: `OpenGL renderer string: virgl
(virgl (NVIDIA GeForce RTX 3090/PCIe/SSE2))`, Mesa 21.3.7 — enabling venus
did NOT regress GLX. (run1 bailed on a scanner regex defect, own-caught;
driver97: renderer-only pattern, findall, pass if ANY line has virgl.)

## 2026-12-29 late night: A2 probe arc — vkCreateInstance -3 root-caused to kernel getparam gates

Loader-free probe arc: `venus-ref/vkprobe.py` (ctypes, drives the ICD via the
`vk_icd*` interface: negotiate → CreateInstance → EnumeratePhysicalDevices).
Results: **ICD healthy in-guest** (dlopen + `NEG rc=0 version=5` every run);
`vkCreateInstance` returns **-3 (INITIALIZATION_FAILED) guest-side, before any
host contact** — proven by VK_LOADER_DEBUG producing *zero* output even when
forced through qemu's stderr (A2d2). The nested-host lavapipe lever (see
previous section) was **never the discriminator at this gate**; it becomes
relevant only once instance init crosses to the host (info-ring exchange).

Source dissection (vendored tree verified byte-identical lineage with the
built SRC; NOTE: xsrc-smol "Mesa 21.3.7" actually carries a **modern venus
layout** — `vn_renderer_virtgpu.c`, sync-queue era, bundled `drm-uapi/` with
NetBSD's 1-based param numbering — the GLX-safe reason): venus virtgpu init
order = open_device → **init_params** → init_capset → init_context. Two hard
gates in `init_params` (`vn_renderer_virtgpu.c:1431-1455`):

1. `required_params[]` demands `VIRTGPU_PARAM_CROSS_DEVICE` (=5) non-zero.
   NetBSD's getparam switch: `value = 0; /* resource uuid not ported in this
   tree */`. Hard zero → "required kernel param 5 is missing" → -3.
2. `VIRTGPU_PARAM_MAX_SYNC_QUEUE_COUNT` — mesa `#define`s it **100** when the
   uapi lacks it; NetBSD's switch has no case → `-EINVAL` → val 0 → "no sync
   queue support" → -3. Latent behind gate 1.

Both fire pre-host, matching every observation (loader silence, lvp
no-effect, rc=-3 stable across A2c'/A2d2). Diagnostic tools built for
confirmation: `venus-ref/getparams.c` (v2, md5 27128be4 — v1 was a master
artifact bug: `.value` is a USER POINTER the kernel writes through; leaving
it NULL → EFAULT; v2 poisons the buffer 0xEE so failed-ioctl reads print
0xEEEE…, unmistakable from a legit zero) and `VN_DEBUG=INIT` (venus debug
env → vn_log to stderr).

**RULING (pre-committed on source evidence, boot confirmation pending):**
kernel does NOT get lied to. **SRCPATCH #2** to the xsrc-smol mesa series
(beside the uname-branding patch #1): relax exactly these two init gates —
drop CROSS_DEVICE from `required_params[]` (no cross-device interop in this
stack; resource uuid unported; venus enumeration never uses it) and soften
the sync-queue gate to `max_sync_queue_count = getparam(...)` (zero = no CS;
the sync-queue consumers are device/CS-level sites only — batch :537,
renderer_info :1364 — NOT the instance+enumerate path that is this
milestone). Kernel-side real support (uuid for param 5; param 100 +
sync-queue ctrl forwarding) = A3 items for Pierre. A2f after patch =
incremental ninja rebuild → `venusicd-v2.tgz` (v1 artifact preserved for
A3) → probe with lvp lever ON: past these gates, init DOES cross to the
host (info-ring blob + device_info), where the nested-host lavapipe bypass
first becomes load-bearing.

Transport note (A2E2): GPGATE's ~400 B one-liner hit the known INLOSS
family (command body dropped, newline survived → bare prompt, zero output,
REC1 liveness instant). Countermeasure now structural: GPGATE split into
fetch+md5 / compile+run (each < 200 B) — two attributable gates instead of
one ambiguous one. If the SPLIT form sees the same zero-output event, the
drop window itself becomes the subject: hold, no boot-firing into it.

## 2026-12-29 deep night: wire-format generational wall — ICD goes upstream Mesa

A2F5 ran the SP2-patched chain green end-to-end (31 gates, `venusicd-v2.tgz`
md5 87c1fd91c9c6bc54217161bd063775c5, 275,120 B — v1 preserved beside it;
the pair is itself the artifact lineage of the wall crossed) and the probe
crossed BOTH relaxed gates, dying one step later at the first genuinely
boundary-crossing field:

    MESA-VIRTIO: debug: wire format version 1 != 0
    vn_CreateInstance: VK_ERROR_INITIALIZATION_FAILED

Decode (vendored source + upstream history): `vn_instance_init_renderer`
compares the HOST's `wire_format_version` (from the venus capset, filled by
virglrenderer at offset 0 of `virgl_renderer_capset_venus`) against the
ICD's GENERATED constant — `venus-protocol/vn_protocol_driver_info.h:
vn_info_wire_format_version() { return 0; }` with `vk_xml 1.2.182`, the
2022-era venus-protocol generation. Host `libvirglrenderer1` 1.1.0-2 carries
the venus-protocol-1.0 **stable wire-format-1** generation (the bump
happened with venus-protocol 1.0, mid-2024; mesa later made requiring the
stable format an early check). Generations differ → not a constant to bump:
wire 0 vs 1 means different serialization layouts; lying either side
corrupts at the first command.

Two host facts corrected on the way: (1) Debian trixie's `libvirglrenderer1`
**has venus compiled in** — every A2 boot's capset id 4 comes from the
system library; the M2-era "venus compiled out, LD_PRELOAD our build" recipe
is stale (no preload exists in any current driver/glboot — grepped). (2)
**xsrc trunk == netbsd-11** for `src/virtio` (git-diff empty): NetBSD's
vendored "Mesa 21.3.7" is wire-0 generation across all local branches and
cannot pair with current virglrenderer — an A3 headline item for Pierre.
Upstream doc cross-check (docs.mesa3d.org drivers/venus): modern venus
kernel params = {3D_FEATURES, CAPSET_QUERY_FIX, RESOURCE_BLOB,
HOST_VISIBLE, CONTEXT_INIT} — **no CROSS_DEVICE** (validates SRCPATCH #2a
against upstream's current thinking), and lavapipe 22.1+ is an explicitly
supported venus host backend (the lvp lever is legitimate, not a hack).

**RULING: no host downgrade** (qemu links the 1.1-era API incl.
`resource_get_info_ext`; would risk the secured GLX stack), **no constant
lie** (layout mismatch). **The ICD moves up a generation: upstream Mesa
25.0.7** — wire-1, C-only venus, contemporaneous pairing with host
virglrenderer 1.1.0, conservatively chosen from reachable sources.
Fetch saga (host has partial net: no IPv6 route, `archive.freedesktop.org`
does not resolve at all — names on the Fastly v6 block fail silently):
official mirrors probed (osuosl 404-path, dri/ftp.freedesktop dead ends) →
**Debian pool serves the verbatim upstream orig tarball**
(`deb.debian.org/debian/pool/main/m/mesa/mesa_25.0.7.orig.tar.xz`, sha256
cross-checked against the upload's `.dsc`). Release tarballs inline the
venus-protocol submodule content — GitHub codeload archives do NOT, so the
official orig is the only clean lineage (no unofficial mirrors, A3 purity).

Next: host-side audit of 25.0.7 source (generated wire-format constant,
required_params list, sync-queue gate presence, SRCPATCH #1 branding site,
meson flags + toolkit compat) → A2G spec = the proven full-chain driver
lineage with SRC swapped to 25.0.7 + ported patch set + adjusted flags.
SRCPATCH #2 may shrink (no CROSS_DEVICE in modern list) or shift (sync-queue
gate) — audit decides, spec will say.

## Wire reality check: ring_idx fences + the fence-feedback wall (2026-12-31, A2G campaign)

Sections 2.2/2.4 above describe ring-indexed fences as if `ring_idx` rode
the control header.  It does NOT: `sys/dev/pci/viogpu.h` `virtio_gpu_ctrl_hdr`
carries `fence_ctx`/`fence_id` but **no `ring_idx` member**, and `viogpu.c`
builds that header kernel-side — so the wire ring_idx is always 0 no matter
what the command ring does, and the per-context `base_fence_ctx + ring_idx`
identity silently collapses to ring 0.  This is a spec-vs-implementation
gap, not a runtime regression (single-ring submit works; multi-ring fence
identity is dead on the wire).

Consequence for venus: the guest ICD's fence-feedback-slot wait branch
(Mesa 25.0.7 `vn_GetFenceStatus`) depends on host-written feedback slots
whose marking machinery rides the ring_idx channel — it can never mark in
this transport, and the wait is an honest local poll that never sees a
signal.  vtest stays green because its timed submits land on ring 1, where
vkr's sync leg marks the timeline locally after the host wait; the boot's
dEQP-style queue timeline sits on a ring whose slots nothing in this
transport can ever mark.  virtio-gpu also carries no fence-FD transport,
so the import branch never fires (fd<0 on every CreateFence).

**Required workaround:** launch venus guests with `VN_PERF=no_fence_feedback`
(Mesa 25.0.7: single comma-list `VN_PERF` var — the per-option
`VN_PERF_*` form does not exist and silently no-ops).  It disables the
feedback slot so fence status becomes a `vkGetFenceStatus` host round-trip
through the proxy, which works end-to-end (validated to 256/256 compute on
manolin, ledger entries 36-40).  The proper fix is the kernel-side header
gap (add ring_idx to the ctrl hdr + stamp + ICD channel), tracked as the
transport limitation on the 3090 rollout list.
