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

// serve.mjs — one-command host for the browser demo: serves the browser/
// directory over HTTP *and* carries the guest's network over a WebSocket.
//
//   node serve.mjs [port] [rootdir]      (default: 8000, ./browser)
//
// The wasm kernel runs in the browser; the browser cannot open raw TCP
// sockets, so the page opens a WebSocket to /relay on this same origin and
// shuttles the guest's raw IPv4 frames (wio0 -> net_tx) to us.  We run the
// same relay as run.mjs (net_relay.mjs): terminate the guest's TCP against a
// real node socket and answer ICMP echo inline, sending reply frames back
// over the WebSocket for the page to drop into the guest's rx ring.
//
// No separate gateway: this one process serves the page and the relay.
import http from 'node:http';
import fs from 'node:fs';
import path from 'node:path';
import net from 'node:net';
import { createHash } from 'node:crypto';
import { createRelay } from './net_relay.mjs';

const PORT = parseInt(process.argv[2] || '8000', 10);
// Root resolution: explicit arg wins; otherwise auto-detect so serve.mjs works
// whether it sits in the parent (serving ./browser) or has been copied *into*
// browser/ (e.g. `scp browser/* host:dir && cd dir && node serve.mjs`).
function defaultRoot() {
  const here = path.dirname(new URL(import.meta.url).pathname);
  const cand = [path.join(here, 'browser'), here];
  for (const d of cand)
    if (fs.existsSync(path.join(d, 'index.html'))) return d;
  return cand[0];
}
const ROOT = path.resolve(process.argv[3] || defaultRoot());
const DBG = !!process.env.HOSTDBG;
const UDP = !!process.env.WASM_UDP;
const say = (...a) => console.error('[serve]', ...a);

const MIME = {
  '.html': 'text/html; charset=utf-8', '.js': 'text/javascript; charset=utf-8',
  '.mjs': 'text/javascript; charset=utf-8', '.css': 'text/css; charset=utf-8',
  '.wasm': 'application/wasm', '.h': 'text/plain; charset=utf-8',
  '.bin': 'application/octet-stream', '.json': 'application/json',
  '.svg': 'image/svg+xml', '.ico': 'image/x-icon', '.map': 'application/json',
  '.woff2': 'font/woff2', '.woff': 'font/woff', '.ttf': 'font/ttf',
};

function serveStatic(req, res, urlPath) {
  let rel = decodeURIComponent(urlPath.split('?')[0]);
  if (rel === '/' || rel === '') rel = '/index.html';
  const file = path.normalize(path.join(ROOT, rel));
  if (!file.startsWith(ROOT + path.sep) && file !== ROOT) {	// traversal guard
    res.writeHead(403); res.end('forbidden'); return;
  }
  fs.stat(file, (err, st) => {
    if (err || !st.isFile()) { res.writeHead(404); res.end('not found'); return; }
    const ext = path.extname(file).toLowerCase();
    let type = MIME[ext];
    if (!type && path.basename(file) === 'netbsd') type = 'application/wasm';
    type = type || 'application/octet-stream';
    const headers = { 'Content-Type': type, 'Content-Length': st.size,
      'Cache-Control': 'no-cache', 'Access-Control-Allow-Origin': '*' };
    if (req.method === 'HEAD') { res.writeHead(200, headers); res.end(); return; }
    res.writeHead(200, headers);
    fs.createReadStream(file).pipe(res);
  });
}

// --- minimal RFC6455 WebSocket (server side, binary frames) --------------
const WS_GUID = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11';

function wsAccept(key) {
  return createHash('sha1').update(key + WS_GUID).digest('base64');
}
// Serialize one unmasked binary frame.
function wsFrame(payload) {
  const len = payload.length;
  let head;
  if (len < 126) { head = Buffer.allocUnsafe(2); head[1] = len; }
  else if (len < 65536) { head = Buffer.allocUnsafe(4); head[1] = 126; head.writeUInt16BE(len, 2); }
  else { head = Buffer.allocUnsafe(10); head[1] = 127; head.writeBigUInt64BE(BigInt(len), 2); }
  head[0] = 0x82;					// FIN + binary
  return Buffer.concat([head, Buffer.from(payload.buffer, payload.byteOffset, payload.length)]);
}

