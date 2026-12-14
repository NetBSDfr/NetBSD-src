# Building the smolBSD NetBSD/wasm32 kernel

Two valid build hosts exist:

| host | OS | kernel binary toolchain | test host runtime |
|---|---|---|---|
| **container** (this one) | Alpine 3.22+ (musl) | clang/lld ≥ 20 in `/usr/bin` | node ≥ 23 (musl build, see §5) |
| **physical host** | Debian (glibc) | `/usr/lib/llvm-19/bin` (clang ≥ 19 with wasm atomics) | node ≥ 23 (official glibc tarball) |

Both build the *same* kernel; the Alpine pipeline was validated
2026-12-13 by a from-scratch rebuild (`#1042`, 359 objects) that boots the
canonical `nbakery-i386.img` to `Starting local daemons:` and
`bsdshell-i386.img` to a shell prompt.

Conventions below use two anchors:

- `$SRC` — the `NetBSD-src/` kernel source checkout.
- `$W` — `$SRC/wasm-build/`. It holds:
  `wasm-kernel.sh` (the build entry point), `genassym` (portable
  shell shim the generated Makefile invokes), `build-config/`
  (host-built `config(8)` + its `shim/`), and the node25-musl tree.

---

## 1. Packages

**Alpine** (container):

    apk add clang lld llvm bmake flex bison musl-dev curl

Notes: `musl-dev` here is stripped (no `sys/cdefs.h`, no
`sys/endian.h`) — the config(8) shim in §3 covers that. The apk `nodejs`
package (v22) **must not be used for boots** — §5.

**Debian** (host):

    apt install build-essential flex bison bmake llvm-19 clang-19 lld-19

(clang ≥ 19 is the floor: the kernel needs wasm atomics support and the
`wasm32-unknown-unknown` target with the LLVM wasm-ld.)

## 2. Build the kernel (both hosts)

    $W/wasm-kernel.sh            # incremental
    $W/wasm-kernel.sh --config   # after touching conf/WASM or files.wasm

The script derives `$SRC` from its own location, so it works unchanged
in the container and on the host. Equivalent explicit command, if you
prefer to see the moving parts:

    cd $SRC/sys/arch/wasm/compile/WASM
    PATH=$W:/usr/local/bin:/usr/bin:/bin \
    bmake -m $SRC/share/mk -k -j4 \
          HAVE_SSP=no HAVE_GCC=0 ACTIVE_CC=clang \
          MAKESYSPATH=$SRC/share/mk

Why each unusual piece is there:

- **`-m $SRC/share/mk` absolute AND `MAKESYSPATH=$SRC/share/mk`** —
  Alpine's bmake package ships its own `/usr/share/mk/` decoys and
  exports `MAKESYSPATH=/usr/share/mk` to children; bsd.own.mk's
  `.OBJDIR` probe then dies inside the decoy and every `MK*` variable
  is "undefined" downstream. Pinning both to the tree fixes it on any
  host. A *relative* `-m` works in the parent but collapses in the
  probe. Never edit `build.sh` or `share/mk` for this.
- **`PATH=$W:...`** — the generated Makefile calls bare `genassym`;
  the shim in `$W` is a POSIX shell script (the tooldir `nbgenassym`
  is a host ELF from another machine — usually unrunnable).
- **`PATH must include /bin`** (Alpine): busybox `uname`/`mkdir`/`ln`
  live there; `bsd.own.mk` derives `MKX11`/`MKUPDATE` from
  `uname -m`, so a lean PATH cascades into fatal "Variable undefined".
- **`-k -j4`** — full error lists; `-j8` was the old-host habit, RAM
  permitting either is fine.
- `HAVE_SSP=no HAVE_GCC=0 ACTIVE_CC=clang` — kernel Makefile
  expectations for a clang-built wasm kernel.

Link step (automatic, via `conf/Makefile.wasm`): `wasm-ld
--import-memory --global-base=131072 --export-all --no-entry
--growable-table --error-limit=0 -S`. These flags are proven; do not
"modernize" them (the historical manual link script `link-real.sh` used
the same, with llvm-19).

## 3. (Re)building config(8) — only when `build-config/config` is missing

`tools/config/obj/config-new` (the old hand-patched binary) is dead —
a glibc ELF, and its patch is no longer needed anyway: the wasm
`.equiv` skip is committed in `usr.bin/config/mkheaders.c`
(`fprint_global()` returns early when `machine == "wasm"`; wasm objects
cannot hold absolute symbols).

