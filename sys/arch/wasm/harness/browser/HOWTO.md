# Testing smolBSD/wasm in a browser

The NetBSD **wasm32 kernel** (compiled to WebAssembly) boots a stock i386
smolBSD image through the in-kernel i486 interpreter. The same host that
drives it under node (`../run.mjs`, JSPI) can drive it in a browser. This is
the unkernel.dev-style demo: a real NetBSD kernel + unmodified distribution
binaries running in a browser tab.

Two root images are supported. Pick one from the **dropdown** in the top bar
(or the `?root=base` / `?root=rescue` URL param, which is shareable and
survives reload). Each name maps to a `rootimg-<name>.bin` symlink in the
served directory:

| image | file | what you get |
|-------|------|--------------|
| **base** (default) | `rootimg-base.bin` → `../rootimg-base.bin` (~257 MB, minimized) | full base+etc: dynamic `/sbin/init` → `/etc/rc` → interactive `/bin/ksh` running dynamically-linked binaries (`uname`, `ls`, pipelines, …) |
| **rescue** | `rootimg-rescue.bin` → `../rootimg-rescue.bin` (19 MB) | minimal rescue image: static `/rescue/sh`, fast to fetch |

## 1. Prerequisites

- **A JSPI-capable browser**: Chrome/Edge **137+**, Firefox **153+**, or
  Safari **27+**. JSPI (`WebAssembly.promising` / `WebAssembly.Suspending`)
  is what lets the kernel's blocking syscalls suspend the wasm epoch. The
  page prints an error and stops if the browser lacks it.
- **A built kernel**: `~/src/NetBSD-src/sys/arch/wasm/compile/WASM/netbsd`
  (the wasm module). Build it with
  `cd ~/src/NetBSD-src/sys/arch/wasm/compile/WASM && ~/tmp/maki/build-kernel.sh`.
- **A root image**: an extracted FFS wedge. The base wedge was pulled out of
  `~/src/smolBSD/images/base-i386.img` (GPT partition 1) into
  `~/tmp/maki/wasmrun/rootimg-base.bin`; the rescue wedge out of
  `rescue-i386.img` into `rootimg-rescue.bin`. The image must be **no larger
  than** `WASM_ROOTIMG_SIZE` (the 512 MB md0 staging region) in
  `sys/arch/wasm/include/rootimg.h`; a smaller image is fine (FFS only reads
  the blocks it actually has).

## 2. Stage the files next to the harness

The harness (`index.html`) fetches the kernel, the staging header, and the
selected root image by relative URL, so they must sit in the served directory.
`netbsd` and `rootimg.h` are fixed; each root image is a `rootimg-<name>.bin`
symlink (the dropdown name selects which one is fetched):

```sh
cd ~/tmp/maki/wasmrun/browser
ln -sf ~/src/NetBSD-src/sys/arch/wasm/compile/WASM/netbsd netbsd
ln -sf ~/src/NetBSD-src/sys/arch/wasm/include/rootimg.h   rootimg.h
ln -sf ../rootimg-base.bin   rootimg-base.bin     # full interactive ksh (default)
ln -sf ../rootimg-rescue.bin rootimg-rescue.bin   # ...or the small rescue shell
```

(`rootimg.h` is fetched as text and parsed for the staging address/size, so
the kernel header stays the single source of truth — same as the node host.
To add another image, drop a `rootimg-<name>.bin` symlink here and add the
name to the `ROOTS` list in `index.html`.)

## 3. Serve and open

`fetch()` of the `.wasm` and root image needs a real origin, so use an
HTTP server (not `file://`). The base image is ~257 MB, so the first fetch
takes a second or two. Use the bundled host, which serves the page **and**
carries the guest's network (see §7) over one port — no separate gateway:

```sh
cd ~/tmp/maki/wasmrun
node serve.mjs 8000          # serves ./browser and the /relay WebSocket
```

Open **http://localhost:8000/** in the JSPI browser. Click the terminal and
type. (A plain `python3 -m http.server 8000` from `browser/` still works for
the network-free demo; it just has no `/relay`.)

## 4. What you should see

### base image (default)
The kernel boots (banner, root on `md0a`), `init` runs the real `/etc/rc`,
and you land at an interactive `/bin/ksh` prompt. Every binary is
dynamically linked and loaded through `ld.elf_so`:

```
ksh: No controlling tty (open /dev/tty: No such file or directory)
ksh: warning: won't have full job control
# uname -a
smolBSD  11.1_STABLE smolBSD 11.1_STABLE (WASM) ... wasm
# id
uid=0(root) gid=0(wheel)
# ls /etc | wc -l
27
# echo $((6*7))
42
# /bin/ls /
bin  boot.cfg  dev  etc  lib  libexec  root  sbin  tmp  usr  var ...
# ps axuww
USER PID ... COMMAND
root   1 ... (init)
root  48 ... (sh)
root 148 ... (ksh)
root 149 ... (ps)
```

Builtins, external commands, pipelines and arithmetic all work; the shell
returns to the prompt after each command (this needs the in-kernel SIGCHLD
delivery, so make sure you built a kernel from `supasmol-wasm` ≥ `33fd6a8b279`).

### rescue image
Faster to load; lands at a static `/rescue/sh`:

```
# echo hello
hello
# ps ax        # exercises the x87 FPU (TIME column)
# exit         # exercises job control (setpgid restore)
```

In both cases **Ctrl-C** interrupts a running foreground command and
**Ctrl-D** on an empty line exits the shell.

## 5. Known cosmetic noise (base image, not fatal)

