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

/*
 * procfs(5) machine-dependent hooks for wasm.
 *
 * The wasm port has no machine-dependent procfs files (no /proc/N/xmmregs
 * or similar), so procfs_machdep_allocvp/rw/getattr are never reached and
 * procfs_machdep_validxmmregs is always false.  procfs_getcpuinfstr backs
 * the linux-compat /proc/cpuinfo formatting that procfs pulls in; a static
 * one-line description is enough.  These exist to satisfy the linker when
 * `file-system PROCFS' is enabled.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/mount.h>
#include <sys/proc.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#include <lib/libkern/libkern.h>

#include <miscfs/procfs/procfs.h>

int
procfs_getcpuinfstr(char *bf, size_t *len)
{
	static const char cpu[] =
	    "processor\t: 0\nvendor_id\t: wasm\nmodel name\t: NetBSD/wasm32\n";
	size_t n = sizeof(cpu) - 1;

	if (n > *len)
		n = *len;
	memcpy(bf, cpu, n);
	*len = n;
	return 0;
}

void
procfs_machdep_allocvp(struct vnode *vp)
{

	/* No machine-dependent procfs vnodes on wasm. */
}

int
procfs_machdep_rw(struct lwp *curl, struct lwp *l, struct pfsnode *pfs,
    struct uio *uio)
{

	return EIO;
}

int
procfs_machdep_getattr(struct vnode *vp, struct vattr *vap, struct proc *procp)
{

	return EINVAL;
}

int
procfs_machdep_validxmmregs(struct lwp *l, struct mount *mp)
{

	return 0;
}
