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

// net_relay.mjs — transport-agnostic guest IPv4 relay for the wasm wio0 NIC.
//
// The guest sends raw IPv4 frames (wio0 -> host.net_tx).  We terminate its
// TCP transparently (proxying each connection to a real node socket, replying
// as the real peer) and answer ICMP echo inline, emitting any reply frame via
// the sendToGuest callback.  Shared by run.mjs (in-process guest ring) and
// serve.mjs (guest in a browser, frames shuttled over a WebSocket).
//
// net_tx runs synchronously while the guest executes, so it only starts async
// host work; node callbacks fire while the guest is suspended and inject
// replies, which the guest drains at its next syscall entry.
import nodeNet from 'node:net';
import nodeDgram from 'node:dgram';

const be16 = (a, o, v) => { a[o]=(v>>>8)&255; a[o+1]=v&255; };
const be32 = (a, o, v) => { a[o]=(v>>>24)&255; a[o+1]=(v>>>16)&255; a[o+2]=(v>>>8)&255; a[o+3]=v&255; };
const u32be = (a, o) => ((a[o]<<24)|(a[o+1]<<16)|(a[o+2]<<8)|a[o+3])>>>0;

export function ipCsum(buf, off, len) {
  let s = 0;
  for (let i = 0; i + 1 < len; i += 2) s += (buf[off+i]<<8) | buf[off+i+1];
  if (len & 1) s += buf[off+len-1] << 8;
  s = (s >>> 16) + (s & 0xffff); s += s >>> 16;
  return (~s) & 0xffff;
}
function tcpCsum(src, dst, seg) {
  let s = 0;
  for (let i = 0; i < 4; i += 2) s += (src[i]<<8)|src[i+1];
  for (let i = 0; i < 4; i += 2) s += (dst[i]<<8)|dst[i+1];
  s += 6; s += seg.length;				// proto=TCP, tcp length
  for (let i = 0; i + 1 < seg.length; i += 2) s += (seg[i]<<8)|seg[i+1];
  if (seg.length & 1) s += seg[seg.length-1] << 8;
  s = (s>>>16) + (s&0xffff); s += s>>>16;
  return (~s) & 0xffff;
}
function udpCsum(src, dst, seg) {
  let s = 0;
  for (let i = 0; i < 4; i += 2) s += (src[i]<<8)|src[i+1];
  for (let i = 0; i < 4; i += 2) s += (dst[i]<<8)|dst[i+1];
  s += 17; s += seg.length;				// proto=UDP, udp length
  for (let i = 0; i + 1 < seg.length; i += 2) s += (seg[i]<<8)|seg[i+1];
  if (seg.length & 1) s += seg[seg.length-1] << 8;
  s = (s>>>16) + (s&0xffff); s += s>>>16;
  return (~s) & 0xffff;
}
function mkIp(src, dst, proto, payload) {
  const total = 20 + payload.length;
  const p = new Uint8Array(total);
  p[0] = 0x45; be16(p, 2, total); p[6] = 0x40;		// ver/ihl, len, DF
  p[8] = 64; p[9] = proto;
  p.set(src, 12); p.set(dst, 16);
  const c = ipCsum(p, 0, 20); be16(p, 10, c);
  p.set(payload, 20);
  return p;
}