`/etc/rc` touches subsystems the wasm port doesn't implement yet, so you'll
see a few errors during boot before the prompt. They are expected and do not
stop the shell:

- `mount: getmntinfo: Invalid argument` (svc 483 unimplemented)
- `ifconfig: getsock: Invalid argument` (no socket layer / no `vioif0` on wasm)
- `dmesg: can't get msgbuf: Device not configured`
- `sysctl: ... 'net.inet' ... is invalid` (no network stack)
- `svc 343 unimplemented` (`rasctl`, called by `ld.elf_so`)
- `ksh: No controlling tty` (no `/dev/tty` node; job control is degraded but
  the shell works)

## 6. Notes / limitations

- The console is the smolBSD **null console**; tty ioctls (termios,
  foreground pgrp, window size) are faked in the i486 syscall shim, so job
  control is self-consistent but the terminal has no real line discipline in
  the browser (no real `TIOCGPGRP`).
- The terminal **fills the browser window** (xterm.js + FitAddon) and its
  size is pushed to the kernel via `wasm_console_set_winsize()`, so `ls`,
  `ps`, `stty size` etc. see the real width/height and re-wrap on resize.
  The epoch model has no `SIGWINCH`, so a resize only affects commands
  started *after* it (a running full-screen program won't reflow).
- The harness is a faithful port of `../run.mjs`; if you change the kernel's
  host imports or exports there, mirror them in `index.html`.
- **1 GB of linear memory** is allocated up front (16384 wasm pages): the
  512 MB root region ends at 896 MB, and the i486 interpreter + `ld.elf_so`
  + shared libraries need the rest.
- For quick headless checks without a browser, use the node host (needs node
  v25 for JSPI):
  `~/opt/node-v25.9.0-linux-x64/bin/node ../run.mjs <kernel> <rootimg.bin>`


## 7. Networking (wio0 + the /relay WebSocket)

The kernel carries a paravirtual NIC, `wio0`, that ships raw IPv4 packets to
the host.  A browser cannot open raw TCP sockets, so `serve.mjs` runs the
guest's TCP for it: the page (with `?net=1`) shuttles the guest's frames over
a WebSocket to `serve.mjs`'s `/relay`, which terminates each connection
against a real socket on this machine and answers ICMP echo inline.  This is
the same relay the node host (`../run.mjs`) runs in-process (`net_relay.mjs`),
so behaviour matches.  It is **off by default** — without `?net=1` the page
never advertises net and `wio0` never attaches, so the base demo is unchanged.

To use it:

```sh
cd ~/tmp/maki/wasmrun
HOSTDBG=1 node serve.mjs 8000      # HOSTDBG also starts an echo server on :12288
```

Open **http://localhost:8000/?net=1**, then in the guest:

```sh
ifconfig wio0 inet 10.0.99.2 10.0.99.1 up
route add default 10.0.99.1
telnet <host-ip> 12288             # the echo server; or any reachable ip:port
```

The guest reaches any IPv4 address the *server machine* can; the relay sees
the addresses and bytes (HTTPS is opaque to it, plain text is not).  Limits
match the node relay: outbound TCP + ICMP echo only, no inbound connections,
no IPv6/UDP.  `node test_relay.mjs` exercises the relay headlessly (static
serving + ICMP echo + a TCP fetch) without a browser.

### `ifconfig -a` / `ifstat` do not work (cosmetic, not a wio0 bug)

`ifconfig -a` aborts with `media_status: SIOCGIFDATA: Inappropriate ioctl for
device` and never lists the interfaces.  This is **not** a wio0 bug and is
**not** fixable by rebuilding the root image: the `SIOCGIFDATA` ioctl number
encodes `sizeof(struct ifdatareq)`, and the wasm32 kernel (aligns 64-bit
fields to 8 → 152 bytes) disagrees with the i386 userland it runs (SysV
4-byte alignment → 148 bytes).  No published NetBSD set matches a wasm32
kernel, so the kernel's `case SIOCGIFDATA` never fires and returns `ENOTTY`.
Only `if_data` readers are affected.  Configure interfaces **by name**
(`ifconfig wio0 inet … up`) and everything else — the TCP/ICMP relay, `route`,
`nc`, `telnet` — works normally.

### Serving the page from a different origin than the relay

`serve.mjs` serves the page *and* the relay on one origin, so `?net=1` just
works there.  But you may instead put the page behind a normal web server
(e.g. nginx on `:80`) and run `serve.mjs` only for the relay on another port.
The page then builds the relay URL like this:

- `?relay=HOST[:PORT]` (or a full `ws://…` URL) wins outright.
- otherwise it tries same-origin `/relay` first, and on failure falls back to
  `ws://<hostname>:8000/relay`.  So with the page on `:80` and the relay on
  `:8000`, plain `?net=1` connects without any extra flag.

```sh
# on the host: relay only (the web server serves the static files)
cd browser && node serve.mjs 8000
# page served by nginx at http://HOST/smolwasm/  ->  open http://HOST/smolwasm/?net=1
```

`serve.mjs` auto-detects its document root, so it works whether it sits in the
parent of `browser/` (serving `./browser`) or has been copied *into* `browser/`
alongside `index.html` and `net_relay.mjs` (serving its own directory).  That
means a one-shot deploy is just:

```sh
scp browser/* HOST:~/www/smolwasm/      # symlinks are copied as real files
ssh HOST 'cd ~/www/smolwasm && node serve.mjs 8000 &'
```

Re-run the `scp` after every kernel rebuild — the copy on the remote is a
snapshot, not a live symlink.
