/*	$NetBSD$ */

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

#ifndef _WASM_ROOTIMG_H_
#define _WASM_ROOTIMG_H_

/*
 * Root filesystem staging ABI between the kernel and the host loader.
 *
 * The host writes a raw FFS image into the linear memory at
 * WASM_ROOTIMG_ADDR before calling kernel_boot(); the kernel keeps
 * that span out of uvm's reach (pmap_bootstrap) and points md0 at it
 * via md_root_setconf() (dev/md.c with MEMORY_DISK_DYNAMIC +
 * MEMORY_DISK_HOOKS).  The host loader parses the two constants below
 * out of this header, so this file is the single source of truth.
 *
 * WASM_ROOTIMG_SIZE is the size of the staging REGION (and of md0),
 * not of any particular image: the host writes the image at the base
 * and leaves the rest zero, so a small FFS (the 19MB 'rescueroot'
 * partition) and a large one (the 511MB 'baseroot' partition of
 * base-i386.img) both mount on the same fixed md0 -- FFS only ever
 * reads fs_size blocks.  md0 is therefore 512MB for every image.
 */

#define	WASM_ROOTIMG_ADDR	0x60000000u	/* 1.5GB into linear memory (2GB map) */
#define	WASM_ROOTIMG_SIZE	0x20000000u	/* 512MB staging region */

/*
 * The rest of the wasm32 flat address map.  There is no MMU: every
 * address the kernel allocates is the memory it touches, so every
 * region must lie inside the linear memory and below the root image:
 *
 *   [0, __heap_base)                 kernel image, data, bss
 *   [__heap_base, WASM_KERNEL_ARENA_END)   kernel dynamic: kmem, kva,
 *                                          pools, uvm pages (pmap_
 *                                          bootstrap and
 *                                          pmap_virtual_space cap here)
 *   [WASM_KERNEL_ARENA_END, USRSTACK]      user address space (init's
 *                                          stack grows down from
 *                                          USRSTACK = VM_MAXUSER_ADDRESS,
 *                                          see include/vmparam.h)
 *   [USRSTACK, WASM_ROOTIMG_ADDR)          top-down user mmaps (ld.elf_so)
 *   [WASM_ROOTIMG_ADDR, +SIZE)       host-staged root image (never uvm)
 *
 * The arena is sized to hold many concurrent 32 MB i486 guest regions
 * (tmux: server + client + a shell per pane + commands); kmem is 3/4 of
 * it (pmap_bootstrap), so the arena size directly sets how many
 * processes run at once.  History: at the old 320 MB cap the ~213 MB
 * kmem fit only a handful of regions and tmux's fork returned ENOMEM;
 * the first repartition pushed the root image to 512 MB in a 1 GB linear
 * memory, freeing the 320-512 MB band (~298 MB kmem, ~9 regions).  This
 * is the second repartition: the linear memory is now 2 GB, so the root
 * image moves to 1.5 GB and the arena grows 448 MB -> 1472 MB (~1.1 GB
 * kmem, ~34 regions).  The user bands keep their 1 GB sizes (56 MB stack
 * + 8 MB top-down mmap) and simply relocate below the root image.  A
 * single i486 region is 32 MB (was 20) so a big-library binary like ssh
 * fits: ~10 MB of libs (libcrypto alone is 5.4 MB) plus libc's 4 MB
 * 2 MB-aligned stack mmap.
 */
#define	WASM_KERNEL_ARENA_END	0x5c000000u	/* 1472MB */
#define	WASM_USER_STACK_MAX	0x5f800000u	/* 1528MB: USRSTACK top */

#endif /* _WASM_ROOTIMG_H_ */