// createRelay(sendToGuest, debug) -> { handleFrame(Uint8Array), close() }.
// sendToGuest(bytes) delivers one reply IPv4 frame back to the guest.
export function createRelay(sendToGuest, debug, opts) {
  const dbg = debug || (() => {});
  const udpEnabled = !!(opts && opts.udp);
  const conns = new Map();
  const udpConns = new Map();

  // Send a TCP segment to the guest as the peer (dip,dport) -> (gip,gport).
  function sendTcp(conn, flags, payload) {
    const pl = payload ? payload.length : 0;
    const seg = new Uint8Array(20 + pl);
    be16(seg, 0, conn.dport); be16(seg, 2, conn.gport);	// our src=real peer
    be32(seg, 4, conn.snd_nxt); be32(seg, 8, conn.rcv_nxt);
    seg[12] = 0x50; seg[13] = flags;			// doff=5, flags
    be16(seg, 14, 65535);				// window
    if (payload) seg.set(payload, 20);
    const c = tcpCsum(conn.dip, conn.gip, seg); be16(seg, 16, c);
    sendToGuest(mkIp(conn.dip, conn.gip, 6, seg));
    dbg(`relay sendTcp flags=${flags} seq=${conn.snd_nxt} len=${pl} -> ack=${conn.rcv_nxt}`);
    conn.snd_nxt = (conn.snd_nxt + pl + ((flags & 0x03) ? 1 : 0)) >>> 0; // SYN/FIN consume 1
  }

  function tcpRelay(p, len, ihl) {
    const sport = (p[ihl]<<8)|p[ihl+1], dport = (p[ihl+2]<<8)|p[ihl+3];
    const seq = u32be(p, ihl+4), ack = u32be(p, ihl+8);
    const doff = (p[ihl+12]>>4)*4, flags = p[ihl+13];
    const plen = len - ihl - doff;
    const gip = [p[12],p[13],p[14],p[15]], dip = [p[16],p[17],p[18],p[19]];
    const key = `${gip.join('.')}:${sport}->${dip.join('.')}:${dport}`;
    dbg(`tcp seg sport=${sport} dport=${dport} seq=${seq} ack=${ack} doff=${doff} flags=${flags} plen=${plen}`);
    let conn = conns.get(key);
    if (flags & 0x02) {					// SYN
      if (conn) { sendTcp(conn, 0x12, null); return; }	// retransmit -> re-ACK
      const isn = (Math.random()*0xffffffff)>>>0;
      conn = { gip, gport: sport, dip, dport, sock: null, connected: false,
	       rcv_nxt: (seq+1)>>>0, snd_nxt: isn, buf: [] };
      conns.set(key, conn);
      sendTcp(conn, 0x12, null);			// SYN|ACK (consumes 1)
      const sock = nodeNet.connect({ host: dip.join('.'), port: dport });
      conn.sock = sock;
      sock.on('connect', () => { conn.connected = true; dbg(`relay ${key} CONNECTED`);
	for (const b of conn.buf) sock.write(b); conn.buf = []; });
      // Segment to the guest's MSS: the wio0 rx ring rejects any frame whose
      // length exceeds WASM_NET_MTU (1500) and, worse, drops the whole ring on
      // such a frame -- so a single node 'data' chunk larger than 1460 payload
      // bytes (e.g. ssh's KEX_ECDH_REPLY, ~1532b) would be silently discarded
      // and the guest would poll forever waiting for it.  Emit <=MSS segments;
      // sendTcp chains snd_nxt across them.
      sock.on('data', (d) => {
        const MSS = 1460;
        dbg(`relay ${key} data ${d.length}b -> guest`);
        for (let o = 0; o < d.length; o += MSS)
          sendTcp(conn, 0x18, new Uint8Array(d.subarray(o, Math.min(o + MSS, d.length))));
      });
      sock.on('close', () => { dbg(`relay ${key} CLOSE`); if (conns.get(key)===conn) { sendTcp(conn, 0x01, null); conns.delete(key); } });
      sock.on('error', (e) => { dbg(`relay ${key} ERROR ${e.message}`); if (conns.get(key)===conn) { sendTcp(conn, 0x04, null); conns.delete(key); } });
      dbg(`relay ${key} SYN -> connecting`);
      return;
    }
    if (!conn) return;
    if (flags & 0x04) {					// RST
      if (conn.sock) conn.sock.destroy();
      conns.delete(key); return;
    }
    if (plen > 0) {					// data
      const data = Buffer.from(p.subarray(ihl+doff, ihl+doff+plen));
      if (conn.connected) conn.sock.write(data); else conn.buf.push(data);
      conn.rcv_nxt = (conn.rcv_nxt + plen) >>> 0;
      sendTcp(conn, 0x10, null);			// ACK
    } else if (flags & 0x01) {				// FIN
      if (conn.sock) conn.sock.end();
      conn.rcv_nxt = (conn.rcv_nxt + 1) >>> 0;
      sendTcp(conn, 0x11, null);			// FIN|ACK
    }
  }

  // Relay one guest UDP datagram to a real host socket and back.  UDP is
  // connectionless: one node dgram socket per guest flow (gip,gport->dip,dport),
  // replies are emitted as IPv4/UDP frames sourced from the real peer.
  function udpRelay(p, len, ihl) {
    const sport = (p[ihl]<<8)|p[ihl+1], dport = (p[ihl+2]<<8)|p[ihl+3];
    const ulen = (p[ihl+4]<<8)|p[ihl+5];
    const gip = [p[12],p[13],p[14],p[15]], dip = [p[16],p[17],p[18],p[19]];
    const dlen = Math.max(0, Math.min(ulen - 8, len - ihl - 8));
    const data = Buffer.from(p.subarray(ihl+8, ihl+8+dlen));
    const key = `${gip.join('.')}:${sport}->${dip.join('.')}:${dport}`;
    dbg(`udp seg sport=${sport} dport=${dport} ulen=${ulen} dlen=${dlen}`);
    let flow = udpConns.get(key);
    if (!flow) {
      const sock = nodeDgram.createSocket('udp4');
      flow = { gip, gport: sport, dip, dport, sock, last: Date.now() };
      udpConns.set(key, flow);
      sock.on('message', (msg) => {
        const seg = new Uint8Array(8 + msg.length);
        be16(seg, 0, flow.dport); be16(seg, 2, flow.gport);
        be16(seg, 4, 8 + msg.length);
        seg.set(msg, 8);
        const c = udpCsum(flow.dip, flow.gip, seg); be16(seg, 6, c);
        sendToGuest(mkIp(flow.dip, flow.gip, 17, seg));
        dbg(`relay ${key} udp <- ${msg.length}b -> guest`);
      });
      sock.on('error', (e) => { dbg(`relay ${key} udp ERROR ${e.message}`);
        udpConns.delete(key); try { sock.close(); } catch (_) {} });
    }
    flow.last = Date.now();
    try { flow.sock.send(data, flow.dport, flow.dip.join('.')); }
    catch (e) { dbg(`relay ${key} udp send ERR ${e.message}`); }
  }

  // Handle one guest IPv4 frame; emit any reply via sendToGuest.
  function handleFrame(p) {
    const len = p.length;
    if (len < 20 || (p[0] >>> 4) !== 4) return;
    const ihl = (p[0] & 0x0f) * 4;
    if (ihl < 20 || len < ihl + 8) return;
    const proto = p[9];
    const src = `${p[12]}.${p[13]}.${p[14]}.${p[15]}`, dst = `${p[16]}.${p[17]}.${p[18]}.${p[19]}`;
    dbg(`net_tx proto=${proto} ${src} -> ${dst} len=${len}`);
    if (proto === 6) { tcpRelay(p, len, ihl); return; }	// TCP relay
    if (proto === 17 && udpEnabled) { udpRelay(p, len, ihl); return; }
    if (proto !== 1) return;				// ICMP below
    if (p[ihl] === 0) { dbg(`got ECHO REPLY from guest (${src})`); return; }
    if (p[ihl] !== 8) return;				// echo request
    const out = new Uint8Array(len);
    out.set(p.subarray(0, len));
    for (let i = 0; i < 4; i++) {			// swap src <-> dst
      const s = p[12+i]; out[12+i] = p[16+i]; out[16+i] = s;
    }
    out[10] = 0; out[11] = 0;
    const ips = ipCsum(out, 0, ihl);
    out[10] = (ips>>>8)&255; out[11] = ips&255;
    out[ihl] = 0; out[ihl+1] = 0; out[ihl+2] = 0; out[ihl+3] = 0;	// echo reply
    const ics = ipCsum(out, ihl, len - ihl);
    out[ihl+2] = (ics>>>8)&255; out[ihl+3] = ics&255;
    sendToGuest(out);
  }

  function close() {
    for (const conn of conns.values()) if (conn.sock) conn.sock.destroy();
    conns.clear();
    for (const f of udpConns.values()) { try { f.sock.close(); } catch (_) {} }
    udpConns.clear();
  }

  if (udpEnabled) {
    const t = setInterval(() => {
      const now = Date.now();
      for (const [k, f] of udpConns)
        if (now - f.last > 60000) { try { f.sock.close(); } catch (_) {}
          udpConns.delete(k); }
    }, 15000);
    if (t.unref) t.unref();
  }

  return { handleFrame, close };
}
