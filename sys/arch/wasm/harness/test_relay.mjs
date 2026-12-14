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

// test_relay.mjs — headless validation of serve.mjs: static serving + the
// /relay WebSocket carrying guest IPv4 frames (ICMP echo + a real TCP fetch
// against the in-process echo server).  Uses node's global WebSocket client.
import { spawn } from 'node:child_process';

const PORT = 8123;
const URL = `http://localhost:${PORT}`;
const WURL = `ws://localhost:${PORT}/relay`;
let fails = 0;
const ok = (c, m) => { console.log(`${c ? 'PASS' : 'FAIL'}: ${m}`); if (!c) fails++; };

// --- frame builders -------------------------------------------------------
const be16 = (a, o, v) => { a[o]=(v>>>8)&255; a[o+1]=v&255; };
const be32 = (a, o, v) => { a[o]=(v>>>24)&255; a[o+1]=(v>>>16)&255; a[o+2]=(v>>>8)&255; a[o+3]=v&255; };
const u32be = (a, o) => ((a[o]<<24)|(a[o+1]<<16)|(a[o+2]<<8)|a[o+3])>>>0;
function csum(b, off, len) {
  let s = 0;
  for (let i = 0; i + 1 < len; i += 2) s += (b[off+i]<<8)|b[off+i+1];
  if (len & 1) s += b[off+len-1] << 8;
  s = (s>>>16)+(s&0xffff); s += s>>>16; return (~s)&0xffff;
}
function ipHdr(src, dst, proto, payload) {
  const p = new Uint8Array(20 + payload.length);
  p[0]=0x45; be16(p,2,p.length); p[6]=0x40; p[8]=64; p[9]=proto;
  p.set(src,12); p.set(dst,16); be16(p,10,csum(p,0,20)); p.set(payload,20);
  return p;
}
function tcpFrame(src, dst, sport, dport, seq, ack, flags, payload) {
  const pl = payload ? payload.length : 0;
  const seg = new Uint8Array(20 + pl);
  be16(seg,0,sport); be16(seg,2,dport); be32(seg,4,seq); be32(seg,8,ack);
  seg[12]=0x50; seg[13]=flags; be16(seg,14,65535);
  if (payload) seg.set(payload,20);
  let s = 0;					// pseudo-header + tcp checksum
  for (let i=0;i<4;i+=2) s+=(src[i]<<8)|src[i+1];
  for (let i=0;i<4;i+=2) s+=(dst[i]<<8)|dst[i+1];
  s += 6 + seg.length;
  for (let i=0;i+1<seg.length;i+=2) s+=(seg[i]<<8)|seg[i+1];
  if (seg.length&1) s += seg[seg.length-1]<<8;
  s=(s>>>16)+(s&0xffff); s+=s>>>16; be16(seg,16,(~s)&0xffff);
  return ipHdr(src,dst,6,seg);
}
function icmpEchoRequest() {
  const ic = new Uint8Array(8);
  ic[0]=8; ic[1]=0; be16(ic,4,0x1234); be16(ic,6,1); be16(ic,2,csum(ic,0,8));
  return ipHdr([10,0,99,2],[10,0,99,1],1,ic);
}

// --- start serve.mjs ------------------------------------------------------
const child = spawn(process.execPath, ['serve.mjs', String(PORT), './browser'],
  { env: { ...process.env, HOSTDBG: '1' }, stdio: ['ignore','inherit','inherit'] });
await new Promise((r) => setTimeout(r, 700));

try {
  // 1. static: index.html and the wasm kernel
  const r1 = await fetch(`${URL}/`);
  ok(r1.status === 200 && (r1.headers.get('content-type')||'').includes('text/html'),
    `GET / -> 200 text/html (${r1.status} ${r1.headers.get('content-type')})`);
  const r2 = await fetch(`${URL}/netbsd`, { headers: { Range: '' } });
  const ct = r2.headers.get('content-type')||'';
  ok(r2.status === 200 && ct.includes('application/wasm'),
    `GET /netbsd -> 200 application/wasm (${r2.status} ${ct})`);

  // 2. ICMP echo over the relay
  await new Promise((resolve) => {
    const ws = new WebSocket(WURL); ws.binaryType = 'arraybuffer';
    let done = false;
    const finish = (cond, msg) => { if (done) return; done = true; ok(cond, msg); clearTimeout(to); try{ws.close();}catch{} resolve(); };
    const to = setTimeout(() => finish(false, 'ICMP echo reply (timeout)'), 4000);
    ws.onopen = () => ws.send(icmpEchoRequest());
    ws.onmessage = (e) => {
      const p = new Uint8Array(e.data);
      const ihl = (p[0]&0x0f)*4;
      finish(p[9]===1 && p[ihl]===0, `ICMP echo reply from relay (type=${p[ihl]} proto=${p[9]})`);
    };
    ws.onerror = () => finish(false, 'ICMP WS connect');
  });

  // 3. TCP fetch over the relay (guest -> 127.0.0.1:12288 echo server)
  await new Promise((resolve) => {
    const g=[10,0,99,2], peer=[127,0,0,1], sport=1234, dport=12288;
    let gseq=1000, peerSeq=null, gotBanner=false, done=false;
    const finish = (cond, msg) => { if (done) return; done = true; ok(cond, msg); clearTimeout(to); try{ws.close();}catch{} resolve(); };
    const ws = new WebSocket(WURL); ws.binaryType = 'arraybuffer';
    const to = setTimeout(() => finish(gotBanner, `TCP banner over relay (got=${gotBanner})`), 5000);
    ws.onopen = () => ws.send(tcpFrame(g, peer, sport, dport, gseq, 0, 0x02, null)); // SYN
    ws.onmessage = (e) => {
      const p = new Uint8Array(e.data); const ihl=(p[0]&0x0f)*4;
      if (p[9]!==6) return;
      const doff=(p[ihl+12]>>4)*4, flags=p[ihl+13], seq=u32be(p,ihl+4);
      const data=p.subarray(ihl+doff);
      if ((flags&0x12)===0x12 && peerSeq===null) {	// SYN-ACK
        peerSeq=(seq+1)>>>0; gseq=(gseq+1)>>>0;
        ws.send(tcpFrame(g, peer, sport, dport, gseq, peerSeq, 0x10, null)); // ACK
        return;
      }
      if (data.length) {
        const txt=Buffer.from(data).toString();
        if (txt.includes('SMOLBSD-RELAY-OK')) gotBanner=true;
        peerSeq=(peerSeq+data.length)>>>0;
        ws.send(tcpFrame(g, peer, sport, dport, gseq, peerSeq, 0x10, null)); // ACK data
        if (gotBanner) finish(true, `TCP banner over relay: ${JSON.stringify(txt.slice(0,20))}`);
      }
    };
    ws.onerror = () => finish(false, 'TCP WS connect');
  });
} catch (e) {
  ok(false, `exception: ${e.message}`);
} finally {
  child.kill('SIGKILL');
}
console.log(fails ? `\n${fails} FAILED` : '\nALL PASS');
process.exit(fails ? 1 : 0);
