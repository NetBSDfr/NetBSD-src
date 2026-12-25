# Kernel contribution guide — NetBSD / smolBSD (`supasmol`)

Codified rules for writing kernel code and device drivers in this
repository. Written 2026-12-24 from `share/misc/style` (v1.77) and a
systematic read of `sys/` in the `supasmol` checkout. Every claim is
anchored to a `file:line` in `$SRC` (this `NetBSD-src/` kernel source
checkout). Where the tree disagrees with "NetBSD as documented on the
web or remembered from -current", **the tree wins** — traps are
marked ⚠.

## 1. The tree, fingerprinted

- Branch chain: `netbsd-11` → `netbsd-smol-11` → `supasmol` (x86/evbarm
  product) and `supasmol-wasm` (wasm arch, 130 commits ahead). Work
  lands on `supasmol` unless it is wasm work.
- Vintage: `sys/conf/files,v 1.1315.2.1` — netbsd-11 branch era
  (≈10.99). It is **not** today's -current and **not** 9.x. Several
  APIs that -current docs show (or that OpenBSD has) do not exist
  here. §10 is the anti-pattern list; check headers before trusting
  memory.
- Upstream base text is sacred: `sys/arch/x86/conf/MICROVM.common` and
  other shared upstream files are kept at **exact upstream text**
  (commit `8c507790433` message); fork scope lives only in the fork's
  own configs and files (§6).

## 2. Style — the KNF digest that matters for kernel code

From `share/misc/style`; run `indent(1)` with
`share/misc/indent.pro` as a helper, never as an authority.

- Header order: `/* $NetBSD$ */` (or the versioned keyword) first,
  blank line, copyright block, then includes. Kernel files lead with
  `#include <sys/cdefs.h>` **alone on its line**, then
  `<sys/param.h>`, and the rest sorted lexicographically, grouped by
  subdirectory (`sys/`, then `dev/`, `net/`, ...). Local includes in
  `"quotes"`. No transitive-include reliance; forward-declare struct
  tags used only through pointers.
- Comments: `/* single */`, multi-line as real sentences in real
  paragraphs; `/* VERY important */` capitals for the critical ones.
- 80 columns; tabs for indent levels, continuation indented 4 (or
  aligned under the open paren); braces: K&R — function opening brace
  **in column 1**, everything else's brace on the same line.
- Space after `if/for/while/switch/return`; none after a function
  name; unary tight, binary spaced; `sizeof(x)` parenthesized with no
  space; `return x;` unparenthesized.
- `for (;;)` for forever loops; `/* FALLTHROUGH */` and
  `/* NOTREACHED */` comments in switches; don't indent `case`.
- No typedefs for struct/union types (`struct foo *`, never
  `foo_t`); typedefs only for function pointers, arithmetic aliases,
  and truly context-dependent types. `uintN_t`, not `u_intN_t`.
- Macros: CAPS, parenthesized, `do { ... } while (/*CONSTCOND*/0)`
  for multi-statement; right-justified backslashes.
- Struct members: grouped by use, then size, then alphabetical;
  one per line; meaningful prefix in softcs (`sc_`). Bitfields
  discouraged.
- `p == NULL` tests (never `!(p = f())`); `!` only for booleans
  (`*p == '\0'`, not `!*p`); no casting malloc-family returns;
  `sizeof(*p)` over `sizeof(type)`.
- Kernel has no `err/warn(3)`; driver entry points return `int error`
  = positive errno (return ENXIO/EINVAL directly; no `u.u_error`
  anywhere in `sys/`).

## 3. File headers and the license convention