function handleRelay(socket) {
  const relay = createRelay(
    (b) => { if (socket.writable) socket.write(wsFrame(b)); },
    DBG ? (m) => say(m) : undefined, { udp: UDP });
  let buf = Buffer.alloc(0);
  let closed = false;
  const send = (frame) => { if (socket.writable) socket.write(wsFrame(frame)); };

  socket.on('data', (chunk) => {
    buf = buf.length ? Buffer.concat([buf, chunk]) : chunk;
    for (;;) {
      if (buf.length < 2) return;
      const b0 = buf[0], b1 = buf[1];
      const opcode = b0 & 0x0f, masked = (b1 & 0x80) !== 0;
      let len = b1 & 0x7f, off = 2;
      if (len === 126) { if (buf.length < 4) return; len = buf.readUInt16BE(2); off = 4; }
      else if (len === 127) { if (buf.length < 10) return; len = Number(buf.readBigUInt64BE(2)); off = 10; }
      let maskKey = null;
      if (masked) { if (buf.length < off + 4) return; maskKey = buf.subarray(off, off + 4); off += 4; }
      if (buf.length < off + len) return;		// wait for the full frame
      let payload = buf.subarray(off, off + len);
      if (masked) {
        const u = Buffer.from(payload);			// copy, unmask in place
        for (let i = 0; i < u.length; i++) u[i] ^= maskKey[i & 3];
        payload = u;
      } else {
        payload = Buffer.from(payload);
      }
      buf = buf.subarray(off + len);
      if (opcode === 0x8) { send && socket.end(); break; }	// close
      if (opcode === 0x9) {					// ping -> pong
        const pong = Buffer.allocUnsafe(2 + payload.length);
        pong[0] = 0x8a; pong[1] = payload.length;		// FIN + pong
        payload.copy(pong, 2); socket.write(pong); continue;
      }
      if (opcode === 0x2 || opcode === 0x1) relay.handleFrame(new Uint8Array(payload));
    }
  });
  const cleanup = () => { if (!closed) { closed = true; relay.close(); } };
  socket.on('close', cleanup);
  socket.on('error', cleanup);
}

const server = http.createServer((req, res) => {
  if (req.url && req.url.split('?')[0] === '/relay') {
    res.writeHead(400); res.end('use websocket'); return;
  }
  serveStatic(req, res, req.url || '/');
});

server.on('upgrade', (req, socket, head) => {
  if (req.url.split('?')[0] !== '/relay') { socket.destroy(); return; }
  const key = req.headers['sec-websocket-key'];
  if (!key || (req.headers.upgrade || '').toLowerCase() !== 'websocket') {
    socket.destroy(); return;
  }
  socket.write(
    'HTTP/1.1 101 Switching Protocols\r\n' +
    'Upgrade: websocket\r\nConnection: Upgrade\r\n' +
    `Sec-WebSocket-Accept: ${wsAccept(key)}\r\n\r\n`);
  socket.setNoDelay(true);
  if (head && head.length) socket.emit('data', head);
  handleRelay(socket);
  say('relay: guest connected');
});

// Optional in-process echo server so the demo has a peer to reach without
// internet: the guest connects to <host-ip>:12288.  Off unless HOSTDBG=1.
if (DBG) {
  net.createServer((s) => {
    s.write('SMOLBSD-RELAY-OK\n');
    s.on('data', (d) => s.write(Buffer.concat([Buffer.from('ECHO:'), d])));
  }).listen(12288, '0.0.0.0', () => say('echo server on 0.0.0.0:12288'));
}

server.listen(PORT, () => {
  say(`serving ${ROOT} at http://localhost:${PORT}/  (relay at ws://localhost:${PORT}/relay)`);
  say(`open in a JSPI browser; add ?net=1 to enable the guest NIC`);
});