The one-time recipe lives in `$W/build-config/` (keep it):

    cd $W/build-config
    bison -d -o gram.c $SRC/usr.bin/config/gram.y
    flex    -o scan.c  $SRC/usr.bin/config/scan.l
    sed -i '1i static void check_version(void);' gram.c   # gram.y defines
        # it static after first use; new gcc/clang make implicit decls fatal
    clang -O2 -std=gnu17 -w -DMAKE_BOOTSTRAP -include inttypes.h \
          -Ishim -I$SRC/usr.bin/config -I$SRC/usr.bin/cksum -o config \
          $SRC/usr.bin/config/{files,hash,lint,main,mkdevsw,mkheaders,\
    mkioconf,mkmakefile,mkswap,pack,sem,util}.c \
          $SRC/usr.bin/cksum/crc.c $SRC/lib/libc/gen/{vis,unvis}.c \
          shim/compat.c gram.c scan.c

`shim/` is the BSD-portability corner, **used only via `-I`, nothing
enters the tree**: `sys/cdefs.h` (BSD macros, `CTASSERT`, empty
`__RENAME`, `MAXPATHLEN` — do *not* define `__unused`, it clashes with
musl `bits/stat.h`), `sys/queue.h` (symlink to the tree), `sys/endian.h`
(+ `be32dec` family) over musl, `sys/sysctl.h` stub (`sysctlbyname`
returns -1 — config's legal fallback), `util.h`+`compat.c`
(`emalloc/erealloc/ecalloc/estrdup/easprintf`), empty
`namespace.h/weak_aliases.h/SYMBOL.h`, `vis.h` symlink. On Debian most
of this is unneeded (glibc ≥ 2.38 ships the `e*alloc` family) but the
identical recipe still works there.

Sanity-check a freshly built config against a known-good compile dir:
the generated `Makefile`, `ioconf.c`, `devsw.c` must differ only in
path spelling (`-b <scratchdir>` run).

## 4. Do NOT

- Do not teach `build.sh` about `wasm` (hard-coded arch list); this
  path never went through it, and build.sh infrastructure is off-limits.
- Do not run pre-existing `obj/tooldir/bin/*` or the old glibc node
  tarball in the container — foreign-host ELFs cannot execute on musl
  ("not found" at execve).
- Do not rebuild or write any `*.img`; images are `userland`'s product
  (§10 of `HANDOFF-wasm.md` is the protocol).
- Keep `gram.c`/`scan.c`/shims out of the git tree — scratch lives
  under `$W/build-config/`.

## 5. Boot-testing the result

**node ≥ 23 is mandatory.** Under apk nodejs v22 every headless boot
reaches init and then loops `init: can't fork single-user shell:
Cannot allocate memory` — guest fork fails on combos that boot fine
under v25.9.0. Fix: official **v25.9.0 musl build** (unofficial-builds
tarball, unpacked under `$W`) for the container; the official glibc
tarball on Debian. Browser host (`serve.mjs`) is unaffected.

    cd $SRC/wasmrun               # harness working copy
    NODE=$W/node-v25.9.0-linux-x64-musl/bin/node   # container
    timeout 90 $NODE run_boot.mjs \
        $SRC/sys/arch/wasm/compile/WASM/netbsd \
        smolBSD/images/bsdshell-i386.img

Expected: banner `WebAssembly (wasm32) system, 1472 MB of memory`,
root on md0a, multi-user on nbakery (`Starting local daemons:`) or a
`bsd@shell$` prompt on bsdshell. `run_boot.mjs` exits 124 from its own
wait window on these images — judge the boot by the transcript, not the
exit code. Images are staged read-only into guest RAM (md0); the host
file is never written. `wasmrun/HOWTO.md` covers the interactive and
browser hosts; `HANDOFF-wasm.md` §10 covers image provenance.

## 6. Gotcha ledger (each one cost real hours)

1. Alpine `bmake` bundles `/usr/share/mk` decoys; `MAKESYSPATH` +
   absolute `-m` pin the real tree (§2).
2. bmake ≥ 2025-01-11 turns undefined `MK*` in `.if` into hard fatal
   (was "Malformed conditional"); only bites via the decoy or a broken
   probe — not the tree's own mk files.
3. Alpine `musl-dev` is stripped (no `sys/cdefs.h`, `sys/endian.h`) —
   shimmed, don't "fix" the image for it.
4. Lean PATH without `/bin` → busybox `uname` missing → `MK*` cascade.
5. `sys/arch/wasm/include/wasm/*.h` were tracked symlinks pointing at
   the *absolute old-home path* — dead on any move; materialized into
   real files 2026-12-13. Never introduce absolute-path symlinks.
6. node 22 guest-fork ENOMEM (§5) — a *host-runtime* bug, invisible in
   the kernel: it masquerades as a kernel/toolchain regression.
7. Foreign-ELF binaries (old tooldir tools, glibc node) silently fail
   with "required file not found" on musl.
8. `webboot/rootimg.bin` pointed at a lost local artifact
   (`rootimg-e3d.bin`); it is gitignored staging, not a build input —
   the live root image path is `sys/arch/wasm/include/rootimg.h`.
