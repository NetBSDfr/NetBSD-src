/*	$NetBSD$	*/

/*-
 * Copyright (c) 2026 The smolBSD Project
 * All rights reserved.
 *
 * This code is derived from software contributed to The smolBSD Project
 * by the smolBSD project.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE smolBSD PROJECT AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 * TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE PROJECT OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

// first-run host for the NetBSD/wasm kernel
import fs from 'fs';
import nodeNet from 'node:net';
import { createRelay, ipCsum } from './net_relay.mjs';
Error.stackTraceLimit = 400;
const bytes = fs.readFileSync(process.argv[2] ||
  '/home/imil/src/NetBSD-src/sys/arch/wasm/compile/WASM/netbsd');
// Root image staging: constants come from the kernel header (single source of truth)
const hdr = fs.readFileSync(
  '/home/imil/src/NetBSD-src/sys/arch/wasm/include/rootimg.h', 'utf8');
const ROOT_BASE = parseInt(hdr.match(/#define\s+WASM_ROOTIMG_ADDR\s+0x([0-9a-f]+)u?/)[1], 16);
const ROOT_SIZE = parseInt(hdr.match(/#define\s+WASM_ROOTIMG_SIZE\s+0x([0-9a-f]+)u?/)[1], 16);
// argv[3] is a root image: a bare name resolves to wasmrun/img/<name>.img (a
// raw smolBSD GPT+FFS disk); anything containing '/' is used as a path.  We
// stage the FFS wedge straight out of the disk at its GPT partition offset --
// no dd'd rootimg-<name>.bin, no duplicate file.  A raw FFS blob (no GPT
// header) is staged from offset 0.
const ROOTDIR = '/home/imil/tmp/maki/wasmrun';
const IMGDIR = `${ROOTDIR}/img`;
const arg3 = process.argv[3] || 'base';
const imgPath = arg3.includes('/') ? arg3 : `${IMGDIR}/${arg3}.img`;
const disk = fs.readFileSync(imgPath);
// FFS wedge start = first GPT partition entry's StartingLBA * 512.
function ffsStart(b) {
  if (b.length < 1024 + 128 || b.toString('latin1', 512, 520) !== 'EFI PART')
    return 0;					// not a GPT disk: raw FFS blob
  const entryOff = Number(b.readBigUInt64LE(512 + 72)) * 512;	// PartitionEntryLBA
  if (entryOff + 40 > b.length)
    return 0;
  return Number(b.readBigUInt64LE(entryOff + 32)) * 512;	// entry 1 StartingLBA
}
const ffsOff = ffsStart(disk);
const rootimg = disk.subarray(ffsOff);
if (rootimg.length > ROOT_SIZE)
  throw new Error(`rootimg size ${rootimg.length} > staged region ${ROOT_SIZE}`);
const memory = new WebAssembly.Memory({ initial: 32768, maximum: 32768 }); // 2GB (root region [1.5GB,2GB))
new Uint8Array(memory.buffer, ROOT_BASE, rootimg.length).set(rootimg);
console.error(`[host] staged ${rootimg.length} byte root image from ${imgPath}@0x${ffsOff.toString(16)} at 0x${ROOT_BASE.toString(16)} (md0 region ${ROOT_SIZE})`);
let halted = false;
const JSPI = typeof WebAssembly.Suspending === 'function'
  && typeof WebAssembly.promising === 'function';
const waiters = [];
const sleepers = [];	// timed-sleep resolvers: woken early only by Ctrl-C
const _dbg = !!process.env.HOSTDBG;

// --- paravirt network (wio0): host bridge.  Off unless WASM_NET=1, so the
// base demo never advertises net and wio0 never attaches.  The guest sends
// raw IPv4 packets via host.net_tx; we answer ICMP echo inline and queue
// replies into the guest's inbound ring (written while the guest is
// suspended; drained at its next syscall entry).  TCP/UDP relay is next. ---
const NET = !!process.env.WASM_NET;
const UDP = !!process.env.WASM_UDP;
const net = { ring: null, addr: 0, len: 0, tx: 0, rx: 0, drops: 0 };
const netU32 = (o) => net.ring[o] | (net.ring[o+1]<<8) | (net.ring[o+2]<<16) | (net.ring[o+3]<<24);
const netSetU32 = (o, v) => { net.ring[o]=v&255; net.ring[o+1]=(v>>>8)&255; net.ring[o+2]=(v>>>16)&255; net.ring[o+3]=(v>>>24)&255; };
function netRxAppend(bytes) {
  if (!net.ring) return;
  const DATA = net.len - 8, MASK = DATA - 1;
  const head = netU32(4), tail = netU32(0);
  const need = 4 + bytes.length;
  const loff = 8 + (head & MASK);
  if (_dbg) console.error(`[host] rxAppend head=${head} tail=${tail} blen=${bytes.length} DATA=${DATA} MASK=${MASK} loff=${loff}`);
  if (DATA - (head - tail) < need) { net.drops++; return; }
  netSetU32(loff, bytes.length);
  if (_dbg) console.error(`[host] rxAppend wrote len@${loff} readback=${netU32(loff)} ring[8]=${net.ring[8]}`);
  for (let i = 0; i < bytes.length; i++) net.ring[8 + ((head + 4 + i) & MASK)] = bytes[i];
  netSetU32(4, (head + need) >>> 0);
  net.rx++;
  // An inbound frame can make a CBLOCK_POLL child runnable (wio_rx_pending),
  // but the pump only re-checks runnable children while it is cycling: if it
  // stopped (no runnable child), a frame would sit here until stdin or a
  // timer restarts it (seen as ssh freezing ~60s after connect).  Kick it.
  schedulePump();
}
// Shared relay (net_relay.mjs): terminates the guest's TCP against real node
// sockets and answers ICMP echo inline, emitting replies into the rx ring.
const relay = createRelay((b) => netRxAppend(b),
  (m) => { if (_dbg) console.error(`[host] ${m}`); }, { udp: UDP });
function netTx(ptr, len) {
  if (!NET || !net.ring) return;
  net.tx++;
  relay.handleFrame(new Uint8Array(memory.buffer, ptr >>> 0, len >>> 0));
}
// Build an ICMP echo request (host -> guest) and queue it into the ring.
function netInjectEchoRequest(dstIp, srcIp) {
  const d = dstIp.split('.').map(Number), s = srcIp.split('.').map(Number);
  const out = new Uint8Array(28);		// 20 IP + 8 ICMP
  out[0] = 0x45; out[2] = 0; out[3] = 28;	// ver/ihl, total len
  out[8] = 64; out[9] = 1;			// ttl, proto=ICMP
  out[12]=s[0];out[13]=s[1];out[14]=s[2];out[15]=s[3];
  out[16]=d[0];out[17]=d[1];out[18]=d[2];out[19]=d[3];
  const ips = ipCsum(out, 0, 20);
  out[10]=(ips>>>8)&255; out[11]=ips&255;
  out[20] = 8; out[21] = 0;			// type=echo request, code 0
  out[22]=0; out[23]=0;				// icmp csum (computed below)
  out[24]=0x12;out[25]=0x34;out[26]=0x00;out[27]=0x01; // id, seq
  const ics = ipCsum(out, 20, 8);
  out[22]=(ics>>>8)&255; out[23]=ics&255;
  netRxAppend(out);
  console.error(`[host] injected ECHO REQUEST -> ${dstIp}; ring[0..15]=` +
    Array.from(net.ring.slice(0, 16)).join(',') + ` addr=0x${net.addr.toString(16)}` +
    ` net.len=${net.len} ringlen=${net.ring.length} u32@4=${netU32(4)} u32@8=${netU32(8)}`);
}
// Opt-in xterm.js-style terminal query responder (XRESPOND=1).  Watches the
// guest's output for capability queries (DA1/DA2/OSC10/OSC11/cursor/XTWINOPS)
// and feeds the standard responses back as console input asynchronously, the
// way a real terminal's onData would.  Lets us reproduce the browser's
// timely-response path in node.
const _xresp = (() => {
  if (!process.env.XRESPOND) return () => {};
  const E = 0x1b;
  const acc = [];
  const s = (str) => Array.from(str, (ch) => ch.charCodeAt(0));
  const RESP = [
    [[E,0x5b,0x63], [E,0x5b,0x3f,0x31,0x3b,0x32,0x63]],                 // ESC[c  -> DA1
    [[E,0x5b,0x3e,0x63], [E,0x5b,0x3e,0x30,0x3b,0x32,0x37,0x36,0x3b,0x30,0x63]], // ESC[>c -> DA2
    [[E,0x5d,0x31,0x30,0x3b,0x3f,E,0x5c], [...s(`${E}]10;rgb:ffff/ffff/ffff`), E, 0x5c]], // OSC10
    [[E,0x5d,0x31,0x31,0x3b,0x3f,E,0x5c], [...s(`${E}]11;rgb:0000/0000/0000`), E, 0x5c]], // OSC11
    [[E,0x5b,0x36,0x6e], [E,0x5b,0x31,0x3b,0x31,0x52]],                 // ESC[6n -> CPR
    [[E,0x5b,0x31,0x38,0x74], [E,0x5b,0x38,0x3b,0x32,0x34,0x3b,0x38,0x30,0x74]], // ESC[18t
    [[E,0x5b,0x31,0x34,0x74], [E,0x5b,0x34,0x3b,0x36,0x34,0x30,0x3b,0x0,0x74]],  // ESC[14t (approx)
  ];
  return (c) => {
    acc.push(c);
    if (acc.length > 40) acc.shift();
    for (const [q, r] of RESP) {
      const m = q.length, n = acc.length;
      if (n < m) continue;
      let ok = true;
      for (let i = 0; i < m; i++) if (acc[n - m + i] !== q[i]) { ok = false; break; }
      if (!ok) continue;
      acc.length = 0;
      for (const b of r) instance.exports.wasm_console_input(b);	// synchronous, like xterm.js microtask
      if (bootResume && bootResumeReason === WAIT_INPUT) { const rr = bootResume; bootResume = null; bootResumeReason = -1; rr(); }
      pumpDelay = 0;
      return;
    }
  };
})();
const _hostFns = {
    // Raw byte -> stdout: fromCharCode + stdout's default utf8 double-encodes
    // every >=0x80 byte (mangles UTF-8 console output), so feed bytes.
    //
    // tmux encodes "default foreground/background" as colour 16/17 on
    // terminals whose entry lacks orig_pair ("op"); xterm's palette renders
    // 16/17 as black, so every tmux default-colour span (e.g. the nbakery
    // motd headline) comes out black-on-black.  Rewrite 38;5;16 -> 39 and
    // 48;5;16|17 -> 49 -- exactly the orig_pair codes tmux itself emits when
    // the entry declares op.  (wscons got away with plain 16/17 because it
    // clamps palette indices >15 to a bright shade, which is why qemu looked
    // right.)  Requires buffering each CSI to its final byte; _xresp keeps
    // its byte-at-a-time order by being fed at every sink write.
    console_write: (() => {
      const t0 = Date.now(); let last = t0;
      const out = (b) => { process.stdout.write(Buffer.from([b])); _xresp(b); };
      const fixSgr = (p) => {
        const t = p.split(';'), o = [];
        for (let i = 0; i < t.length; i++) {
          if ((t[i] === '38' || t[i] === '48') && t[i + 1] === '5' &&
              (t[i + 2] === '16' || (t[i] === '48' && t[i + 2] === '17'))) {
            o.push(t[i] === '38' ? '39' : '49'); i += 2; continue;
          }
          o.push(t[i]);
        }
        return o.join(';');
      };
      let csi = null;	// bytes collected between ESC [ and the final byte
      return (c) => {
        const n = Date.now();
        if (n - last > 200 && process.env.XGAP)
          process.stderr.write(`\n<<<gap ${n - last}ms @+${n - t0}ms>>>\n`);
        last = n;
        if (csi !== null) {
          if (csi.length === 0) {
            if (c === 0x5b) { csi.push(c); return; }	// ESC [ : CSI follows
            out(0x1b); csi = null;			// some other ESC seq
            if (c === 0x1b) { csi = []; return; }
          } else if (c >= 0x20 && c <= 0x3f) {		// CSI parameter bytes
            csi.push(c);
            return;
          } else if (c === 0x6d) {			// CSI ... m : SGR fixup
            const f = fixSgr(String.fromCharCode(...csi.slice(1)));
            process.stdout.write(Buffer.from([0x1b, 0x5b, ...Buffer.from(f), 0x6d]));
            csi = null;
            return;
          } else {					// other CSI final byte
            out(0x1b);
            for (const b of csi) out(b);
            csi = null;
          }
        } else if (c === 0x1b) { csi = []; return; }
        out(c);
      };
    })(),
    exit: () => { halted = true; console.error(`\n[host] jit compiles=${jitNext - 1} calls=${globalThis.__jitCalls || 0}`); console.error('\n[host] kernel requested exit'); process.exit(0); },
    now: () => process.hrtime.bigint() / 1000n, // microseconds (i64; kernel BOOT_DURATION)
    pcgtrace: (() => { const t0 = Date.now(); return (w) => {
      if (Date.now() - t0 > 120000) { console.error('\n[host] 120s wall reached — clean exit for profiling'); process.exit(0); }
    }; })(),
    bt: () => { const e = new Error('bt'); console.error('\n[host] wasm backtrace at panic site:'); console.error(e.stack); },
    net_enabled: () => NET ? 1 : 0,
    net_tx: (ptr, len) => netTx(ptr >>> 0, len >>> 0),
    // loader service (kernel wasm_loader.c): instantiate the module,
    // wire env.svc straight to the kernel export (no JS trampoline --
    // JSPI forbids JS frames between promising entry and suspending
    // import), put _start in the kernel's function table, return slot.
    load_module: (ptr, len) => {
      try {
        const mbytes = new Uint8Array(memory.buffer, ptr >>> 0, len >>> 0).slice(); console.error("[host] load ptr=0x"+(ptr>>>0).toString(16)+" len="+len+" mem=0x"+memory.buffer.byteLength.toString(16)+" head="+Array.from(mbytes.slice(0,4)));
        const m = new WebAssembly.Module(mbytes);
        const mi = new WebAssembly.Instance(m, { env: {
          memory,
          svc: instance.exports.wasm_user_svc,
        }});
        if (typeof mi.exports._start !== 'function') return -1;
        const table = instance.exports.__indirect_function_table;
        const slot = table.length;
        table.grow(1);
        table.set(slot, mi.exports._start);
        userMods.map.set(slot, mi);
        return slot;
      } catch (e) { console.error('[host] load_module:', e.message); return -1; }
    },
    unload_module: (h) => {
      try { instance.exports.__indirect_function_table.set(h >>> 0, null); } catch (e) {}
      userMods.map.delete(h);
    },
    // E5 JIT tier: compile kernel-emitted wasm bytes with the shared
    // linear memory imported; jit_call invokes export #fnidx(arg).
    jit_compile: (ptr, len) => {
      try {
        const mb = new Uint8Array(memory.buffer, ptr >>> 0, len >>> 0).slice();
        const inst = new WebAssembly.Instance(new WebAssembly.Module(mb),
          { env: { memory } });
        const fns = Object.values(inst.exports).filter(v => typeof v === 'function');
        const h = jitNext++;
        jitMods.set(h, fns);
        return h;
      } catch (e) { console.error('[host] jit_compile:', e.message); return -1; }
    },
    jit_call: (h, fnidx, arg) => {
      globalThis.__jitCalls = (globalThis.__jitCalls || 0) + 1;
      const fns = jitMods.get(h >>> 0);
      if (!fns || !fns[fnidx >>> 0]) return -1;
      return fns[fnidx >>> 0](arg >>> 0) | 0;
    },
};
const userMods = { map: new Map() };
const jitMods = new Map(); let jitNext = 1;
// Suspending import for blocking svc (see kernel wasm_loader.c).
// Returning a Promise suspends the epoch; a non-Promise return means
// "input already queued, don't suspend".  Must be in the import
// object at instantiate time.
const WAIT_INPUT = 0, WAIT_CHILD = 1;
let runChild = null;
let bootResume = null;	// resolver for the suspended boot() (init) epoch
let bootResumeReason = -1;	// why init suspended: WAIT_INPUT or WAIT_CHILD
let pumping = false;
let pumpTimer = null;
let pumpDelay = 0;	// adaptive backoff (ms) while children are idle-blocked

// Round-robin child scheduler (concurrency mode).  Children block by
// returning from their slice (WASM_BLOCK), so the host runs any runnable
// child in turn; only init (boot) suspends the epoch via JSPI.  Run each
// runnable child until none makes progress, then resume init if a child
// exited (so its wait4 reaps) or keep blocked children interleaved with a
// backoff so an idle event loop does not peg the CPU.
function schedulePump() {
  if (pumpTimer == null && runChild)
    pumpTimer = setTimeout(() => { pumpTimer = null; pump(); }, pumpDelay);
}
async function pump() {
  if (pumping || !runChild || bootResume == null || halted)
    return;
  pumping = true;
  // Drive virtual time and the callout wheel even when no child runs a
  // syscall: TCP retransmit / delayed-ACK / ARP timers must fire while
  // every LWP is blocked, or a lost segment hangs the connection forever
  // (ssh stalled at SSH2_MSG_KEX_ECDH_REPLY: guest withheld its delayed
  // ACK, server stopped sending, neither side's timers ever ran).
  if (false && JSPI && instance.exports.wasm_timer_poll)
    instance.exports.wasm_timer_poll();
  let childExited = false, progress = false, slices = 0;
  const max = instance.exports.wasm_child_max();
  try {
    let pass = true;
    while (pass && !halted && slices < 5000) {
      pass = false;
      for (let idx = 0; idx < max; idx++) {
        if (!instance.exports.wasm_child_runnable(idx))
          continue;
        const before = instance.exports.wasm_child_steps(idx);
        await runChild(idx);
        slices++;
        // Yield to the macrotask (libuv poll) queue periodically.  A
        // CPU-bound child returns WASM_BLOCK without suspending, so the
        // awaited promising() call resolves on a microtask only and this
        // tight loop never lets the stdin 'data' (keystrokes, Ctrl-C) fire
        // -- the console froze while `yes`/nvim spun.  setImmediate forces
        // an event-loop turn so pending console input is delivered.
        if ((slices & 31) === 0) await new Promise((r) => setImmediate(r));
        if (instance.exports.wasm_child_exited(idx)) {
          childExited = true; pass = true; continue;
        }
        if (instance.exports.wasm_child_steps(idx) - before > 100) {
          progress = true; pass = true;
        }
      }
    }
  } finally {
    pumping = false;
  }
  if (halted)
    return;
  if (childExited && bootResume && bootResumeReason === WAIT_CHILD) {	// let init's wait4 reap the child
    const r = bootResume; bootResume = null; bootResumeReason = -1; pumpDelay = 0; r();
    return;
  }
  let blocked = false;
  for (let idx = 0; idx < max; idx++)
    if (instance.exports.wasm_child_runnable(idx)) { blocked = true; break; }
  if (blocked) {
    // Data flowing: keep tight.  Idle (no progress): back off to 16ms so a
    // blocked event loop (e.g. a tmux server) does not burn the CPU.
    pumpDelay = progress ? 0 : Math.min(pumpDelay ? pumpDelay * 2 : 1, 16);
    schedulePump();
  } else {
    // No runnable child: keep the pump alive (backoff to 16ms) so the
    // timer poll above keeps advancing the callout wheel while every
    // LWP is blocked.  Stopping here froze TCP retransmit on an open
    // connection; the cost is a few cheap host wakeups per second.
    pumpDelay = Math.min(pumpDelay ? pumpDelay * 2 : 1, 16);
    schedulePump();
  }
}
const waitImpl = (reason) => {
  // Only init reaches here in concurrency mode (children block via
  // WASM_BLOCK).  An input wait may short-circuit on queued console bytes.
  if (reason === WAIT_INPUT && instance.exports.wasm_console_has_input())
    return undefined;
  schedulePump();	// run pending/blocked children while init is suspended
  return new Promise((res) => { bootResume = res; bootResumeReason = reason; });
};
const importObject = {
  env: { memory },
  host: Object.assign(
    Object.fromEntries(
      Object.entries(_hostFns).map(([name, fn]) => [name, (...a) => {
        if (_dbg && name !== 'console_write')
          console.error(`[hostdb] ${name}(${a.map(x => typeof x === 'bigint' ? x + 'n' : x).join(', ')})`);
        return fn(...a);
      }])
    ),
    { wait: JSPI ? new WebAssembly.Suspending(waitImpl) : () => {},
      sleep: JSPI ? new WebAssembly.Suspending(
        (usec) => new Promise((res) => {
          sleepers.push(res);			// Ctrl-C can wake it early
          setTimeout(res, usec / 1000);
        })) : () => {} },
  ),
};
const { instance } = await WebAssembly.instantiate(bytes, importObject);
instance.exports.wasm_set_jspi(JSPI ? 1 : 0);
if (NET) {
  net.addr = instance.exports.wasm_net_rxbuf() >>> 0;
  net.len = instance.exports.wasm_net_rxbuflen() >>> 0;
  net.ring = new Uint8Array(memory.buffer, net.addr, net.len);
  console.error(`[host] net on: wio0 ring at 0x${net.addr.toString(16)} len ${net.len}`);
  // In-process echo server so the relay has a real peer to proxy to without
  // cross-process timing.  The guest's telnet connects to 10.0.2.15:12288;
  // the relay proxies to this listener.
  if (_dbg) nodeNet.createServer((s) => {
    console.error('[host] echo ACCEPTED');
    s.write('SMOLBSD-RELAY-OK\n');
    s.on('data', (d) => { console.error(`[host] echo recv ${JSON.stringify(d.toString())}`); s.write(Buffer.concat([Buffer.from('ECHO:'), d])); });
    s.on('close', () => console.error('[host] echo CLOSE'));
  }).listen(12288, '0.0.0.0', () => console.error('[host] echo server on 12288'));
  // After the guest configures wio0, poke it with an echo request; the
  // guest kernel answers out wio0 (seen in net_tx) once it next runs.
  if (_dbg) setTimeout(() => { if (!halted) netInjectEchoRequest('10.0.99.2', '10.0.99.1'); }, 9000);
}
if (JSPI) {
  runChild = WebAssembly.promising(instance.exports.wasm_run_child);
  instance.exports.wasm_set_concurrency(1);
  if (process.env.SOCKDBG)
    instance.exports.wasm_set_socktrace(1);
}
// Push the terminal size to the kernel so guest ls/ps wrap at the real
// width; keep it in sync on resize (node reports the PTY size).  Mirrors
// the browser harness (browser/index.html).
const pushSize = () => instance.exports.wasm_console_set_winsize(
  process.stdout.columns || 80, process.stdout.rows || 24);
pushSize();
process.stdout.on('resize', pushSize);
if (JSPI) {
  process.stdin.resume();
  if (process.stdin.isTTY) process.stdin.setRawMode(true);
  process.stdin.on('data', (d) => {
    let intr = false;
    for (const b of d) {
      if (b === 0x03) intr = true;	// Ctrl-C: also wake a sleeping child
      instance.exports.wasm_console_input(b);
    }
    if (bootResume && bootResumeReason === WAIT_INPUT) { const r = bootResume; bootResume = null; bootResumeReason = -1; r(); }
    if (intr) { const ws = sleepers.splice(0); for (const r of ws) r(); }
    pumpDelay = 0;		// input: reset backoff, poll children promptly
    schedulePump();
  });
  process.stdin.on('end', () => {
    instance.exports.wasm_console_eof();
    if (bootResume) { const r = bootResume; bootResume = null; bootResumeReason = -1; r(); }
  });
}
const boot = JSPI
  ? WebAssembly.promising(instance.exports.kernel_boot)
  : instance.exports.kernel_boot;
try {
  await boot();
  console.error('\n[host] kernel_boot() returned (unexpected)');
} catch (e) {
  console.error('\n[host] trap:', e.constructor.name, e.message);
  const st = e.stack.split('\n');
  const uniq = [];
  let prev = null, skip = 0;
  for (const l of st) {
    if (l === prev) { skip++; continue; }
    if (prev !== null && skip) uniq.push(`  ... x${skip} identical ...`);
    uniq.push(l); skip = 0; prev = l;
  }
  if (skip) uniq.push(`  ... x${skip} identical ...`);
  console.error(uniq.join('\n'));
}