Two-tier, enforced by convention (and scripted in
`wasm-build/license_apply.py`, modes append/restore/prepend — reuse
it, don't hand-roll):

1. **smolBSD-authored C file** → `/* $NetBSD$ */`, blank line, then
   the BSD-2 block "Copyright (c) 2026 The smolBSD Project" — copy it
   verbatim from `sys/dev/virtio/virtio_input.c:1-30` (identical in
   `virtio_snd.c`). After the license, a **design comment**: what the
   device is, queues, mapping — `virtio_input.c:32-41` is the model.
2. **Config-style/hash files, fork Makefile.inc** → one-line
   `# smolBSD project` attribution only.
3. **Modified upstream file** → KEEP the versioned
   `$NetBSD: ...,v X.Y date author Exp $` keyword and upstream
   copyright; add the smolBSD block below if the fork contributes
   substantial code. Never claim smolBSD authorship of verbatim
   upstream code. `sys/dev/pci/viogpu.c` (upstream, fork-modified)
   keeps the NetBSD-Foundation header — the model.

Docs (this directory) carry **no** license header. Never put absolute
paths (`/home/...`, `/work`) in files, commit messages, or examples —
use `$SRC` / relative `NetBSD-src/...` anchors.

## 4. Autoconf: how a device comes to exist

NetBSD autoconf = compile-time config tables + runtime match/attach,
implemented in `sys/kern/subr_autoconf.c`. Key types (this tree —
`struct device` is in `sys/sys/device_impl.h:124-181`, **not**
`device.h`; drivers use accessors, not `dv_*` directly):

- `struct cfdriver` — one per driver: `cd_name`, `cd_ndevs`,
  `cd_devs`, `cd_class`. **No `cd_major`** — major numbers are gone.
- `struct cfdata` (`device.h:325-333`) — one per config line: unit,
  flags, locators (`cf_loc[]`), state.
- `struct cfattach` (`device.h:370-383`) — plain function pointers
  `ca_match / ca_attach / ca_detach / ca_activate / ca_rescan /
  ca_childdetached` + `ca_devsize` (softc size, auto-allocated).
- Signatures (no `cfmatch_t`/`cfdetach_t` typedefs here):

  ```c
  int  foo_match(device_t parent, cfdata_t cf, void *aux);
  void foo_attach(device_t parent, device_t self, void *aux);
  int  foo_detach(device_t self, int flags);   /* DETACH_FORCE/QUIET/SHUTDOWN/POWEROFF, device.h:409 */
  int  foo_activate(device_t self, devact_t act);  /* usually NULL */
  ```

- Declaration macro (214 uses; the old 3-arg `CFATTACH_DECL` is gone,
  and **NetBSD has no OpenBSD-style `DEV_MATCH/DEV_ATTACH` macros** —
  don't write them):

  ```c
  CFATTACH_DECL_NEW(foo, sizeof(struct foo_softc),
      foo_match, foo_attach, foo_detach, NULL);   /* sys/sys/device.h:386 */
  ```

  `CFATTACH_DECL2_NEW`/`_DECL3_NEW` add rescan/childdetached hooks and
  `ca_flags` (`CFATTACH_DECL3_NEW` always ORs `DVF_PRIV_ALLOC`, which
  auto-allocates the softc into `device_private`).
- Accessors (`device.h:595-611`): `device_unit`, `device_xname`
  (already includes the unit — print `"%s"`, never `"%s%d"`),
  `device_parent`, `device_private`, `device_is_a`, `device_lookup`,
  `device_is_active`.
- Bus-side runtime API: `config_found` (probe children, e.g. each PCI
  function), `config_search` (attach children from cfdata rows),
  `config_attach(cf, parent, CFARGS_*)`-era calls per this tree's
  `device.h:542-576`; `config_detach(child, flags)`,
  `config_detach_children(self, flags)` — a bus `*_detach()` calls
  the children version **first** (22 examples, e.g.
  `sys/dev/pci/auich.c:708`).
- Match return values: 0 = no, else priority; the pseudo-returns
  `QUIET / UNCONF / UNSUPP` (`device.h:448-450`) tune printing.

### Printing

`aprint_naive` (the `config(8)`-style "foo0 at bus?..." line, buses
only), `aprint_normal` / `aprint_verbose` / `aprint_error` and their
`*_dev(dev, fmt, ...)` variants which prepend `name%d:` — declared in
`sys/systm.h:249-259`; `_dev` forms dominate `sys/dev/pci` (454 uses
vs 7 bare `printf("%s: ")`). This fork additionally has
`device_printf(dev, ...)` (`systm.h:261`, `kern/subr_prf.c:1235`) —
fine for runtime messages in fork drivers; `aprint_*_dev` remains the
attach-path idiom. Interrupt-string convention: build
`char intrstr[PCI_INTRSTR_LEN]`, print "..., irq %s" at attach end.

## 5. Driver anatomy — the canonical skeleton

Model files: `sys/dev/virtio/virtio_input.c` (fork-authored, newest),
`sys/dev/pci/viornd.c` (smallest full PCI-ish driver),
`sys/dev/pci/pcscp.c` (classic I/O-port PCI driver),
`sys/dev/fdt/ns8250_uart.c` (FDT). Order inside a new `.c`:

1. `/* $NetBSD$ */`, license, design comment (§3).
2. Includes: `<sys/cdefs.h>` alone; then
   `<sys/param.h> <sys/bus.h> <sys/device.h> <sys/intr.h>
   <sys/kernel.h> <sys/systm.h>` + subsystem headers
   (`virtio_input.c:43-59`).
3. Driver-private register/command defines
   (`virtio_input.c:61-75` style).
4. `struct foo_softc { device_t sc_dev; ... }` — first member
   convention keeps `sc_dev` handy even though `device_private()`
   carries it.
5. `static int foo_match(...)`, `static void foo_attach(...)`,
   prototypes at top; `CFATTACH_DECL_NEW` right after the softc or
   the prototypes (`virtio_input.c:297`).
6. `attach()`:
   - `struct foo_softc *sc = device_private(self);`, `sc->sc_dev = self;`
   - cast `aux` to the bus attach args (`struct pci_attach_args *pa`,
     `struct fdt_attach_args *faa`, `struct virtio_attach_args *va`);
   - get bus softc via `device_private(parent)` (e.g. virtio sc for
     `virtio_alloc_vq`/`virtio_submit` style APIs);
   - map registers, allocate DMA, establish interrupt **in order**,
     each failure `aprint_error` + `return` (attach is `void` — it
     never fails "upward"; a failed attach just leaves the device
     unattached);
   - unwinding uses a `goto fail_1/fail_2...` ladder, each label
     releasing one resource (`pcscp.c:312-322`, DMA version
     `auich.c:1455-1491`);
   - finish with `aprint_normal` summary resuming the "foo0 at pci0:
     ..." line, then create children (`config_found_smq`-era per this
     tree, e.g. `audio_attach_subdevs`/`wsdisplay` attachment in
     `viosnd`/`viogpu`).
7. `detach()`: stop activity (`xxx_disable_intr`, `callout_halt`,
   `kthread_join` if MUSTJOIN), `config_detach_children` if a bus,
   release in reverse order, return 0; `EBUSY` unless
   `flags & DETACH_FORCE` when resources are held open.

Softc naming: `sc_` prefix; per-device state in the softc; global
lists via `LIST_HEAD` at file scope.

## 6. config(8) wiring: `files.*` grammar and gating

Parser: `usr.bin/config/gram.y`. A driver needs three things wired in
the right file (e.g. `sys/dev/virtio/files.virtio:12-14`, verbatim):

```
device vioinput: wskbddev, wsmousedev
attach vioinput at virtio with vioinput
file dev/virtio/virtio_input.c vioinput
```

- `device <n>: comp, comp { [loc = def] }` declares the cfdriver and
  attributes/locators it plugs into (`ether`, `ifnet`, `wskbddev`,
  `wsdisplaydev`...). Locators get generated names in
  `locators.h` (`PCIBUSCF_BUS` etc., used as `cf->cf_loc[...]`).
- `attach <drv> at <bus> [with <attachname>]` — one row per
  attachment site; `attachname` matters when one source attaches at
  several buses (`CFATTACH_DECL_NEW(vioinput, ...)` matches the
  `with` name).
- `file <path> <component> [needs-flag|needs-count]` — the source is
  compiled **only if** some config actually selects the component.
  `needs-flag` gates on a `options`; `needs-count` gates on device
  count.
- `defflag opt_foo.h A B` / `defparam` declare options; `define`
  declares attribute-only components (`conf/files:362`).
- Inclusion order (`gram.y:1358-1386`): `files.${MACHINE}`, subarch,
  `${MACHINE_ARCH}`, then `conf/files` — automatic. **Bus files are
  not automatic**: `arch/amd64/conf/files.amd64:99` explicitly
  `include "dev/pci/files.pci"`. New subsystem dirs must be included
  from somewhere (e.g. `conf/files:909` includes
  `dev/virtio/files.virtio`).
- Upstream `device`/`file` lines are fork-pristine: adding a new
  driver means adding lines to the appropriate `files.<subsys>` is OK
  **only** as a new line (it's inert without an attach line); the
  gate that turns it on is the **`foo* at bus?` line in a kernel
  config**, never an edit to a shared `*.common` / upstream
  `*.config` file.

### smolBSD config topology (the fork's rule)

Chain: `arch/x86/conf/MICROVM.common` ← `arch/amd64/conf/MICROVM` ←
`SMOL` ← `SMOLX`. i386 has `SMOL` only (synced from amd64 — the
`sync i386 with amd64` habit, then narrow: expect widen/narrow
commit pairs). `evbarm/conf/SMOL` carries a marked tail
"`# --- smolBSD aarch64 additions (NOT for upstream MICROVM) ---`".

- **Scoping = plain attach lines in SMOL configs + config(8)
  last-match-wins.** `MICROVM.common` keeps upstream `no viogpu*`;
  `SMOLX:21-27` re-enables `viogpu* at virtio?` *after* the include
  with a comment explaining last-match-wins (commit `8c507790433`).
- There is **no** `files.SMOL`, no SMOL `defflag`, no `#ifdef SMOL`
  anywhere (`git grep SMOL sys/conf sys/arch/*/conf/files.* sys/dev/*/files.*`
  = 0 hits). Don't invent one.
- Rule of thumb: driver useful in microvm console world → attach in
  `SMOL`; needs the GPU/audio/X stack → `SMOLX` (amd64-only, also in
  publishing via `kup.sh`). Every fork-added config line has a
  rationale comment — copy that discipline (SMOL's SYSVSHM block
  explains Xorg's fatal shmget SIGSYS; SMOL's COMPAT_100 explains
  Go's `__kevent50`).
- Debug options are **commented out with a reason**, not deleted
  (`# options LOCKDEBUG` + why, SMOL:7).
- If a fork driver needs wscons symbols, the *configs that attach it*
  must also enable `wskbd*/wsmouse*/wsmux` (SMOL:23 comment) —
  link-time coupling, config-visible.

## 7. Bus front-ends

### PCI (x86)

Includes `<dev/pci/pcireg.h>`, `<dev/pci/pcivar.h>`.

- Matching is a **compat table**, not the ancient `PCI_DEVICE_MATCH`
  (0 hits in this tree — it was removed upstream long ago):

  ```c
  static const struct device_compatible_entry compat_data[] = {
      { .id = PCI_ID_CODE(PCI_VENDOR_QUMRANET, PCI_PRODUCT_QUMRANET_VIRTIO) },
      DEVICE_COMPAT_EOL
  };                                   /* struct: sys/sys/device.h:178-189 */
  static int
  foo_match(device_t parent, cfdata_t cf, void *aux)
  {
      return pci_compatible_match(aux, compat_data);   /* pcivar.h:335 */
  }
  ```

  Subsystem variants `pci_compatible_match_subsys` (`pcivar.h:340`);
  FDT analogue `of_compatible_match(phandle, compat_data)` with
  `.compat = "vendor,device"` strings.
- Registers: `pci_mapreg_map(pa, PCIR_BAR(n), PCI_MAPREG_TYPE_MEM|...,
  0, &iot, &ioh, &sz, NULL)`; print with `pci_aprint_devinfo(pa,
  NULL)` (or `_fancy`).
- Interrupts (x86 still uses the MD scalar handle
  `pci_intr_handle_t` = `intr_handle_t`,
  `arch/x86/include/pci_machdep.h:45`):

  ```c
  if (pci_intr_map(pa, &ih)) { aprint_error(": couldn't map interrupt\n"); return; }
  intrstr = pci_intr_string(pa->pa_pc, ih, intrbuf, sizeof(intrbuf));
  sc->sc_ih = pci_intr_establish_xname(pa->pa_pc, ih, IPL_BIO,
      foo_intr, sc, device_xname(self));        /* pcivar.h:405; adv_pci.c:214-227 */
  if (sc->sc_ih == NULL) { aprint_error_dev(...); return; }
  ```

  `pci_intr_establish_xname` is the preferred form in-tree. MPSAFE:
  `pci_intr_setattr(pc, &ih, PCI_INTR_MPSAFE, true)` (`pcivar.h:447`,
  used by `virtio_pci.c:987`). Multi-vector (MSI/MSI-X) code stores
  `pci_intr_handle_t *sc_ihp` and releases with `pci_intr_release`
  (`dev/pci/virtio_pci.c:110,1188`) via the `pci_intr_alloc` API —
  only reachable on `__HAVE_PCI_MSI_MSIX` ports (x86 INTx path
  differs; check what the exemplar you copy compiles to here).
  ⚠ Interrupt handlers return **`int`** (1 = ours, 0 = stray) in this
  tree (`dev/pci/if_vioif.c:1921`); -current's `void` handlers are
  not this API.

### FDT (evbarm/aarch64 side)

The old `platform` bus is gone. `struct fdt_attach_args {
faa_name, faa_bst, faa_dmat, faa_phandle, faa_quiet }`
(`sys/dev/fdt/fdtvar.h:54-60`); `attach foo at fdt`
(`dev/fdt/files.fdt:15-17`). Resources come from the phandle:
`fdtbus_get_reg(ph, 0, &addr, &size)`, `of_getprop_uint32`,
`fdtbus_intr_establish_xname` + `fdtbus_intr_str`
(`dev/fdt/ns8250_uart.c:120-166`).

### virtio (the fork's bread and butter)

MI core `sys/dev/virtio/virtio*.c` + transport `dev/pci/virtio_pci.c`
/ `virtio_mmio.c`; driver-side API in `dev/pci/virtiovar.h` (vq
alloc, ring submit/kick, config-space reads); device ids in
`virtioreg.h`. `viocon.c` / `virtio_input.c` / `virtio_snd.c` are the
fork's three model virtio drivers; `viornd.c` shows the DMA-heavy
shape (`aprint_error_dev(sc->sc_dev, "can't alloc dmamem: %d\n",
error)`).

## 8. Kernel API — what to call, from which header

Verified against this tree; each ⚠ is a divergence from what you may
remember of -current.

**Memory** — `sys/kmem.h`: `kmem_alloc(size, KM_SLEEP|KM_NOSLEEP)`,
`kmem_zalloc`, `kmem_free`; `kmem_intr_alloc` (interrupt context),
`kmem_asprintf/strdup/strfree`, `kmem_tmpbuf_alloc`. ⚠ no
`kmem_alloc_canfail`. Fixed-size hot objects → `pool(9)`
(`sys/pool.h:305-319`): `pool_init / pool_get(PR_WAITOK|PR_NOWAIT) /
pool_put`, `pool_create(PR_WAITOK)`, `pool_destroy`, drain hooks;
`pool_cache_*` for per-CPU caching. KVM virtual-address maps only:
`uvm_km_alloc/uvm_km_free` (`uvm_extern.h:702`) — drivers almost
never reach past kmem/pool.

**DMA** — prototypes in `sys/sys/bus_proto.h` (⚠ not `bus.h`): the
canonical four-step, each step with a matching unwind label
(`dev/pci/auich.c:1455-1491`):

```c
bus_dmamem_alloc(dmat, size, alignment, 0, segs, nsegs_max, &nsegs, BUS_DMA_WAITOK);
bus_dmamem_map(dmat, segs, nsegs, size, &kaddr, BUS_DMA_WAITOK|sc->sc_dmamap_flags);
bus_dmamap_create(dmat, size, nsegs, size, 0, BUS_DMA_WAITOK, &map);
bus_dmamap_load(dmat, map, kaddr, size, NULL, BUS_DMA_WAITOK);
/* sync before device read/write: BUS_DMASYNC_PREREAD / PREWRITE / POSTREAD / POSTWRITE */
```

Zero the buffer before first device-visible write; check returned
`segs[0].ds_addr` against the device's address width. Bus-space I/O:
`bus_space_read_1/2/4/8`, `write_*`, `_stream_` variants,
`bus_space_barrier(t, h, off, len, flags)` — prototyped in
`sys/bus_proto.h` (⚠ `sys/bus_space.h` doesn't exist; types in
`machine/bus_defs.h`; interposition via `struct bus_space_overrides`,
`sys/bus.h:101-119`). Ordering: `membar_producer/consumer/acquire/
release/sync` in `sys/atomic.h:184-193` (⚠ no `sys/membar.h`;
`membar_enter/exit` deprecated).

**Locking** — `sys/mutex.h:188-208`: `mutex_init(mtx, type, ipl)`
(⚠ the 3rd arg is a raw `IPL_*`, not `CVS_*`), `mutex_enter/exit/
tryenter/owned`, `mutex_destroy`; `MUTEX_DEFAULT` is the endorsed
type; spin behaviour comes from the ipl (IPL_HIGH ⇒ spin) or the
explicit `mutex_spin_enter/exit` pair; dynamically allocated locks
via `mutex_obj_alloc(MUTEX_DEFAULT, IPL_NONE)` + `mutex_obj_hold`.
⚠ no `spinlock_t`. Readers/writers: `rw_init(krwlock_t *)`,
`rw_enter(&lk, RW_READER|RW_WRITER)`, `rw_exit`, `rw_obj_alloc`.
Condvars: `cv_init(&cv, "name")`, `cv_wait/cv_wait_sig/
cv_timedwait/cv_signal/cv_broadcast` — always with the lock held;
idiom `while (!cond) cv_wait(&cv, &lk);` (⚠ no `cv_broadcastpr`).
Sleepable waiters prefer `pserialize(9)`, `pslist`, `psref` (all in
`sys/`) for read-mostly hotpaths — modern drivers use them heavily.
IPL aliases (`sys/intr.h:82-94`): keep writing `IPL_BIO/IPL_NET/
IPL_TTY` (→IPL_VM), `IPL_AUDIO/IPL_CLOCK` (→IPL_SCHED),
`IPL_SERIAL` (→IPL_HIGH) — matches 100s of in-tree call sites.
Hard rule: at IPL_VM+ no sleeping, no `kmem_sleep`-style allocations
(use `kmem_intr_*`), and never `printf` from a spin context.

**Interrupts** — top half minimal: ack device, `return 1`, defer
(see next). Barrier idiom in modern NIC drivers: `xc_barrier(0)`
(`sys/xcall.h`; `if_vioif.c:431`). Establish APIs per bus (§7).

**Deferred work** — `softint_establish(SOFTINT_NET|SOFTINT_MPSAFE,
fn, arg)` + `softint_schedule` (`sys/intr.h:45-68`). Workqueues: ⚠
this tree's `workqueue(9)` is the *reduced* one (`sys/workqueue.h` is
61 lines): one `struct work` slot, callback bound at create:

```c
workqueue_create(&wq, "name", cb /* void (struct work *, void *) */,
    cb_arg, PRI_NONE, IPL_SOFTNET, WQ_MPSAFE);   /* :54 */
workqueue_enqueue(wq, &wk, NULL);                /* one outstanding item */
workqueue_destroy(wq);                           /* drains */
```

⚠ no `work_create/work_enqueue/WORKQ_DEFAULT` — those are -current.
Timers: `callout_init(&ch, CALLOUT_MPSAFE)`,
`callout_reset(&ch, hz, fn, arg)` or `callout_schedule(&ch, hz)`
(both exist), `callout_stop` / `callout_halt(&ch, lk)` before freeing
state, `callout_destroy` in detach (`sys/callout.h:111-123`).

**Threads** — ⚠ old signature (`sys/kthread.h:54`):
`kthread_create(PRI_NONE, KTHREAD_MPSAFE|KTHREAD_TS, NULL, fn, arg,
&lwp, "name")`; `kthread_exit(0)` at the body's end;
`KTHREAD_MUSTJOIN` ⇒ must `kthread_join()` before freeing state.
⚠ no `kthread_park/kthread_should_park` — park-loop threads are
mutex + condvar (`kern/kern_kthread.c:183`).

**Printf** — `printf` (`systm.h:284`), `printf_nolog` (stats that
must not spam logs), `device_printf`, `aprint_*_dev`. ⚠ `kprintf` is
the internal engine under `kprintf_lock()` — not a driver API.
`DPRINTF` convention (runtime-toggleable):

```c
#ifdef FOO_DEBUG
static int foo_debug = 1;
#define DPRINTF(f) do { if (foo_debug) printf f; } while (/*CONSTCOND*/0)
#else
#define DPRINTF(f) ((void)0)
#endif                          /* dev/pci/vioscsi.c:47-52; calls: DPRINTF(("%s: enter\n", __func__)) */
```

**User copies** — `copyin/copyout/copyinstr/copyoutstr`
(⚠ declared in `sys/systm.h:361-376`, there is no `copyfunc.h`);
`ioctl_copyin/ioctl_copyout` helpers; fault-safe `ucas_*/ufetch_*`
for probing user pointers. `char *` buffers sized via the ioctl's
struct; validate lengths before copying (`min(len, sizeof kbuf)`).

**Sysctl** — per-device: keep `struct sysctllog *` in the softc;
`sysctl_createv(&log, 0, NULL, &node, CTLFLAG_READWRITE,
CTLTYPE_INT, "name", SYSCTL_DESCR("..."), NULL, 0, &sc->sc_x, 0,
CTL_HW, CTL_CREATE, CTL_EOL)` and `sysctl_destroylog` on detach
(`dev/pci/if_vioif.c:962-996`). Boot-time subtrees: `SYSCTL_SETUP()`
(`sys/sysctl.h:1076`; example `dev/firmload.c:118`).

**Modules** — none. ⚠ No `sys/modules/`, no `MODDEV/DEF_MODULE`, no
`struct modcmd` in this tree: everything is built-in via `files.*` +
config attach lines. Do not write module Makefiles.

## 9. Idioms checklist (what "recent NetBSD" looks like in-tree)

- `SLIST/LIST/TAILQ_*` from `sys/queue.h` (no CIRCLEQ);
  `*_FOREACH_SAFE` for delete-while-iterating; `sys/tree.h` for
  ordered maps.
- Atomics `sys/atomic.h`: void `atomic_inc_uint` vs `_nv` returning
  new; **`atomic_cas_*` returns the OLD value** (compare against your
  expectation); acquire/release via `atomic_load_acquire/
  atomic_store_release`; `__predict_false()` on error/cold paths.
- `__arraycount(a)`, `__predict_true/false`, `__unused`,
  `__diagused` (vars used only by KASSERTs), `__printflike`,
  `__read_mostly`/`__cacheline_aligned` (`cdefs_elf.h:245`).
- `bool` (via `sys/types.h`), not `boolean_t`, in new code.
- `KASSERT()` with `mutex_owned()` guards; `CTASSERT` for layout
  pins (`kern/subr_workqueue.c:308` pins `struct work`).
- `once()`/`ONCE_DECL` for one-shot init; `kern/once.c`.
- `sys/pcq.h` per-CPU queues for hot object recycling
  (`pcq_create(n, KM_SLEEP)` / `pcq_put`, `if_vioif.c:1521,843`).
- Attach must survive `ksyms`-less kernels; options-visible knobs via
  `options`/`defflag`, runtime knobs via sysctl — never a hardcoded
  compile-time constant a user should tune.
- Power: PMF hooks via `config_pm_*` only if the bus supports PM;
  SMOL configs don't exercise suspend — don't add PMF complexity
  speculatively.

## 10. Things that DO NOT exist here (do not write them)

Verified absent (0 hits tree-wide) — each of these is either
OpenBSD, or NetBSD -current post-dating this branch, or folklore:

| Don't write | It is | Do instead (here) |
|---|---|---|
| `DEV_SETUP/DEV_MATCH/DEV_ATTACH` (`dev/device_functions.h`) | OpenBSD 7.7+ | `CFATTACH_DECL_NEW` |
| `PCI_DEVICE_MATCH/PCI_CLASS_MATCH`, `struct pci_cfdata` | old NetBSD, removed | `compat_data` + `pci_compatible_match` |
| `CFDETACH_*` | old NetBSD | `DETACH_FORCE/QUIET/...` |
| `cd_major`, `dv_subunit`, `cfmatch_t` | removed | accessors |
| `CVS_*` in `mutex_init` | -current | raw `IPL_*` |
| `kthread_park/kthread_should_park` (kernel) | -current | mutex + condvar |
| `work_create`, `WORKQ_DEFAULT` | -current | reduced `workqueue_create` |
| `kmem_alloc_canfail`, `pool_create_rool` | -current / OpenBSD | `KM_NOSLEEP` / classic pool |
| `sys/bus_space.h`, `sys/membar.h`, `sys/copyfunc.h` | moved/gone | `sys/bus_proto.h`, `sys/atomic.h`, `sys/systm.h` |
| `platform_bus`, `ofbag`, `platform_probe_attach_params` | replaced | FDT bus (`fdtvar.h`) |
| `sys/modules`, `MODDEV`, `lkm` | removed | built-in via `files.*` |
| `void` interrupt handlers | -current | `int` handler, return 1/0 |
| `u.u_error`, `errno` in kernel | myth | return positive errno |

If a feature genuinely needs a -current-only API, backport the
smallest MI piece in its own commit and say so in the message — don't
compile against a header that isn't there.

### Mount-point and root-lookup traps (hard-won building pivot_root, 2026-12)

| Don't assume | Behavior here | Do instead |
|---|---|---|
| `namei_simple_user` / `NSM_FOLLOW_*` can name a mount point | every lookup crosses trailing mounts; the covered vnode is never returned (`NSM_FOLLOW_KEEPMOUNT` is a -current flag, absent here) | `NDINIT(..., FOLLOW \| LOCKLEAF \| NOCROSSMOUNT, pb)`; the mount is then `vp->v_mountedhere` |
| a held vnode lock is safe across a later lookup | lookup locks components of its own path, and vnode locks here are rw-locks: re-locking on the same lwp panics `rw_vector_enter: locking against myself` | drop locks before lookups that can traverse the held vnode; retake, then revalidate every invariant the unlock window allowed to change |
| `change_root()` is a pointer swap | it walks cwd→new root (`vn_isunder` → `getcwd_common`, can `getcwd_scandir` and lock directories) | release all vnode locks before calling it; the mount bookkeeping is already consistent by then |
| detaching a mount needs `cache_purge(coveredvp)` | stale entries are those resolving *through* the mount, not entries of the covered vnode | `cache_purgevfs(mp)` (dounmount's op); attach needs no purge |
| root+mounted-root vnodes may be locked together | lookup's cross-mount path takes `VFS_ROOT(mp, LK_NONE)` precisely to avoid two-filesystem lock hold | carry a root *reference*, not a lock; `mount_root()` swaps `rootvnode` with no vnode lock at all |
| `pivot_root` moves only the caller (Linux man page) | `cwdi_rdir` is NULL unless something chrooted (`vfs_mountroot` leaves it so) and namei fetches `rootvnode` live — moving `rootvnode` relocates every default-root process | document the global relocation; explicit-rdir/cwd processes keep the old fs, reachable via putold |
| mount table strings survive a root swap | `umount(8)` and friends match `mnt_stat.f_mntonname`, a snapshot from mount time: after a swap both rows are lies (`root_device on /`, new root still at its pre-pivot path) and umount refuses at the string gate before any unmount(2) | relabel both mounts in the swap: new root `"/"`, old root rendered by `getcwd_common(mp_old->mnt_vnodecovered, rootvnode)` — the caller's putold argument is necessarily a pre-pivot spelling (`/mnt9p/.oldroot`) and can never be the label |
| `MNT_ROOTFS` tracks the root filesystem | `mount_root()` sets it at boot and nothing ever clears it; `sys_unmount` refuses every mount that carries it with EINVAL — a parked old root stays unmountable forever, while a swap that never passes `mount_root()` leaves the live root unguarded | move the marker inside the swap: `mp_old->mnt_flag &= ~MNT_ROOTFS; mp_new->mnt_flag \|= MNT_ROOTFS;` |
| the old root can be discarded by `-f` after a pivot | the old root hosted `/dev/console`: init's inherited fd 0 plus the console device's cached spec vnode pin it — plain `umount` answers EBUSY (correct), `umount -f` hangs in forced disposal with zero output (open investigation) | give the new root its own console (`/dev` on tmpfs, or reopen stdio on the new root's console); plain `umount` then returns 0 by itself. Related: the kernel opens no fds for PID 1 — init that opens no console fd dies as "init died (signal 0, exit N)" on its first `exec` |
| the kernel opens a vnode before reading it | `check_exec` opens the exec main image, but `elf_load_interp` reads the PT_INTERP / `ld.elf_so` vnode without `VOP_OPEN`, and so does every mmap page-in — mount_9p served reads only after `VN_OPEN` and answered the interpreter load with `TREAD` on fid 0 → EINVAL, post-pivot only because that is when the interp lives on puffs | a puffs server must serve `VN_READ`/`VN_WRITE` without a prior `VN_OPEN` (open the fid on demand); never treat open as an invariant of read |

## 11. Build and validate

- x86/evbarm: `./build.sh -T obj/tooldir -m amd64 -u -U kernel=SMOL`
  (and `kernel=SMOLX`), ~10-20 s warm; `-U -u` mandatory combo.
  A config change re-runs `config(8)` automatically; a new
  `files.*` line requires no other plumbing (see `smoldocs/SKILL.md`
  for the operational loop).
- **Every SMOL-affecting change must build on amd64 AND i386 SMOL
  (plus SMOLX when touched)** — the i386 sync rule; evbarm SMOL when
  MI code is involved.
- **build.sh infrastructure is off-limits** (user rule): never edit
  `build.sh`, `share/mk`, `Makefile.kern.inc`, `tools/` Makefiles.
  Tooldir binaries are build *output*; don't hand-place things there.
- wasm side: separate branch `supasmol-wasm`, ad-hoc build via
  `wasm-build/wasm-kernel.sh` (host `config(8)` + clang/wasm-ld),
  never via build.sh; see `wasmrun/HOWTO.md`.
- Runtime checks: boot SMOL/SMOLX under QEMU microvm; `dmesg | grep
  <drv>`; config grammar errors fail fast at `config(8)` time
  (unknown locator / missing attribute). For detach-path confidence
  (if the bus supports config_detach), test `config_detach` from ddb
  or reboot-free module-style cycles only where SMOL supports it.
  ATF: in-tree functional tests live under `regress/sys/*` — a new
  kernel feature may add a shell test there following the neighbor
  layout.
- Never commit: `obj*/`, `sys/*/compile/` output, untracked build
  artifacts (thousands live in the tree), `wasm-build/` intermediates.
  `git status` noise ≠ content; commit explicit paths.

## 12. Commits and review

- Subject: imperative, ≤ ~75 cols, scoped: `SMOL: <subsys>: <what>`
  for SMOL-visible kernel work (`SMOL: viosnd(4): virtio-sound
  driver, restore audio(4) in SMOLX`), plain `amd64:`, `x86:`,
  `kern:` for general work, `supasmol:` for fork-maintenance,
  `smoldocs:` for docs. Man page names with `(4)`.
- Body: causal and evidence-carrying — symptom → why → per-file
  bullets → verification line ("All 7 configs build; SMOLX -I reaches
  the prompt"). Where upstream files were deliberately left pristine,
  say so; it's the highest-value sentence in `8c507790433`.
- Reverts use NetBSD's `Revert "subject"` form.
- One logical change per commit; config gating + driver source + docs
  of the same feature may share a commit only when they can't work
  apart.

## 13. Pre-submission checklist (device driver)

1. Header/license tier correct (§3); design comment present.
2. `CFATTACH_DECL_NEW`, plain `match/attach/detach`, no ⚠ APIs from
   §10 (grep your file against that table).
3. Match = compat table; attach uses `device_private(self)`,
   `device_xname(self)`; failures `aprint_error_dev` + clean `return`
   or `goto fail_N` ladder; no leaked dmamap/kmem on any error path.
4. DMA: alloc→map→create→load order; sync ops around device
   ownership handoffs; buffer zeroed before first device read.
5. Interrupt via `pci_intr_establish_xname` (or the bus equivalent),
   `int` handler returning 1/0, work deferred via softint/workqueue,
   barrier before teardown.
6. Locks: `mutex_init(..., IPL_x)` at the right ipl; `cv_wait` under
   a real mutex; KASSERTs with `mutex_owned` where invariants matter.
7. Detach reverses attach exactly; `callout_halt`/`kthread_join`
   before freeing what their callbacks touch.
8. `files.*` line added inert; SMOL/SMOLX attach line with rationale
   comment; shared upstream files untouched.
9. Builds: amd64 SMOL + i386 SMOL (+ SMOLX, evbarm SMOL if MI);
   boots; `dmesg` shows the expected attach lines.
10. Commit message per §12; no absolute paths; no build artifacts.

## 14. Exemplar map (read these first when writing each kind of thing)

- Fork driver, virtio: `sys/dev/virtio/virtio_input.c` (whole file),
  `sys/dev/virtio/virtio_snd.c` (audio framework hookup).
- Small complete PCI-ish driver: `sys/dev/pci/viornd.c`.
- Classic PCI I/O + DMA + goto-unwind: `sys/dev/pci/pcscp.c`,
  `sys/dev/pci/auich.c` (DMA helper sequence), `sys/dev/pci/adv_pci.c`
  (INTx wiring).
- FDT driver: `sys/dev/fdt/ns8250_uart.c`; bus glue:
  `sys/dev/fdt/simplebus.c`.
- Virtio transport internals: `sys/dev/pci/virtio_pci.c`,
  `sys/dev/virtio/virtio_mmio.c`.
- Kernel service with thread+sysctl+pool: `sys/kern/kern_entropy.c`.
- Style law: `share/misc/style` + `share/misc/indent.pro`;
  driver census: `grep -r CFATTACH_DECL_NEW sys/dev | wc -l` = 214.
