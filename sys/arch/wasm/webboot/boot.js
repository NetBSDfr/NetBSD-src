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

// NetBSD/wasm browser host - UI thread.
//
// Boots the kernel automatically and relays its console to <pre>.
// The kernel itself runs in kernel_worker.js: its entry point never
// returns (the scheduler spins forever), so it cannot run on this
// thread without freezing the page.  Nothing here depends on the
// NetBSD source tree; see index.html for the two files to place
// alongside this one.
"use strict";

const pre = document.getElementById("console");
const status = document.getElementById("status");
const decoder = new TextDecoder();

let worker = null;

function boot() {
  if (worker)
    worker.terminate();
  pre.textContent = "";
  status.textContent = "booting...";
  status.style.color = "#7a7";

  worker = new Worker("kernel_worker.js");
  worker.onmessage = ({ data }) => {
    if (data.out !== undefined) {
      pre.textContent += decoder.decode(data.out, { stream: true });
      pre.scrollTop = pre.scrollHeight;
    } else if (data.done !== undefined) {
      status.textContent = data.done;
      status.style.color = data.fatal ? "#c66" : "#7a7";
    }
  };
  worker.onerror = (e) => {
    status.textContent = "host error";
    status.style.color = "#c66";
    pre.textContent += `\n[host] ${e.message}\n`;
  };

  // console input: forward printable keys to the kernel's input ring
  document.onkeydown = (e) => {
    if (!worker) return;
    let c = -1;
    if (e.key === "Enter") c = 13;
    else if (e.key === "Backspace") c = 127;
    else if (e.key.length === 1 && e.key.charCodeAt(0) >= 32
             && e.key.charCodeAt(0) < 127)
      c = e.key.charCodeAt(0);
    if (c < 0) return;
    e.preventDefault();
    worker.postMessage({ in: new Uint8Array([c]) });
  };
}

document.getElementById("boot").addEventListener("click", boot);
boot();
