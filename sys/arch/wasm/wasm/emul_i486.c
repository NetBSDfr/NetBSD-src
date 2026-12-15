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
 * 3. Neither the name of the University nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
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

#ifdef _KERNEL
#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");
#endif

/*
 * i486-class interpreter core.  Flat 32-bit mode, no paging: guest VA
 * -> host via hbase + (va - vbase).  %gs is emulated as the TLS block
 * (vm->tls_base); lock prefixes execute non-atomically (single guest);
 * rep/repne string ops and 16-bit operand size are supported.
 * Unknown insns -> I486_FAULT.
 */

#include "emul_i486.h"

#ifdef _KERNEL
void printf(const char *, ...);
#else
#include <stdio.h>
#endif

#define	FL_W	(I486_CF | I486_SF | I486_ZF | I486_OF)

uint8_t *
i486_h(struct i486_mem *m, uint32_t va)
{

	return (va >= m->vbase && (uint32_t)(va - m->vbase) < m->size)
	    ? m->hbase + (va - m->vbase) : NULL;
}

static uint32_t
sz_mask(int sz)
{

	return sz == 1 ? 0xffu : sz == 2 ? 0xffffu : 0xffffffffu;
}

static uint32_t
sz_sign(int sz)
{

	return 1u << (sz * 8 - 1);
}

static uint32_t
sext(uint32_t v, int sz)
{
	uint32_t bit = sz_sign(sz);

	return (v & bit) ? v | ~sz_mask(sz) : v & sz_mask(sz);
}

/*
 * Memory fast path: the guest address space is one flat region (vm->m), so
 * an access is a range check plus one little-endian load/store.  The memcpy
 * forms emit single wasm i32/i16 loads (unaligned is architectural in wasm,
 * and both sides are LE); previously each access paid an out-of-line
 * i486_h() call and a per-byte accumulation loop -- the per-access tax on
 * the interpreter's hottest operation.
 *
 * sz is always 1, 2, or 4 at every rd_mem/wr_mem call site: the integer
 * paths pass literal 1/2/4 or a value derived from (op & 1) ? 4 : 1.  FPU
 * and SSE memory operands (which use 8- and 10-byte real/temporal forms,
 * and 16-byte XMM) never route through here -- they use the dedicated
 * fp_load/fp_store and x_rd/x_st accessors that address guest memory via
 * i486_h() directly.  So the sz>=5 fallback to a 4-byte access below is
 * unreachable; do not add wider generic callers.
 */
static inline int __attribute__((always_inline))
rd_mem(struct i486_vm *vm, uint32_t va, int sz, uint32_t *out)
{
	uint8_t *p;

	if (__predict_false(va < vm->m.vbase ||
	    va - vm->m.vbase + (uint32_t)sz > vm->m.size)) {
		vm->fault_va = va;
		return -1;
	}
	p = vm->m.hbase + (va - vm->m.vbase);
	if (sz == 4)
		__builtin_memcpy(out, p, 4);
	else if (sz == 2) {
		uint16_t v16;

		__builtin_memcpy(&v16, p, 2);
		*out = v16;
	} else {
		*out = *p;
	}
#ifdef I486_WATCH
	if (vm->watch_lo && va >= vm->watch_lo && va < vm->watch_hi) {
		extern void i486_watch(struct i486_vm *, uint32_t, int,
		    uint32_t, int);
		i486_watch(vm, va, sz, *out, 0);
	}
#endif
	return 0;
}

static inline int __attribute__((always_inline))
wr_mem(struct i486_vm *vm, uint32_t va, int sz, uint32_t v)
{
	uint8_t *p;

	if (__predict_false(va < vm->m.vbase ||
	    va - vm->m.vbase + (uint32_t)sz > vm->m.size)) {
		vm->fault_va = va;
		return -1;
	}
	p = vm->m.hbase + (va - vm->m.vbase);
	if (sz == 1)
		*p = (uint8_t)v;
	else if (sz == 2) {
		uint16_t v16 = (uint16_t)v;

		__builtin_memcpy(p, &v16, 2);
	} else {
		__builtin_memcpy(p, &v, 4);
	}
#ifdef I486_WATCH
	if (vm->watch_lo && va >= vm->watch_lo && va < vm->watch_hi) {
		extern void i486_watch(struct i486_vm *, uint32_t, int,
		    uint32_t, int);
		i486_watch(vm, va, sz, v, 1);
	}
#endif
	return 0;
}

static inline int __attribute__((always_inline))
fetch8(struct i486_vm *vm, uint32_t *out)
{
	uint32_t va = vm->s.eip;

	if (__predict_false(va < vm->m.vbase ||
	    va - vm->m.vbase >= vm->m.size)) {
		vm->fault_va = va;
		return -1;
	}
	*out = *(vm->m.hbase + (va - vm->m.vbase));
	vm->s.eip = va + 1;
	return 0;
}

static inline int
fetch16(struct i486_vm *vm, uint32_t *out)
{

	if (rd_mem(vm, vm->s.eip, 2, out))
		return -1;
	vm->s.eip += 2;
	return 0;
}

static int
fetch32(struct i486_vm *vm, uint32_t *out)
{

	if (rd_mem(vm, vm->s.eip, 4, out))
		return -1;
	vm->s.eip += 4;
	return 0;
}

static int
fetch_imm(struct i486_vm *vm, int sz, uint32_t *out)
{

	if (sz == 1)
		return fetch8(vm, out);
	if (sz == 2)
		return fetch16(vm, out);
	return fetch32(vm, out);
}

static void
push32(struct i486_vm *vm, uint32_t v)
{

	vm->s.regs[R_ESP] -= 4;
	wr_mem(vm, vm->s.regs[R_ESP], 4, v);
}

static uint32_t
pop32(struct i486_vm *vm)
{
	uint32_t v = 0;

	rd_mem(vm, vm->s.regs[R_ESP], 4, &v);
	vm->s.regs[R_ESP] += 4;
	return v;
}

/* register file access with operand size (byte regs include ah..bh) */
static inline uint32_t __attribute__((always_inline))
reg_r(struct i486_vm *vm, int idx, int sz)
{
	uint32_t r;

	if (sz == 4)
		return vm->s.regs[idx];
	if (sz == 2)
		return vm->s.regs[idx] & 0xffff;
	r = idx < 4 ? vm->s.regs[idx] : vm->s.regs[idx - 4] >> 8;
	return r & 0xff;
}

static inline void __attribute__((always_inline))
reg_w(struct i486_vm *vm, int idx, int sz, uint32_t v)
{

	if (sz == 4) {
		vm->s.regs[idx] = v;
	} else if (sz == 2) {
		vm->s.regs[idx] = (vm->s.regs[idx] & ~0xffffu) | (v & 0xffff);
	} else if (idx < 4) {
		vm->s.regs[idx] = (vm->s.regs[idx] & ~0xffu) | (v & 0xff);
	} else {
		idx -= 4;
		vm->s.regs[idx] = (vm->s.regs[idx] & ~0xff00u) |
		    ((v & 0xff) << 8);
	}
}

/* flags: results are passed pre-masked to sz */
static inline void __attribute__((always_inline))
set_logic_flags(struct i486_vm *vm, uint32_t r, int sz)
{

	vm->s.eflags &= ~FL_W;
	if ((r & sz_mask(sz)) == 0)
		vm->s.eflags |= I486_ZF;
	if (r & sz_sign(sz))
		vm->s.eflags |= I486_SF;
}

static inline void __attribute__((always_inline))
set_add_flags(struct i486_vm *vm, uint64_t a, uint64_t b, uint32_t r, int sz)
{
	uint32_t m = sz_mask(sz), sign = sz_sign(sz);
	uint32_t a32 = (uint32_t)a & m, b32 = (uint32_t)b & m;

	r &= m;
	vm->s.eflags &= ~FL_W;
	if (r == 0)
		vm->s.eflags |= I486_ZF;
	if (r & sign)
		vm->s.eflags |= I486_SF;
	if ((uint64_t)a32 + b > m)
		vm->s.eflags |= I486_CF;
	if (((a32 ^ r) & (b32 ^ r) & sign) != 0)
		vm->s.eflags |= I486_OF;
}

static inline void __attribute__((always_inline))
set_sub_flags(struct i486_vm *vm, uint64_t a, uint64_t b, uint32_t r, int sz)
{
	uint32_t m = sz_mask(sz), sign = sz_sign(sz);
	uint32_t a32 = (uint32_t)a & m, b32 = (uint32_t)b & m;

	r &= m;
	vm->s.eflags &= ~FL_W;
	if (r == 0)
		vm->s.eflags |= I486_ZF;
	if (r & sign)
		vm->s.eflags |= I486_SF;
	if (a32 < b)
		vm->s.eflags |= I486_CF;
	if (((a32 ^ b32) & (a32 ^ r) & sign) != 0)
		vm->s.eflags |= I486_OF;
}

static inline int __attribute__((always_inline))
cond_taken(struct i486_vm *vm, int cc)
{
	uint32_t f = vm->s.eflags;
	int cf = !!(f & I486_CF), zf = !!(f & I486_ZF);
	int sf = !!(f & I486_SF), of = !!(f & I486_OF);

	switch (cc) {
	case 0x0: return of;		/* O */
	case 0x1: return !of;		/* NO */
	case 0x2: return cf;		/* B */
	case 0x3: return !cf;		/* AE */
	case 0x4: return zf;		/* E */
	case 0x5: return !zf;		/* NE */
	case 0x6: return cf || zf;	/* BE */
	case 0x7: return !cf && !zf;	/* A */
	case 0x8: return sf;		/* S */
	case 0x9: return !sf;		/* NS */
	case 0xA: return !!(f & I486_PF);	/* P */
	case 0xB: return !(f & I486_PF);	/* NP */
	case 0xC: return sf != of;	/* L */
	case 0xD: return sf == of;	/* GE */
	case 0xE: return zf || sf != of;	/* LE */
	default:  return !zf && sf == of;	/* G */
	}
}

/*
 * modrm decode.  reg = reg field; rmreg/isreg/va describe the r/m
 * operand; memory effective addresses get the active segment base.
 */
struct rm {
	int reg;
	int rmreg;
	int isreg;
	uint32_t va;
};

static inline int __attribute__((always_inline))
decode_modrm(struct i486_vm *vm, struct rm *rm)
{
	uint32_t m, sib = 0, disp = 0;
	int mod, scale = 0, idx = -1;

	if (fetch8(vm, &m))
		return -1;
	mod = m >> 6;
	rm->reg = (m >> 3) & 7;
	rm->isreg = (mod == 3);
	rm->rmreg = m & 7;
	rm->va = 0;

	if (mod == 3)
		return 0;

	if ((m & 7) == 4) {		/* SIB */
		if (fetch8(vm, &sib))
			return -1;
		scale = (sib >> 6) & 3;
		idx = (sib >> 3) & 7;
		if (idx == R_ESP)
			idx = -1;	/* no index encoded as ESP */
		if ((sib & 7) == R_EBP && mod == 0) {
			/* base field means disp32 */
			if (fetch32(vm, &disp))
				return -1;
			rm->va = disp;
		} else
			rm->va = vm->s.regs[sib & 7];	/* incl. esp */
	} else if ((m & 7) == 5 && mod == 0) {
		if (fetch32(vm, &disp))
			return -1;
		rm->va = disp;
		rm->va += vm->seg;
		return 0;
	} else
		rm->va = vm->s.regs[m & 7];

	if (idx >= 0)
		rm->va += vm->s.regs[idx] << scale;

	if (mod == 1) {
		uint32_t d8;
		if (fetch8(vm, &d8))
			return -1;
		rm->va += (uint32_t)(int32_t)(int8_t)d8;
	} else if (mod == 2) {
		if (fetch32(vm, &disp))
			return -1;
		rm->va += disp;
	}
	rm->va += vm->seg;
	return 0;
}

static inline int __attribute__((always_inline))
rm_read(struct i486_vm *vm, struct rm *rm, int sz, uint32_t *out)
{

	if (rm->isreg) {
		*out = reg_r(vm, rm->rmreg, sz);
		return 0;
	}
	return rd_mem(vm, rm->va, sz, out);
}

static inline int __attribute__((always_inline))
rm_write(struct i486_vm *vm, struct rm *rm, int sz, uint32_t v)
{

	if (rm->isreg) {
		reg_w(vm, rm->rmreg, sz, v);
		return 0;
	}
	return wr_mem(vm, rm->va, sz, v);
}

/* ALU cores: alu = (opcode >> 3) & 7 */
static inline int __attribute__((always_inline))
alu_exec(struct i486_vm *vm, int alu, uint32_t a, uint32_t b, int sz,
    uint32_t *res)
{
	uint32_t m = sz_mask(sz), r, cf = vm->s.eflags & I486_CF;

	switch (alu) {
	case 0: /* add */
		r = (a + b) & m;
		set_add_flags(vm, a, b, r, sz);
		break;
	case 1: /* or */
		r = (a | b) & m;
		set_logic_flags(vm, r, sz);
		break;
	case 2: /* adc */
		r = (a + b + cf) & m;
		set_add_flags(vm, a, (uint64_t)b + cf, r, sz);
		break;
	case 3: /* sbb */
		r = (a - b - cf) & m;
		set_sub_flags(vm, a, (uint64_t)b + cf, r, sz);
		break;
	case 4: /* and */
		r = a & b;
		set_logic_flags(vm, r, sz);
		vm->s.eflags &= ~(I486_CF | I486_OF);
		break;
	case 5: /* sub */
		r = (a - b) & m;
		set_sub_flags(vm, a, b, r, sz);
		break;
	case 6: /* xor */
		r = (a ^ b) & m;
		set_logic_flags(vm, r, sz);
		vm->s.eflags &= ~(I486_CF | I486_OF);
		break;
	default: /* cmp */
		r = (a - b) & m;
		set_sub_flags(vm, a, b, r, sz);
		*res = a;
		return 1;		/* no writeback */
	}
	*res = r;
	return 0;
}

/* shift/rotate group: dir 0 left, 1 right; type 0 shl/shr, 1 sar */
static inline int __attribute__((always_inline))
shift_exec(struct i486_vm *vm, struct rm *rm, int sz, uint32_t cnt, int dir,
    int arith)
{
	uint32_t v, r, m = sz_mask(sz), sign = sz_sign(sz), cf;

	if (rm_read(vm, rm, sz, &v))
		return -1;
	cnt &= 0x1f;
	if (cnt == 0)
		return 0;
	v &= m;
	cf = 0;
	if (dir == 0) {			/* shl */
		r = (v << cnt) & m;
		if (cnt <= sz * 8)
			cf = (v >> (sz * 8 - cnt)) & 1;
	} else if (arith && (v & sign)) {
		/*
		 * Arithmetic right shift: fill the vacated high bits of
		 * the operand size with 1s.  (v | ~m) >> cnt only works
		 * for sz < 4; for 32-bit operands ~m == 0 and the shift
		 * degenerates into a logical one, silently corrupting
		 * every negative value (btyacc token clamp, tzcode
		 * negative-time arithmetic).
		 */
		if (cnt >= sz * 8)
			r = m;
		else
			r = ((v >> cnt) | (m << (sz * 8 - cnt))) & m;
		cf = (v >> (cnt - 1)) & 1;
	} else {
		r = (v >> cnt) & m;
		cf = (v >> (cnt - 1)) & 1;
	}
	vm->s.eflags &= ~I486_OF;
	if (cnt == 1 && dir == 0 && ((r ^ v) & sign))
		vm->s.eflags |= I486_OF;
	set_logic_flags(vm, r, sz);
	vm->s.eflags = (vm->s.eflags & ~I486_CF) | (cf ? I486_CF : 0);
	return rm_write(vm, rm, sz, r);
}

/*
 * Rotate group: ROL/ROR/RCL/RCR (rm.reg 0..3).  shift_exec() only implements
 * shl/shr/sar, so without this the rotate sub-opcodes were silently executed as
 * shifts -- the guest libc's htons/ntohs (ror $8) became a logical right shift,
 * zeroing the low byte of every 16-bit byte-swapped value (notably the
 * destination port in connect(), which then hit sin_port==0 -> EADDRNOTAVAIL).
 */
static inline int __attribute__((always_inline))
rotate_exec(struct i486_vm *vm, struct rm *rm, int sz, uint32_t cnt, int sub)
{
	uint32_t v, r, m = sz_mask(sz);
	int w = sz * 8;
	int cf_in = (vm->s.eflags & I486_CF) ? 1 : 0;
	int cf = 0, of = 0;

	if (rm_read(vm, rm, sz, &v))
		return -1;
	v &= m;
	cnt &= 0x1f;
	if (cnt == 0)
		return 0;
	if (sub <= 1) {		/* ROL / ROR */
		int c = cnt % w;
		if (c == 0)
			return 0;
		if (sub == 0) {		/* ROL */
			r = ((v << c) | (v >> (w - c))) & m;
			cf = r & 1;
			if (cnt == 1)
				of = ((r >> (w - 1)) ^ cf) & 1;
		} else {		/* ROR */
			r = ((v >> c) | (v << (w - c))) & m;
			cf = (r >> (w - 1)) & 1;
			if (cnt == 1)
				of = ((r >> (w - 1)) ^ (r >> (w - 2))) & 1;
		}
	} else {		/* RCL / RCR: rotate through carry, w+1 bits */
		uint64_t full, mask1 = (1ULL << (w + 1)) - 1;
		int c;
		full = (((uint64_t)cf_in << w) | v) & mask1;
		c = cnt % (w + 1);
		if (c == 0)
			return 0;
		if (sub == 2)		/* RCL */
			full = ((full << c) | (full >> (w + 1 - c))) & mask1;
		else			/* RCR */
			full = ((full >> c) | (full << (w + 1 - c))) & mask1;
		cf = (full >> w) & 1;
		r = (uint32_t)(full & m);
	}
	set_logic_flags(vm, r, sz);
	vm->s.eflags = (vm->s.eflags & ~(I486_CF | I486_OF)) |
	    (cf ? I486_CF : 0) | (of ? I486_OF : 0);
	return rm_write(vm, rm, sz, r);
}

/* f6/f7 group: test/not/neg/mul/imul/div/idiv */
static inline int __attribute__((always_inline))
grp_unary(struct i486_vm *vm, struct rm *rm, int sz, int sub,
    uint32_t imm)
{
	uint32_t v, r, m = sz_mask(sz);
	uint64_t acc, dvd, q;

	if (sub <= 1) {		/* test */
		if (rm_read(vm, rm, sz, &v))
			return -1;
		set_logic_flags(vm, v & imm, sz);
		vm->s.eflags &= ~(I486_CF | I486_OF);
		return 0;
	}
	if (rm_read(vm, rm, sz, &v))
		return -1;
	switch (sub) {
	case 2: /* not */
		return rm_write(vm, rm, sz, (~v) & m);
	case 3: /* neg */
		r = (0 - v) & m;
		set_sub_flags(vm, 0, v, r, sz);
		return rm_write(vm, rm, sz, r);
	case 4: /* mul */
	case 5: /* imul */
		if (sz == 1) {
			acc = sub == 4 ? (uint64_t)reg_r(vm, R_EAX, 1) * v :
			    (uint64_t)(int64_t)(int8_t)reg_r(vm, R_EAX, 1) *
			    (int64_t)(int8_t)v;
			acc &= 0xffff;
			reg_w(vm, R_EAX, 2, acc);
			vm->s.eflags &= ~(I486_CF | I486_OF);
			if (acc & 0xff00)
				vm->s.eflags |= I486_CF | I486_OF;
			return 0;
		}
		if (sz == 2) {
			uint32_t ax = reg_r(vm, R_EAX, 2);
			acc = sub == 4 ? (uint64_t)ax * v :
			    (uint64_t)(int64_t)(int16_t)ax *
			    (int64_t)(int16_t)v;
			acc &= 0xffffffffu;
			reg_w(vm, R_EAX, 2, acc & 0xffff);
			reg_w(vm, R_EDX, 2, acc >> 16);
			vm->s.eflags &= ~(I486_CF | I486_OF);
			if (acc >> 16)
				vm->s.eflags |= I486_CF | I486_OF;
			return 0;
		}
		acc = sub == 4 ?
		    (uint64_t)vm->s.regs[R_EAX] * v :
		    (uint64_t)(int64_t)(int32_t)vm->s.regs[R_EAX] *
		    (int64_t)(int32_t)v;
		vm->s.regs[R_EAX] = acc & 0xffffffffu;
		vm->s.regs[R_EDX] = acc >> 32;
		vm->s.eflags &= ~(I486_CF | I486_OF);
		if (vm->s.regs[R_EDX])
			vm->s.eflags |= I486_CF | I486_OF;
		return 0;
	case 6: /* div */
	case 7: /* idiv */
		if (sz == 1) {
			dvd = reg_r(vm, R_EAX, 2);
			if (v == 0)
				return -1;
			if (sub == 6) {
				q = dvd / v;
				if (q > 0xff)
					return -1;
				r = (q << 8) | (dvd % v);
				reg_w(vm, R_EAX, 2, r);
			} else {
				int64_t n = (int64_t)(int16_t)dvd, d =
				    (int8_t)v, qq = n / d;
				if (qq > 127 || qq < -128)
					return -1;
				r = (((uint32_t)qq & 0xff) << 8) |
				    ((uint32_t)(n % d) & 0xff);
				reg_w(vm, R_EAX, 2, r);
			}
			return 0;
		}
		if (sz == 2) {
			uint32_t ax = reg_r(vm, R_EAX, 2), dx =
			    reg_r(vm, R_EDX, 2);
			dvd = ((uint64_t)dx << 16) | ax;
			if (v == 0)
				return -1;
			if (sub == 6) {
				q = dvd / v;
				if (q > 0xffff)
					return -1;
				reg_w(vm, R_EAX, 2, q);
				reg_w(vm, R_EDX, 2, dvd % v);
			} else {
				int64_t n = (int64_t)(int32_t)(uint32_t)dvd;
				int32_t d = (int16_t)v;
				int64_t qq = n / d;
				if (qq > 32767 || qq < -32768)
					return -1;
				reg_w(vm, R_EAX, 2, (uint32_t)qq);
				reg_w(vm, R_EDX, 2, (uint32_t)(n % d));
			}
			return 0;
		}
		if (v == 0)
			return -1;
		dvd = ((uint64_t)vm->s.regs[R_EDX] << 32) | vm->s.regs[R_EAX];
		if (sub == 6) {
			q = dvd / v;
			if (q > 0xffffffffu)
				return -1;
			vm->s.regs[R_EAX] = q;
			vm->s.regs[R_EDX] = dvd % v;
		} else {
			int64_t n = (int64_t)dvd, d = (int32_t)v, qq = n / d;
			if (qq > 0x7fffffffLL || qq < -0x80000000LL)
				return -1;
			vm->s.regs[R_EAX] = (uint32_t)qq;
			vm->s.regs[R_EDX] = (uint32_t)(n % d);
		}
		return 0;
	}
	return -1;
}

/* string op step; returns -1 on bad address */
static int
string_step(struct i486_vm *vm, int op, int sz, int step)
{
	uint32_t a, b, v;

	switch (op) {
	case 0xa4: case 0xa5:		/* movs */
		if (rd_mem(vm, vm->s.regs[R_ESI] + vm->seg, sz, &v) ||
		    wr_mem(vm, vm->s.regs[R_EDI], sz, v))
			return -1;
		vm->s.regs[R_ESI] += step;
		vm->s.regs[R_EDI] += step;
		break;
	case 0xaa: case 0xab:		/* stos */
		v = reg_r(vm, R_EAX, sz);
		if (wr_mem(vm, vm->s.regs[R_EDI], sz, v))
			return -1;
		vm->s.regs[R_EDI] += step;
		break;
	case 0xac: case 0xad:		/* lods */
		if (rd_mem(vm, vm->s.regs[R_ESI] + vm->seg, sz, &v))
			return -1;
		reg_w(vm, R_EAX, sz, v);
		vm->s.regs[R_ESI] += step;
		break;
	case 0xa6: case 0xa7:		/* cmps */
		if (rd_mem(vm, vm->s.regs[R_ESI] + vm->seg, sz, &a) ||
		    rd_mem(vm, vm->s.regs[R_EDI], sz, &b))
			return -1;
		set_sub_flags(vm, a, b, (a - b) & sz_mask(sz), sz);
		vm->s.regs[R_ESI] += step;
		vm->s.regs[R_EDI] += step;
		break;
	case 0xae: case 0xaf:		/* scas */
		if (rd_mem(vm, vm->s.regs[R_EDI], sz, &b))
			return -1;
		a = reg_r(vm, R_EAX, sz);
		set_sub_flags(vm, a, b, (a - b) & sz_mask(sz), sz);
		vm->s.regs[R_EDI] += step;
		break;
	default:
		return -1;
	}
	return 0;
}

/*
 * x87 FPU emulation, double-backed: ST(i) = fpreg[(fptop + i) & 7].
 * wasm32 has no 80-bit long double, so extended values are rounded to
 * double on load and widened on store -- enough to run stock i386 libm
 * and shell math.  Implements the common subset: loads/stores (float,
 * double, extended, integer), arithmetic, comparisons (incl. FCOMI ->
 * EFLAGS), stack ops, constants, and control/status.  Rare environment
 * ops (FLDENV/FSTENV/FNSAVE/FRSTOR) are accepted as no-ops.
 */
#define	FPT(v, i)	((v)->fpreg[((v)->fptop + (i)) & 7])

/* round-to-nearest-even (default x87 rounding) for FIST/FISTP */
static double
fp_rint(double d)
{
	const double magic = 6755399441055744.0;	/* 1.5 * 2^52 */

	if (d > -4503599627370496.0 && d < 4503599627370496.0)
		return (d + magic) - magic;
	return d;
}

static double
fp_pow2(int k)
{
	union { double d; uint64_t u; } x;

	if (k >= 1024)
		x.u = 0x7ff0000000000000ULL;		/* +inf */
	else if (k < -1074)
		x.u = 0;
	else if (k >= -1022)
		x.u = (uint64_t)(k + 1023) << 52;
	else
		x.u = 1ULL << (k + 1074);		/* subnormal */
	return x.d;
}

/* status word as seen by FSTSW: condition codes + top-of-stack field */
static uint16_t
fp_sw(struct i486_vm *vm)
{

	/* TOP field is bits 11-13; C3 (bit 14) and B (bit 15) must be
	 * preserved -- masking 0xE000 here clobbered C3, so every
	 * FSTSW+SAHF comparison saw ZF=0 (e.g. gdtoa's !dval(&d) zero
	 * test failed and dtoa(0.0) fell through to pow5mult). */
	return (uint16_t)((vm->fpsw & ~0x3800u) | ((vm->fptop & 7) << 11));
}

/* load a guest float/double/extended/integer as a double */
static int
fp_load(struct i486_vm *vm, uint32_t va, int kind, double *out)
{
	uint8_t *p = i486_h(&vm->m, va);
	uint64_t mant = 0, u64 = 0;
	uint32_t u = 0;
	int i, sz, sign, exp;

	switch (kind) {
	case 0: sz = 4; break;		/* float */
	case 1: sz = 8; break;		/* double */
	case 2: sz = 10; break;		/* extended */
	case 3: sz = 2; break;		/* int16 */
	case 4: sz = 4; break;		/* int32 */
	case 5: sz = 8; break;		/* int64 */
	default: return -1;
	}
	if (p == NULL || (uint32_t)(va - vm->m.vbase) + sz > vm->m.size) {
		vm->fault_va = va;
		return -1;
	}
	switch (kind) {
	case 0:
		for (i = 0; i < 4; i++)
			u |= (uint32_t)p[i] << (8 * i);
		{ union { float f; uint32_t u; } x; x.u = u; *out = x.f; }
		break;
	case 1:
		for (i = 0; i < 8; i++)
			u64 |= (uint64_t)p[i] << (8 * i);
		{ union { double d; uint64_t u; } x; x.u = u64; *out = x.d; }
		break;
	case 2:
		for (i = 0; i < 8; i++)
			mant |= (uint64_t)p[i] << (8 * i);
		exp = p[8] | (p[9] << 8);
		sign = (exp >> 15) & 1;
		exp &= 0x7fff;
		if (exp == 0 && mant == 0)
			*out = 0.0;
		else if (exp == 0x7fff) {
			union { double d; uint64_t u; } x;
			x.u = (mant & 0x8000000000000000ULL) ?
			    0x7ff8000000000000ULL : 0x7ff0000000000000ULL;
			*out = sign ? -x.d : x.d;
		} else
			*out = (double)mant * fp_pow2(exp - 16383 - 63) *
			    (sign ? -1.0 : 1.0);
		break;
	case 3:
		*out = (double)(int16_t)(p[0] | (p[1] << 8));
		break;
	case 4:
		*out = (double)(int32_t)(p[0] | p[1] << 8 | p[2] << 16 |
		    (uint32_t)p[3] << 24);
		break;
	case 5: {
		uint64_t q = 0;
		for (i = 0; i < 8; i++)
			q |= (uint64_t)p[i] << (8 * i);
		*out = (double)(int64_t)q;
		break;
	}
	}
	return 0;
}

/* store a double to guest memory as float/double/extended/integer */
static int
fp_store(struct i486_vm *vm, uint32_t va, int kind, double d)
{
	uint8_t *p = i486_h(&vm->m, va);
	union { double d; uint64_t u; } du;
	union { float f; uint32_t u; } fu;
	int i, sz, sign, be, e, exp;
	uint64_t frac, mant, m;

	switch (kind) {
	case 0: sz = 4; break;
	case 1: sz = 8; break;
	case 2: sz = 10; break;
	case 3: sz = 2; break;
	case 4: sz = 4; break;
	case 5: sz = 8; break;
	default: return -1;
	}
	if (p == NULL || (uint32_t)(va - vm->m.vbase) + sz > vm->m.size) {
		vm->fault_va = va;
		return -1;
	}
	switch (kind) {
	case 0:
		fu.f = (float)d;
		for (i = 0; i < 4; i++)
			p[i] = fu.u >> (8 * i);
		break;
	case 1:
		du.d = d;
		for (i = 0; i < 8; i++)
			p[i] = du.u >> (8 * i);
		break;
	case 2:
		du.d = d;
		sign = (du.u >> 63) & 1;
		be = (du.u >> 52) & 0x7ff;
		frac = du.u & 0xfffffffffffffULL;
		if (be == 0x7ff) {
			exp = 0x7fff;
			mant = frac ? 0xc000000000000000ULL :
			    0x8000000000000000ULL;
		} else if (be == 0 && frac == 0) {
			exp = 0;
			mant = 0;
		} else {
			e = (be == 0) ? -1074 : be - 1023;
			m = (be == 0) ? frac : (frac | (1ULL << 52));
			mant = m << 11;		/* integer bit -> bit 63 */
			exp = e + 16383;
		}
		if (sign)
			exp |= 0x8000;
		for (i = 0; i < 8; i++)
			p[i] = mant >> (8 * i);
		p[8] = exp & 0xff;
		p[9] = (exp >> 8) & 0xff;
		break;
	case 3: {
		int32_t h = (int32_t)fp_rint(d);
		p[0] = h & 0xff;
		p[1] = (h >> 8) & 0xff;
		break;
	}
	case 4: {
		int32_t w = (int32_t)fp_rint(d);
		for (i = 0; i < 4; i++)
			p[i] = w >> (8 * i);
		break;
	}
	case 5: {
		int64_t q = (int64_t)fp_rint(d);
		for (i = 0; i < 8; i++)
			p[i] = (uint64_t)q >> (8 * i);
		break;
	}
	}
	return 0;
}

/* set fpsw condition codes for a vs b; pop = number of ST to pop */
static void
fp_cmp(struct i486_vm *vm, double a, double b, int pop)
{
	int c0, c2, c3;

	if (a != a || b != b) {
		c3 = c2 = c0 = 1;		/* unordered */
	} else if (a > b) {
		c3 = c2 = c0 = 0;
	} else if (a < b) {
		c3 = c2 = 0; c0 = 1;
	} else {
		c3 = 1; c2 = c0 = 0;
	}
	vm->fpsw = (uint16_t)((vm->fpsw & ~((1u << 8) | (1u << 10) |
	    (1u << 14))) | (c0 << 8) | (c2 << 10) | (c3 << 14));
	if (pop)
		vm->fptop = (vm->fptop + pop) & 7;
}

/* FCOMI/FUCOMI: set EFLAGS ZF/CF from a vs b (PF untracked) */
static void
fp_cmpi(struct i486_vm *vm, double a, double b, int pop)
{
	uint32_t f = vm->s.eflags & ~(I486_ZF | I486_CF);

	if (a != a || b != b)
		f |= I486_ZF | I486_CF;
	else if (a < b)
		f |= I486_CF;
	else if (a == b)
		f |= I486_ZF;
	vm->s.eflags = f;
	if (pop)
		vm->fptop = (vm->fptop + pop) & 7;
}

/* ST(0) <op> b; op: 0 add 1 mul 2 com 3 comp 4 sub 5 subr 6 div 7 divr */
static void
fp_arith(struct i486_vm *vm, int op, double b, int pop)
{
	double a = FPT(vm, 0);

	switch (op) {
	case 0: FPT(vm, 0) = a + b; break;
	case 1: FPT(vm, 0) = a * b; break;
	case 2: fp_cmp(vm, a, b, 0); return;
	case 3: fp_cmp(vm, a, b, 1); return;
	case 4: FPT(vm, 0) = a - b; break;
	case 5: FPT(vm, 0) = b - a; break;
	case 6: FPT(vm, 0) = a / b; break;
	case 7: FPT(vm, 0) = b / a; break;
	}
	if (pop)
		vm->fptop = (vm->fptop + pop) & 7;
}

static void
fp_init(struct i486_vm *vm)
{

	vm->fptop = 0;
	vm->fpsw = 0;
	vm->fpcw = 0x037f;
}

/*
 * x87 transcendental helpers.  The kernel links no libm, so these are
 * self-contained double routines built from add/sub/mul/div and IEEE-754 bit
 * manipulation.  They back the D9 /7 group (F2XM1/FYL2X/FYL2XP1/FSQRT/
 * FRNDINT/FSCALE/FPREM/FPREM1) that libm's __ieee754_exp/_log/_sqrt
 * depend on; without them those instructions silently no-op and exp/log
 * return garbage (which once made ps(1) compute 0.0/0.0 = NaN and hang
 * in gdtoa formatting %cpu).  Accuracy is ~1e-12, ample for the guest.
 */
static double
fp_round_nearest(double x)
{
	double t = (double)(long long)x;	/* truncate toward 0 */
	double r = x - t;

	if (r > 0.5)
		t += 1.0;
	else if (r == 0.5 && (((long long)t) & 1))
		t += 1.0;
	else if (r < -0.5)
		t -= 1.0;
	else if (r == -0.5 && (((long long)t) & 1))
		t -= 1.0;
	return t;
}

static double
fp_ldexp2(double x, int n)
{
	union { double d; uint64_t u; } v;

	v.d = x;
	if (n > 2046)
		n = 2046;
	else if (n < -2046)
		n = -2046;
	v.u += (uint64_t)n << 52;
	return v.d;
}

static double
fp_sqrt(double x)
{
	union { double d; uint64_t u; } v;
	int i;

	if (x == 0.0)
		return x;
	if (x < 0.0)
		return (x - x) / (x - x);	/* NaN */
	v.d = x;
	v.u = (v.u >> 1) + 0x1fc0000000000000ULL;	/* ~sqrt seed */
	for (i = 0; i < 5; i++)
		v.d = 0.5 * (v.d + x / v.d);	/* Newton */
	return v.d;
}

static double
fp_exp2(double x)
{
	double n = fp_round_nearest(x);
	double f = x - n;			/* f in [-0.5, 0.5] */
	double t = f * 0.69314718055994530942;	/* f*ln2 */
	double p;

	/* e^t via Taylor to t^12 (|t| <= 0.35 -> ~1e-13) */
	p = 1.0 / 3628800.0;
	p = 1.0 / 362880.0 + t * p;
	p = 1.0 / 40320.0 + t * p;
	p = 1.0 / 5040.0 + t * p;
	p = 1.0 / 720.0 + t * p;
	p = 1.0 / 120.0 + t * p;
	p = 1.0 / 24.0 + t * p;
	p = 1.0 / 6.0 + t * p;
	p = 0.5 + t * p;
	p = 1.0 + t * p;
	return fp_ldexp2(p, (int)n);
}

static double
fp_log2(double x)
{
	union { double d; uint64_t u; } v;
	double m, f, s, p;
	int e;

	if (x == 0.0)
		return -(1.0 / 0.0);		/* -inf */
	if (x < 0.0)
		return (x - x) / (x - x);	/* NaN */
	v.d = x;
	e = (int)((v.u >> 52) & 0x7ff) - 1023;
	v.u = (v.u & 0x000fffffffffffffULL) | 0x3ff0000000000000ULL;
	m = v.d;				/* m in [1, 2) */
	/* ln(m) = 2*atanh((m-1)/(m+1)); |f| <= 1/3 */
	f = (m - 1.0) / (m + 1.0);
	s = f * f;
	p = 2.0 / 15.0;
	p = 2.0 / 13.0 + s * p;
	p = 2.0 / 11.0 + s * p;
	p = 2.0 / 9.0 + s * p;
	p = 2.0 / 7.0 + s * p;
	p = 2.0 / 5.0 + s * p;
	p = 2.0 / 3.0 + s * p;
	p = 2.0 + s * p;
	p = f * p;				/* = ln(m) */
	return (double)e + p * 1.4426950408889634074;	/* + log2(m) */
}

static double
fp_floor(double x)
{
	double t = (double)(long long)x;

	if (t > x)
		t -= 1.0;
	return t;
}

static double
fp_fmod(double x, double y)
{
	double q = (double)(long long)(x / y);

	return x - q * y;
}

/* sin/cos: reduce mod 2pi into [-pi, pi], then Taylor (~1e-13). */
static void
fp_sincos(double x, double *s, double *c)
{
	static const double two_pi = 6.28318530717958647692;
	double k = fp_round_nearest(x / two_pi);
	double r = x - k * two_pi;		/* |r| <= pi */
	double r2, term;
	int i;

	r2 = r * r;
	term = r; *s = r;
	for (i = 1; i <= 12; i++) {
		term *= -r2 / ((2.0 * i) * (2.0 * i + 1.0));
		*s += term;
	}
	term = 1.0; *c = 1.0;
	for (i = 1; i <= 12; i++) {
		term *= -r2 / ((2.0 * i - 1.0) * (2.0 * i));
		*c += term;
	}
}

/* atan: argument-reduce to |z| <= tan(pi/12) so the series converges fast. */
static double
fp_atan(double x)
{
	static const double pi_2 = 1.57079632679489661923;
	static const double pi_6 = 0.52359877559829887308;
	static const double t12 = 0.26794919243112270647;	/* tan(pi/12) */
	double off = 0.0, y, s, p;
	int neg = 0;

	if (x < 0) {
		neg = 1;
		x = -x;
	}
	if (x > 1.0) {
		off = pi_2;
		y = 1.0 / x;
	} else if (x > t12) {
		off = pi_6;
		y = (x - t12) / (1.0 + x * t12);
	} else
		y = x;
	s = y * y;
	p = y * (1.0 + s * (-1.0 / 3 + s * (1.0 / 5 + s * (-1.0 / 7 +
	    s * (1.0 / 9 + s * (-1.0 / 11 + s * (1.0 / 13 +
	    s * (-1.0 / 15))))))));
	p = off + p;
	return neg ? -p : p;
}

static double
fp_atan2(double y, double x)
{
	static const double pi = 3.14159265358979323846;
	static const double pi_2 = 1.57079632679489661923;

	if (x > 0)
		return fp_atan(y / x);
	if (x < 0) {
		if (y >= 0)
			return fp_atan(y / x) + pi;
		return fp_atan(y / x) - pi;
	}
	if (y > 0)
		return pi_2;
	if (y < 0)
		return -pi_2;
	return 0.0;
}

static int
fpu_exec(struct i486_vm *vm, int op)
{
	struct rm rm;
	int oo = op & 7;		/* 0..7 -> D8..DF */
	int reg, rmf;
	double v;

	if (decode_modrm(vm, &rm))
		return -1;
	reg = rm.reg;
	rmf = rm.rmreg;

	if (rm.isreg) {
		/* register form: dispatch on (opcode, modrm.reg, modrm.rm) */
		switch (oo) {
		case 0:			/* D8: ST(0) op ST(rmf) */
			fp_arith(vm, reg, FPT(vm, rmf), reg == 3);
			return 0;
		case 1:			/* D9 */
			switch (reg) {
			case 0:		/* FLD ST(rmf) */
				v = FPT(vm, rmf);
				vm->fptop = (vm->fptop - 1) & 7;
				FPT(vm, 0) = v;
				break;
			case 1:		/* FXCH ST(rmf) */
				v = FPT(vm, 0);
				FPT(vm, 0) = FPT(vm, rmf);
				FPT(vm, rmf) = v;
				break;
			case 4:		/* D9 E0-E7: FCHS/FABS/FTST/FXAM */
				switch (rmf) {
				case 0:		/* FCHS */
					FPT(vm, 0) = -FPT(vm, 0);
					break;
				case 1:		/* FABS */
					if (FPT(vm, 0) < 0)
						FPT(vm, 0) = -FPT(vm, 0);
					break;
				case 4:		/* FTST: ST(0) vs 1.0 */
					fp_cmp(vm, FPT(vm, 0), 1.0, 0);
					break;
				case 5:		/* FXAM: report valid */
					vm->fpsw &= ~((1u<<8)|(1u<<9)|
					    (1u<<10)|(1u<<14));
					break;
				default: break;	/* reserved: no-op */
				}
				break;
			case 5:		/* constants */
				vm->fptop = (vm->fptop - 1) & 7;
				switch (rmf) {
				case 0: FPT(vm, 0) = 1.0; break;
				case 1: FPT(vm, 0) = 3.32192809488736234787; break;
				case 2: FPT(vm, 0) = 1.4426950408889634074; break;
				case 3: FPT(vm, 0) = 3.14159265358979323846; break;
				case 4: FPT(vm, 0) = 0.30102999566398119521; break;
				case 5: FPT(vm, 0) = 0.69314718055994530942; break;
				case 6: FPT(vm, 0) = 0.0; break;
				default: FPT(vm, 0) = 0.0; break;
				}
				break;
			case 6:		/* D9 F0-F7: F2XM1/FYL2X/FPTAN/FPATAN */
				switch (rmf) {
				case 0:		/* F2XM1: 2^ST(0) - 1 */
					FPT(vm, 0) = fp_exp2(FPT(vm, 0)) - 1.0;
					break;
				case 1:		/* FYL2X: ST(1)*log2(ST(0)), pop */
					FPT(vm, 1) = FPT(vm, 1) *
					    fp_log2(FPT(vm, 0));
					vm->fptop = (vm->fptop + 1) & 7;
					break;
				case 2:		/* FPTAN: tan(ST(0)), push 1.0 */
					{
						double s, c;
						fp_sincos(FPT(vm, 0), &s, &c);
						FPT(vm, 0) = s / c;
						vm->fptop = (vm->fptop - 1) & 7;
						FPT(vm, 0) = 1.0;
					}
					break;
				case 3:		/* FPATAN: atan2(ST(1),ST(0)),pop */
					FPT(vm, 1) = fp_atan2(FPT(vm, 1),
					    FPT(vm, 0));
					vm->fptop = (vm->fptop + 1) & 7;
					break;
				case 5:		/* FPREM1: ST(0) fmod ST(1) */
					FPT(vm, 0) = fp_fmod(FPT(vm, 0),
					    FPT(vm, 1));
					break;
				default: break;	/* FDECSTP/FINCSTP: no-op */
				}
				break;
			case 7:		/* D9 F8-FF: FPREM/FYL2XP1/FSQRT/... */
				switch (rmf) {
				case 0:		/* FPREM: ST(0) fmod ST(1) */
					FPT(vm, 0) = fp_fmod(FPT(vm, 0),
					    FPT(vm, 1));
					break;
				case 1:		/* FYL2XP1: ST(1)*log2(ST(0)+1) */
					FPT(vm, 1) = FPT(vm, 1) *
					    fp_log2(FPT(vm, 0) + 1.0);
					vm->fptop = (vm->fptop + 1) & 7;
					break;
				case 2:		/* FSQRT */
					FPT(vm, 0) = fp_sqrt(FPT(vm, 0));
					break;
				case 3:		/* FSINCOS: sin, push cos */
					{
						double s, c;
						fp_sincos(FPT(vm, 0), &s, &c);
						FPT(vm, 0) = s;
						vm->fptop = (vm->fptop - 1) & 7;
						FPT(vm, 0) = c;
					}
					break;
				case 4:		/* FRNDINT */
					FPT(vm, 0) = fp_round_nearest(FPT(vm, 0));
					break;
				case 5:		/* FSCALE: ST(0)*2^floor(ST(1)) */
					FPT(vm, 0) = fp_ldexp2(FPT(vm, 0),
					    (int)fp_floor(FPT(vm, 1)));
					break;
				case 6:		/* FSIN */
					{
						double s, c;
						fp_sincos(FPT(vm, 0), &s, &c);
						FPT(vm, 0) = s;
					}
					break;
				case 7:		/* FCOS */
					{
						double s, c;
						fp_sincos(FPT(vm, 0), &s, &c);
						FPT(vm, 0) = c;
					}
					break;
				default: break;
				}
				break;
			default: break;
			}
			return 0;
		case 2:			/* DA: FCOMI ST(0),ST(rmf); FUCOMPP */
			if (reg == 0)
				fp_cmpi(vm, FPT(vm, 0), FPT(vm, rmf), 0);
			else if (reg == 5 && rmf == 1)	/* FUCOMPP: pop 2 */
				fp_cmp(vm, FPT(vm, 0), FPT(vm, 1), 2);
			return 0;
		case 3:			/* DB: FCOMI/FUCOMI, FNINIT/FNCLEX */
			if (reg == 6)
				fp_cmpi(vm, FPT(vm, 0), FPT(vm, rmf), 0);
			else if (reg == 7)
				fp_cmpi(vm, FPT(vm, 0), FPT(vm, rmf), 1);
			else if (reg == 4 && rmf == 3)
				fp_init(vm);		/* FNINIT */
			else if (reg == 4 && rmf == 2)
				vm->fpsw &= ~0x3f;	/* FNCLEX */
			return 0;
		case 4:			/* DC: reverse arith ST(rmf),ST(0) */
			v = FPT(vm, rmf);
			switch (reg) {
			case 1: FPT(vm, rmf) = v * FPT(vm, 0); break;
			case 2: fp_cmp(vm, v, FPT(vm, 0), 0); break;	/* FCOM */
			case 3: fp_cmp(vm, v, FPT(vm, 0), 1); break;	/* FCOMP */
			case 4: FPT(vm, rmf) = FPT(vm, 0) - v; break;
			case 5: FPT(vm, rmf) = v - FPT(vm, 0); break;
			case 6: FPT(vm, rmf) = FPT(vm, 0) / v; break;
			case 7: FPT(vm, rmf) = v / FPT(vm, 0); break;
			default: break;
			}
			return 0;
		case 5:			/* DD reg: FST/FSTP/FUCOM/FUCOMP ST(rmf) */
			switch (reg) {
			case 2:		FPT(vm, rmf) = FPT(vm, 0); break;	/* FST */
			case 3:		FPT(vm, rmf) = FPT(vm, 0);
					vm->fptop = (vm->fptop + 1) & 7; break; /* FSTP */
			case 4:		fp_cmp(vm, FPT(vm, 0), FPT(vm, rmf), 0);
					break;				/* FUCOM */
			case 5:		fp_cmp(vm, FPT(vm, 0), FPT(vm, rmf), 1);
					break;				/* FUCOMP */
			default: break;
			}
			return 0;
		case 6:			/* DE: arith with pop ST(rmf),ST(0) */
			v = FPT(vm, rmf);
			switch (reg) {
			case 0: FPT(vm, rmf) = v + FPT(vm, 0);
				vm->fptop = (vm->fptop + 1) & 7; break;
			case 1: FPT(vm, rmf) = v * FPT(vm, 0);
				vm->fptop = (vm->fptop + 1) & 7; break;
			case 2: case 3:		/* FCOMPP */
				fp_cmp(vm, FPT(vm, 0), v, 2); break;
			case 4: FPT(vm, rmf) = FPT(vm, 0) - v;
				vm->fptop = (vm->fptop + 1) & 7; break;
			case 5: FPT(vm, rmf) = v - FPT(vm, 0);
				vm->fptop = (vm->fptop + 1) & 7; break;
			case 6: FPT(vm, rmf) = FPT(vm, 0) / v;
				vm->fptop = (vm->fptop + 1) & 7; break;
			case 7: FPT(vm, rmf) = v / FPT(vm, 0);
				vm->fptop = (vm->fptop + 1) & 7; break;
			default: break;
			}
			return 0;
		case 7:			/* DF: FSTSW AX, FUCOMPP */
			if (reg == 4 && rmf == 0)
				vm->s.regs[R_EAX] =
				    (vm->s.regs[R_EAX] & ~0xffffu) | fp_sw(vm);
			else if (reg == 4 && rmf == 1)
				fp_cmp(vm, FPT(vm, 0), FPT(vm, 1), 2);
			return 0;
		}
		return 0;
	}

	/* memory form: dispatch on (opcode, modrm.reg) */
	switch (oo) {
	case 0:			/* D8: float arith with ST(0) */
		if (fp_load(vm, rm.va, 0, &v))
			return -1;
		fp_arith(vm, reg, v, reg == 3);
		return 0;
	case 1:			/* D9: FLD f32/ext, FLDCW/FNSTCW, env */
		switch (reg) {
		case 0:
			if (fp_load(vm, rm.va, 0, &v))
				return -1;
			vm->fptop = (vm->fptop - 1) & 7;
			FPT(vm, 0) = v;
			break;
		case 2:			/* FST m32 */
			if (fp_store(vm, rm.va, 0, FPT(vm, 0)))
				return -1;
			break;
		case 3:			/* FSTP m32 */
			if (fp_store(vm, rm.va, 0, FPT(vm, 0)))
				return -1;
			vm->fptop = (vm->fptop + 1) & 7;
			break;
		case 5: {		/* FLDCW m16 */
			uint8_t *p = i486_h(&vm->m, rm.va);
			if (p == NULL)
				return -1;
			vm->fpcw = p[0] | (p[1] << 8);
			break;
		}
		case 7:			/* FNSTCW m16 */
			if (fp_store(vm, rm.va, 3,
			    (double)(vm->fpcw ? vm->fpcw : 0x037f)))
				return -1;
			break;
		default: break;		/* FLDENV/FSTENV: no-op */
		}
		return 0;
	case 2:			/* DA: integer arithmetic with ST(0), no push/pop */
	{
		int32_t iv;
		uint8_t *p = i486_h(&vm->m, rm.va);
		if (p == NULL)
			return -1;
		iv = (int32_t)(p[0] | (p[1] << 8) | (p[2] << 16) |
		    ((uint32_t)p[3] << 24));
		switch (reg) {
		case 0: FPT(vm, 0) += (double)iv; break;	/* FIADD m32 */
		case 1: FPT(vm, 0) *= (double)iv; break;	/* FIMUL m32 */
		case 2: fp_cmp(vm, FPT(vm, 0), (double)iv, 0); break;
		case 3: fp_cmp(vm, FPT(vm, 0), (double)iv, 1); break;
		case 4: FPT(vm, 0) -= (double)iv; break;	/* FISUB m32 */
		case 5: FPT(vm, 0) = (double)iv - FPT(vm, 0); break;
		case 6: FPT(vm, 0) /= (double)iv; break;	/* FIDIV m32 */
		case 7: FPT(vm, 0) = (double)iv / FPT(vm, 0); break;
		default: break;
		}
		return 0;
	}
	case 3:			/* DB: /0,/2,/3 m32 int; /5,/7 m80 float */
		switch (reg) {
		case 0:			/* FILD m32 */
			if (fp_load(vm, rm.va, 4, &v))
				return -1;
			vm->fptop = (vm->fptop - 1) & 7;
			FPT(vm, 0) = v;
			break;
		case 1:			/* FSTP m80 */
			if (fp_store(vm, rm.va, 2, FPT(vm, 0)))
				return -1;
			vm->fptop = (vm->fptop + 1) & 7;
			break;
		case 2:			/* FIST m32 */
			if (fp_store(vm, rm.va, 4, FPT(vm, 0)))
				return -1;
			break;
		case 3:			/* FISTP m32 */
			if (fp_store(vm, rm.va, 4, FPT(vm, 0)))
				return -1;
			vm->fptop = (vm->fptop + 1) & 7;
			break;
		case 4:			/* FILD m64 */
			if (fp_load(vm, rm.va, 5, &v))
				return -1;
			vm->fptop = (vm->fptop - 1) & 7;
			FPT(vm, 0) = v;
			break;
		case 5:			/* FLD m80 */
			if (fp_load(vm, rm.va, 2, &v))
				return -1;
			vm->fptop = (vm->fptop - 1) & 7;
			FPT(vm, 0) = v;
			break;
		case 7:			/* FSTP m80 */
			if (fp_store(vm, rm.va, 2, FPT(vm, 0)))
				return -1;
			vm->fptop = (vm->fptop + 1) & 7;
			break;
		default: break;
		}
		return 0;
	case 4:			/* DC: double arith with ST(0) */
		if (fp_load(vm, rm.va, 1, &v))
			return -1;
		fp_arith(vm, reg, v, reg == 3);
		return 0;
	case 5:			/* DD: FLD/FST/FSTP m64, FRSTOR/FNSAVE */
		switch (reg) {
		case 0:
			if (fp_load(vm, rm.va, 1, &v))
				return -1;
			vm->fptop = (vm->fptop - 1) & 7;
			FPT(vm, 0) = v;
			break;
		case 1: case 3:		/* FSTP m64 */
			if (fp_store(vm, rm.va, 1, FPT(vm, 0)))
				return -1;
			vm->fptop = (vm->fptop + 1) & 7;
			break;
		case 2:			/* FST m64 */
			if (fp_store(vm, rm.va, 1, FPT(vm, 0)))
				return -1;
			break;
		case 4:			/* FSTSW m16 */
			if (fp_store(vm, rm.va, 3, (double)fp_sw(vm)))
				return -1;
			break;
		default: break;		/* FRSTOR/FNSAVE: no-op */
		}
		return 0;
	case 6:			/* DE: integer mem arith with pop */
		if (fp_load(vm, rm.va, 4, &v))
			return -1;
		switch (reg) {
		case 0: FPT(vm, 0) = FPT(vm, 0) + v;
			vm->fptop = (vm->fptop + 1) & 7; break;
		case 1: FPT(vm, 0) = FPT(vm, 0) * v;
			vm->fptop = (vm->fptop + 1) & 7; break;
		case 2: fp_cmp(vm, FPT(vm, 0), v, 1); break;
		case 3: fp_cmp(vm, FPT(vm, 0), v, 2); break;
		case 4: FPT(vm, 0) = v - FPT(vm, 0);
			vm->fptop = (vm->fptop + 1) & 7; break;
		case 5: FPT(vm, 0) = FPT(vm, 0) - v;
			vm->fptop = (vm->fptop + 1) & 7; break;
		case 6: FPT(vm, 0) = v / FPT(vm, 0);
			vm->fptop = (vm->fptop + 1) & 7; break;
		case 7: FPT(vm, 0) = FPT(vm, 0) / v;
			vm->fptop = (vm->fptop + 1) & 7; break;
		default: break;
		}
		return 0;
	case 7:			/* DF: FILD/FIST/FISTP m32/m16/m64 */
		/* kind: 3=m16, 4=m32, 5=m64.  /3,/5,/7 are the 64-bit forms
		 * (binutils fistpll/fildll); /5 loads (push), /3,/7 store-pop. */
		switch (reg) {
		case 0:			/* FILD m32 */
			if (fp_load(vm, rm.va, 4, &v))
				return -1;
			vm->fptop = (vm->fptop - 1) & 7;
			FPT(vm, 0) = v;
			break;
		case 1:			/* FISTP m32 */
			if (fp_store(vm, rm.va, 4, FPT(vm, 0)))
				return -1;
			vm->fptop = (vm->fptop + 1) & 7;
			break;
		case 2:			/* FIST m32 */
			if (fp_store(vm, rm.va, 4, FPT(vm, 0)))
				return -1;
			break;
		case 3:			/* FISTP m64 */
			if (fp_store(vm, rm.va, 5, FPT(vm, 0)))
				return -1;
			vm->fptop = (vm->fptop + 1) & 7;
			break;
		case 4:			/* FILD m16 */
			if (fp_load(vm, rm.va, 3, &v))
				return -1;
			vm->fptop = (vm->fptop - 1) & 7;
			FPT(vm, 0) = v;
			break;
		case 5:			/* FILD m64 */
			if (fp_load(vm, rm.va, 5, &v))
				return -1;
			vm->fptop = (vm->fptop - 1) & 7;
			FPT(vm, 0) = v;
			break;
		case 6:			/* FIST m16 */
			if (fp_store(vm, rm.va, 3, FPT(vm, 0)))
				return -1;
			break;
		case 7:			/* FISTP m64 */
			if (fp_store(vm, rm.va, 5, FPT(vm, 0)))
				return -1;
			vm->fptop = (vm->fptop + 1) & 7;
			break;
		default: break;
		}
		return 0;
	}
	return 0;
}

/*
 * SSE/SSE2 subset -- what stock compilers and libm emit: the mov family
 * (movss/movsd/movups/movaps/movdqa/movlps/movldup/unpck), bitwise logic
 * (and/or/andn/xor plus pand/por/pandn/pxor), scalar and packed add/sub/
 * mul/div/min/max/sqrt, si<->fp and ss<->sd conversions, (u)comis flags,
 * shufps/pd, movd/movq.  The mandatory prefix selects the variant: none
 * = packed single, 66 = packed double, F3 = scalar float, F2 = scalar
 * double (the run loop parked F3/F2 in "rep" and 66 in "sz == 2").
 * Host double/float arithmetic matches hardware IEEE semantics closely
 * enough for userland; NaN payload subtleties are not modelled.
 */
static void
x_cpy(uint8_t *d, const uint8_t *s, int n)
{
	int i;

	for (i = 0; i < n; i++)
		d[i] = s[i];
}

static double
x_getd(const uint8_t *p)
{
	double v;

	x_cpy((uint8_t *)&v, p, 8);
	return v;
}

static float
x_getf(const uint8_t *p)
{
	float v;

	x_cpy((uint8_t *)&v, p, 4);
	return v;
}

static void
x_putd(uint8_t *p, double v)
{

	x_cpy(p, (const uint8_t *)&v, 8);
}

static void
x_putf(uint8_t *p, float v)
{

	x_cpy(p, (const uint8_t *)&v, 4);
}

/* SSE operand read: full 16 bytes from an xmm register (reg form), n
 * bytes from guest memory.  Callers of scalar ops just ignore the rest. */
static int
x_rd(struct i486_vm *vm, struct rm *rm, uint8_t *out, int n)
{
	uint8_t *p;

	if (rm->isreg) {
		x_cpy(out, vm->xmm[rm->rmreg], 16);
		return 0;
	}
	p = i486_h(&vm->m, rm->va);
	if (p == NULL || (uint32_t)(rm->va - vm->m.vbase) + n > vm->m.size) {
		vm->fault_va = rm->va;
		return -1;
	}
	x_cpy(out, p, n);
	return 0;
}

/* SSE store form: always to guest memory (reg-form stores are illegal). */
static int
x_st(struct i486_vm *vm, struct rm *rm, const uint8_t *in, int n)
{
	uint8_t *p;

	p = i486_h(&vm->m, rm->va);
	if (p == NULL || (uint32_t)(rm->va - vm->m.vbase) + n > vm->m.size) {
		vm->fault_va = rm->va;
		return -1;
	}
	x_cpy(p, in, n);
	return 0;
}

/* double -> int32 with the hardware's "integer indefinite" on overflow
 * or NaN; trunc=true cuts toward zero (cvtt*), else round to nearest. */
static uint32_t
x_cvt2si(double t, int trunc)
{

	if (!(t > -2147483649.0 && t < 2147483648.0))
		return 0x80000000u;
	if (!trunc)
		t = fp_round_nearest(t);
	else if (t < 0)
		t = -(double)(int64_t)(-t);
	return (uint32_t)(int32_t)(int64_t)t;
}

int
i486_run(struct i486_vm *vm, uint64_t max_steps)
{
	struct i486_state *s = &vm->s;
	uint64_t n = 0, base = vm->steps;

	for (;;) {
		uint32_t op, op2, v, imm = 0, addr, cf32;
		struct rm rm;
		int sz, rep, alu, sub;

		if (vm->stop) {
			vm->steps = base + n;
			return I486_OK;
		}
		/*
		 * A synchronously delivered signal handler returned to
		 * the sentinel: restore the context interrupted at
		 * delivery and report the interrupted syscall (sigsuspend)
		 * as failed with EINTR, as a real signal return does.
		 */
		if (vm->sig_return_eip != 0 && s->eip == vm->sig_return_eip) {
			int restart = vm->sig_restart_now;

			vm->sig_return_eip = 0;
			vm->sig_restart_now = 0;
			/* Handler over: undo the POSIX temporary mask so a
			 * signal the handler itself raised (deferred, never
			 * re-entrant) becomes deliverable again. */
			i486_restore_sigmask(vm);
			/*
			 * The handler returned to the sentinel.  sig_save still
			 * holds the trapped frame with eax = svc# and the arg
			 * regs untouched (a kernel that will restart never
			 * writes a return value).  If the path that delivered
			 * the signal decided the interrupted call restarts,
			 * rewind pc onto the int $0x80 (2 bytes) to re-enter the
			 * same svc with the same args and zero progress, leaving
			 * eax/eflags/esp alone -- the ERESTART sentinel's effect.
			 * Otherwise report EINTR like a real signal return.
			 */
			vm->s = vm->sig_save;
			if (restart)
				s->eip -= 2;
			else {
				s->regs[R_EAX] = 4;	/* EINTR */
				s->eflags |= I486_CF;
			}
			continue;
		}
		if (vm->dbg_steps > 0) {
			vm->dbg_steps--;
			printf("ST %08x esp=%08x eax=%08x ebx=%08x\n",
			    s->eip, s->regs[R_ESP], s->regs[R_EAX],
			    s->regs[R_EBX]);
		}
		if (++n > max_steps && max_steps) {
			vm->steps = base + n;
			return I486_STEP;
		}
		vm->steps = base + n;

		sz = 4;
		rep = 0;
		vm->seg = 0;
		for (;;) {
			if (fetch8(vm, &op))
				return I486_FAULT;
			if (op == 0x66)
				sz = 2;
			else if (op == 0x67)
				;	/* address size: flat, ignore */
			else if (op == 0x64 || op == 0x65)
				vm->seg = vm->tls_base;	/* fs/gs: TLS on i386 */
			else if (op == 0x2e || op == 0x36 ||
			    op == 0x3e || op == 0x26)
				vm->seg = 0;
			else if (op == 0xf0)
				;	/* lock: single guest, no-op */
			else if (op == 0xf3)
				rep = 1;
			else if (op == 0xf2)
				rep = 2;
			else
				break;
		}

		switch (op) {
		case 0x90:				/* nop / xchg eax */
			break;

		case 0x00: case 0x01: case 0x02: case 0x03:
		case 0x08: case 0x09: case 0x0a: case 0x0b:
		case 0x10: case 0x11: case 0x12: case 0x13:
		case 0x18: case 0x19: case 0x1a: case 0x1b:
		case 0x20: case 0x21: case 0x22: case 0x23:
		case 0x28: case 0x29: case 0x2a: case 0x2b:
		case 0x30: case 0x31: case 0x32: case 0x33:
		case 0x38: case 0x39: case 0x3a: case 0x3b: {
			/* ALU r/m, r and r, r/m */
			int dstreg;
			if (decode_modrm(vm, &rm))
				return I486_FAULT;
			alu = (op >> 3) & 7;
			sz = (op & 1) ? sz : 1;
			dstreg = (op & 2) == 0;	/* 00/01: rm = dst */
			if (dstreg) {
				if (rm_read(vm, &rm, sz, &v))
					return I486_FAULT;
				imm = reg_r(vm, rm.reg, sz);
			} else {
				v = reg_r(vm, rm.reg, sz);
				if (rm_read(vm, &rm, sz, &imm))
					return I486_FAULT;
			}
			if (alu_exec(vm, alu, v, imm, sz, &addr))
				break;		/* cmp */
			if (dstreg) {
				if (rm_write(vm, &rm, sz, addr))
					return I486_FAULT;
			} else
				reg_w(vm, rm.reg, sz, addr);
			break;
		}

		case 0x04: case 0x0c: case 0x14: case 0x1c:
		case 0x24: case 0x2c: case 0x34: case 0x3c:
		case 0x05: case 0x0d: case 0x15: case 0x1d:
		case 0x25: case 0x2d: case 0x35: case 0x3d: {
			/* ALU eAX, imm */
			int is8 = (op & 3) == 0;
			sz = is8 ? 1 : sz;
			if (fetch_imm(vm, sz, &imm))
				return I486_FAULT;
			v = reg_r(vm, R_EAX, sz);
			alu = (op >> 3) & 7;
			if (alu_exec(vm, alu, v, imm, sz, &addr))
				break;
			reg_w(vm, R_EAX, sz, addr);
			break;
		}

		case 0x40: case 0x41: case 0x42: case 0x43:
		case 0x44: case 0x45: case 0x46: case 0x47:
		case 0x48: case 0x49: case 0x4a: case 0x4b:
		case 0x4c: case 0x4d: case 0x4e: case 0x4f: {
			/* inc/dec reg32 (CF preserved) */
			int r = op & 7;
			uint32_t old = reg_r(vm, r, sz);

			cf32 = s->eflags & I486_CF;
			v = (op < 0x48) ? old + 1 : old - 1;
			if (op < 0x48)
				set_add_flags(vm, old, 1, v, sz);
			else
				set_sub_flags(vm, old, 1, v, sz);
			s->eflags = (s->eflags & ~I486_CF) | cf32;
			reg_w(vm, r, sz, v);
			break;
		}
		case 0x50: case 0x51: case 0x52: case 0x53:
		case 0x54: case 0x55: case 0x56: case 0x57:
			push32(vm, vm->s.regs[op & 7]);
			break;
		case 0x58: case 0x59: case 0x5a: case 0x5b:
		case 0x5c: case 0x5d: case 0x5e: case 0x5f:
			vm->s.regs[op & 7] = pop32(vm);
			break;

		case 0x68:				/* push imm */
			if (fetch_imm(vm, sz, &imm))
				return I486_FAULT;
			push32(vm, sz == 4 ? imm : sext(imm, sz));
			break;
		case 0x6a:				/* push imm8 */
			if (fetch8(vm, &imm))
				return I486_FAULT;
			push32(vm, (uint32_t)(int32_t)(int8_t)imm);
			break;

		case 0x69: case 0x6b: {			/* imul r, rm, imm */
			int32_t a, b, c;
			if (decode_modrm(vm, &rm))
				return I486_FAULT;
			if (rm_read(vm, &rm, 4, &v))
				return I486_FAULT;
			if (op == 0x6b) {
				if (fetch8(vm, &imm))
					return I486_FAULT;
				imm = (uint32_t)(int32_t)(int8_t)imm;
			} else if (fetch32(vm, &imm))
				return I486_FAULT;
			a = (int32_t)v; b = (int32_t)imm;
			c = (int32_t)((uint32_t)a * (uint32_t)b);
			reg_w(vm, rm.reg, 4, c);
			vm->s.eflags &= ~(I486_CF | I486_OF);
			if ((int64_t)a * b != c)
				vm->s.eflags |= I486_CF | I486_OF;
			break;
		}

		case 0x70: case 0x71: case 0x72: case 0x73:
		case 0x74: case 0x75: case 0x76: case 0x77:
		case 0x78: case 0x79: case 0x7a: case 0x7b:
		case 0x7c: case 0x7d: case 0x7e: case 0x7f:
			if (fetch8(vm, &v))
				return I486_FAULT;
			if (cond_taken(vm, op & 0xf))
				s->eip += (int32_t)(int8_t)v;
			break;

		case 0x80: case 0x81: case 0x82: case 0x83: {
		/* group1: rm, imm */
		if (decode_modrm(vm, &rm))
				return I486_FAULT;
		alu = rm.reg;
		if (op == 0x81) {
				if (fetch_imm(vm, sz, &imm))
					return I486_FAULT;
		} else {
				if (fetch8(vm, &imm))
					return I486_FAULT;
				if (op == 0x83)
					imm = (uint32_t)(int32_t)(int8_t)imm;
				else
					sz = 1;
		}
			if (rm_read(vm, &rm, sz, &v))
				return I486_FAULT;
			if (alu_exec(vm, alu, v, imm, sz, &addr))
				break;
			if (rm_write(vm, &rm, sz, addr))
				return I486_FAULT;
			break;
		}

		case 0x84: case 0x85:			/* test */
			if (decode_modrm(vm, &rm))
				return I486_FAULT;
			sz = (op & 1) ? sz : 1;
			if (rm_read(vm, &rm, sz, &v))
				return I486_FAULT;
			set_logic_flags(vm, v & reg_r(vm, rm.reg, sz), sz);
			vm->s.eflags &= ~(I486_CF | I486_OF);
			break;

		case 0x86: case 0x87: {			/* xchg */
			uint32_t t;
			if (decode_modrm(vm, &rm))
				return I486_FAULT;
			sz = (op & 1) ? sz : 1;
			if (rm_read(vm, &rm, sz, &v))
				return I486_FAULT;
			t = reg_r(vm, rm.reg, sz);
			if (rm_write(vm, &rm, sz, t))
				return I486_FAULT;
			reg_w(vm, rm.reg, sz, v);
			break;
		}

		case 0x88: case 0x89: case 0x8a: case 0x8b:	/* mov */
		case 0x8c: {
			if (decode_modrm(vm, &rm))
				return I486_FAULT;
			if (op == 0x8c) {		/* mov rm, sreg */
				uint32_t sv = rm.reg == 3 ? vm->tls_base : 0;
				if (rm_write(vm, &rm, 2, sv))
					return I486_FAULT;
				break;
			}
			sz = (op & 1) ? sz : 1;
			if (op == 0x88 || op == 0x89) {	/* rm = reg */
				if (rm_write(vm, &rm, sz,
				    reg_r(vm, rm.reg, sz)))
					return I486_FAULT;
			} else {
				if (rm_read(vm, &rm, sz, &v))
					return I486_FAULT;
				reg_w(vm, rm.reg, sz, v);
			}
			break;
		}

		case 0x8d:				/* lea */
			if (decode_modrm(vm, &rm))
				return I486_FAULT;
			reg_w(vm, rm.reg, 4, rm.va);
			break;

		case 0x8f:				/* pop rm */
			if (decode_modrm(vm, &rm))
				return I486_FAULT;
			if (rm_write(vm, &rm, 4, pop32(vm)))
				return I486_FAULT;
			break;

		case 0x91: case 0x92: case 0x93:
		case 0x94: case 0x95: case 0x96:
		case 0x97:				/* xchg eax, r */
			v = s->regs[R_EAX];
			s->regs[R_EAX] = s->regs[op & 7];
			s->regs[op & 7] = v;
			break;

		case 0x98:				/* cbw / cwde */
			if (sz == 2)
				reg_w(vm, R_EAX, 2, (uint32_t)(int32_t)
				    (int8_t)reg_r(vm, R_EAX, 1));
			else
				s->regs[R_EAX] = (uint32_t)(int32_t)(int16_t)
				    reg_r(vm, R_EAX, 2);
			break;
		case 0x99:				/* cwd / cdq */
			if (sz == 2)
				reg_w(vm, R_EDX, 2, (reg_r(vm, R_EAX, 1) &
				    0x80) ? 0xff : 0);
			else
				s->regs[R_EDX] = (s->regs[R_EAX] & 0x80000000u)
				    ? 0xffffffffu : 0;
			break;

		case 0x9b:				/* fwait: nop */
			break;
		case 0x9c:				/* pushf */
			push32(vm, (s->eflags & 0xffffffffu) | 2);
			break;
		case 0x9d:				/* popf */
			s->eflags = pop32(vm) & 0x00fcffffu;
			break;
		case 0x9e: {				/* sahf: AH -> flags */
			uint32_t ah = (s->regs[R_EAX] >> 8) & 0xff;
			uint32_t f = s->eflags & ~(I486_CF | I486_PF |
			    I486_AF | I486_ZF | I486_SF);
			if (ah & 0x01)
				f |= I486_CF;
			if (ah & 0x04)
				f |= I486_PF;
			if (ah & 0x10)
				f |= I486_AF;
			if (ah & 0x40)
				f |= I486_ZF;
			if (ah & 0x80)
				f |= I486_SF;
			s->eflags = f;
			break;
		}
		case 0x9f: {				/* lahf: flags -> AH */
			uint32_t ah = 0x02;		/* bit 1 always set */
			if (s->eflags & I486_CF)
				ah |= 0x01;
			if (s->eflags & I486_PF)
				ah |= 0x04;
			if (s->eflags & I486_AF)
				ah |= 0x10;
			if (s->eflags & I486_ZF)
				ah |= 0x40;
			if (s->eflags & I486_SF)
				ah |= 0x80;
			s->regs[R_EAX] = (s->regs[R_EAX] & ~0xff00u) |
			    (ah << 8);
			break;
		}

		case 0xa0: case 0xa1: case 0xa2: case 0xa3: {
			/* mov moffs <-> acc */
			int szm = (op & 1) ? sz : 1;
			if (fetch32(vm, &addr))
				return I486_FAULT;
			addr += vm->seg;
			if (op & 2) {			/* acc -> moffs */
				if (wr_mem(vm, addr, szm,
				    reg_r(vm, R_EAX, szm)))
					return I486_FAULT;
			} else {
				if (rd_mem(vm, addr, szm, &v))
					return I486_FAULT;
				reg_w(vm, R_EAX, szm, v);
			}
			break;
		}

		case 0xa4: case 0xa5: case 0xa6: case 0xa7:
		case 0xaa: case 0xab: case 0xac: case 0xad:
		case 0xae: case 0xaf: {
			int step = (s->eflags & I486_DF) ? -1 : 1;
			sz = (op & 1) ? sz : 1;
			step *= sz;
			if (rep) {
				/* ZF condition only for cmps/scas */
				int zc = op == 0xa6 || op == 0xa7 ||
				    op == 0xae || op == 0xaf;
				while (s->regs[R_ECX] != 0) {
					s->regs[R_ECX]--;
					if (string_step(vm, op, sz, step))
						return I486_FAULT;
					/* F3=repne: stop when equal (ZF=1);
					 * F2=repe: stop when unequal (ZF=0) */
					if (zc && rep == 1 &&
					    (s->eflags & I486_ZF))
						break;
					if (zc && rep == 2 &&
					    !(s->eflags & I486_ZF))
						break;
				}
			} else if (string_step(vm, op, sz, step))
				return I486_FAULT;
			break;
		}

		case 0xa8: case 0xa9:			/* test acc, imm */
			sz = (op & 1) ? sz : 1;
			if (fetch_imm(vm, sz, &imm))
				return I486_FAULT;
			set_logic_flags(vm, reg_r(vm, R_EAX, sz) & imm, sz);
			vm->s.eflags &= ~(I486_CF | I486_OF);
			break;

		case 0xb0: case 0xb1: case 0xb2: case 0xb3:
		case 0xb4: case 0xb5: case 0xb6: case 0xb7:
		case 0xb8: case 0xb9: case 0xba: case 0xbb:
		case 0xbc: case 0xbd: case 0xbe: case 0xbf:
			sz = (op & 8) ? sz : 1;
			if (fetch_imm(vm, sz, &imm))
				return I486_FAULT;
			reg_w(vm, op & 7, sz, imm);
			break;

		case 0xc0: case 0xc1:			/* shift, imm8 */
			if (decode_modrm(vm, &rm))
				return I486_FAULT;
			sz = (op & 1) ? sz : 1;
			if (fetch8(vm, &imm))
				return I486_FAULT;
			if (rm.reg < 4) {
				if (rotate_exec(vm, &rm, sz, imm, rm.reg))
					return I486_FAULT;
			} else if (shift_exec(vm, &rm, sz, imm, rm.reg & 1,
			    (rm.reg & 3) == 3))
				return I486_FAULT;
			break;

		case 0xc2:				/* ret imm16 */
			/* Fetch the imm16 operand from the instruction
			 * stream BEFORE overwriting eip with the return
			 * address: fetch16 reads at eip, so doing it after
			 * the pop would read the caller's code as the
			 * cleanup amount and corrupt esp. */
			if (fetch16(vm, &v))
				return I486_FAULT;
			s->eip = pop32(vm);
			s->regs[R_ESP] += v;
			break;
		case 0xc3:				/* ret */
			s->eip = pop32(vm);
			break;

		case 0xc6: case 0xc7:			/* mov rm, imm */
			if (decode_modrm(vm, &rm))
				return I486_FAULT;
			sz = (op & 1) ? sz : 1;
			if (fetch_imm(vm, sz, &imm))
				return I486_FAULT;
			if (rm_write(vm, &rm, sz, imm))
				return I486_FAULT;
			break;

		case 0xc9:				/* leave */
			s->regs[R_ESP] = s->regs[R_EBP];
			s->regs[R_EBP] = pop32(vm);
			break;

		case 0xcc:				/* int3 */
			return I486_FAULT;
		case 0xcd:				/* int imm8 */
			if (fetch8(vm, &v))
				return I486_FAULT;
			if (v != 0x80)
				return I486_FAULT;
			vm->syscall(vm);
			break;

		case 0xd0: case 0xd1: case 0xd2: case 0xd3:	/* shift */
			if (decode_modrm(vm, &rm))
				return I486_FAULT;
			sz = (op & 1) ? sz : 1;
			imm = (op & 2) ? (s->regs[R_ECX] & 0xff) : 1;
			if (rm.reg < 4) {
				if (rotate_exec(vm, &rm, sz, imm, rm.reg))
					return I486_FAULT;
			} else if (shift_exec(vm, &rm, sz, imm, rm.reg & 1,
			    (rm.reg & 3) == 3))
				return I486_FAULT;
			break;

		case 0xd4: case 0xd5:			/* aam/aad: rare */
			if (fetch8(vm, &v))
				return I486_FAULT;
			return I486_FAULT;
		case 0xd7:				/* xlat */
			v = reg_r(vm, R_EAX, 1);
			if (rd_mem(vm, s->regs[R_EBX] + v + vm->seg, 1, &v))
				return I486_FAULT;
			reg_w(vm, R_EAX, 1, v);
			break;

		case 0xd8: case 0xd9: case 0xda: case 0xdb:
		case 0xdc: case 0xdd: case 0xde: case 0xdf:
			if (fpu_exec(vm, op))
				return I486_FAULT;
			break;

		case 0xe0: case 0xe1: case 0xe2: case 0xe3: {
			/* loopne/loope/loop/jecxz */
			int32_t rel;
			if (fetch8(vm, &v))
				return I486_FAULT;
			rel = (int32_t)(int8_t)v;
			if (op == 0xe3) {
				if (s->regs[R_ECX] == 0)
					s->eip += rel;
				break;
			}
			s->regs[R_ECX]--;
			if ((op == 0xe0 && !(s->eflags & I486_ZF) &&
			    s->regs[R_ECX]) ||
			    (op == 0xe1 && (s->eflags & I486_ZF) &&
			    s->regs[R_ECX]) ||
			    (op == 0xe2 && s->regs[R_ECX]))
				s->eip += rel;
			break;
		}

		case 0xe8:				/* call rel32 */
			if (fetch32(vm, &v))
				return I486_FAULT;
			push32(vm, s->eip);
			s->eip += (int32_t)v;
			break;
		case 0xe9:				/* jmp rel32 */
			if (fetch32(vm, &v))
				return I486_FAULT;
			s->eip += (int32_t)v;
			break;
		case 0xeb:				/* jmp rel8 */
			if (fetch8(vm, &v))
				return I486_FAULT;
			s->eip += (int32_t)(int8_t)v;
			break;

		case 0xec: case 0xed: case 0xee: case 0xef:
			/* in/out: no ports, return all-ones */
			if (fetch16(vm, &v))
				return I486_FAULT;
			if (op == 0xec || op == 0xed)
				reg_w(vm, R_EAX, op == 0xec ? 1 : sz,
				    0xffffffffu);
			break;

		case 0xf4:				/* hlt */
			vm->stop = 1;
			return I486_OK;

		case 0xf5:				/* cmc */
			s->eflags ^= I486_CF;
			break;
		case 0xf8: s->eflags &= ~I486_CF; break;	/* clc */
		case 0xf9: s->eflags |= I486_CF; break;		/* stc */
		case 0xfa: case 0xfb: break;		/* cli/sti: nop */
		case 0xfc: s->eflags &= ~I486_DF; break;	/* cld */
		case 0xfd: s->eflags |= I486_DF; break;		/* std */

		case 0xf6: case 0xf7:			/* group3 */
			if (decode_modrm(vm, &rm))
				return I486_FAULT;
			sz = (op & 1) ? sz : 1;
			sub = rm.reg;
			if (sub <= 1) {			/* test needs imm */
				if (fetch_imm(vm, sz, &imm))
					return I486_FAULT;
			}
			if (grp_unary(vm, &rm, sz, sub, imm))
				return I486_FAULT;
			break;

		case 0xfe:				/* inc/dec r/m8 */
			if (decode_modrm(vm, &rm))
				return I486_FAULT;
			if (rm_read(vm, &rm, 1, &v))
				return I486_FAULT;
			cf32 = s->eflags & I486_CF;
			v = (rm.reg == 0) ? v + 1 : v - 1;
			if (rm.reg == 0)
				set_add_flags(vm, v - 1, 1, v, 1);
			else
				set_sub_flags(vm, v + 1, 1, v, 1);
			s->eflags = (s->eflags & ~I486_CF) | cf32;
			if (rm_write(vm, &rm, 1, v))
				return I486_FAULT;
			break;

		case 0xff: {				/* group5 */
			if (decode_modrm(vm, &rm))
				return I486_FAULT;
			switch (rm.reg) {
			case 0: case 1:			/* inc/dec */
				if (rm_read(vm, &rm, sz, &v))
					return I486_FAULT;
				cf32 = s->eflags & I486_CF;
				v = (rm.reg == 0) ? v + 1 : v - 1;
				if (rm.reg == 0)
					set_add_flags(vm, v - 1, 1, v, sz);
				else
					set_sub_flags(vm, v + 1, 1, v, sz);
				s->eflags = (s->eflags & ~I486_CF) | cf32;
				if (rm_write(vm, &rm, sz, v))
					return I486_FAULT;
				break;
			case 2: case 3: case 4: case 6: {	/* call/jmp/push */
				if (rm_read(vm, &rm, 4, &v))
					return I486_FAULT;
				if (rm.reg == 4)
					s->eip = v;
				else if (rm.reg == 6)
					push32(vm, v);
				else {
					push32(vm, s->eip);
					s->eip = v;
				}
				break;
			}
			default:
				return I486_FAULT;
			}
			break;
		}

		case 0x0f:
			if (fetch8(vm, &op2))
				return I486_FAULT;
			switch (op2) {
			case 0x05: case 0x0b:		/* syscall/ud2 */
				return I486_FAULT;
			case 0x0d:			/* prefetch: nop */
				if (decode_modrm(vm, &rm))
					return I486_FAULT;
				break;
			case 0x18: case 0x1f:		/* hint nops */
				if (decode_modrm(vm, &rm))
					return I486_FAULT;
				break;
			case 0x31:			/* rdtsc */
				s->regs[R_EAX] = (uint32_t)vm->steps;
				s->regs[R_EDX] = (uint32_t)(vm->steps >> 32);
				break;
			case 0x30: case 0x32:		/* rdmsr/wrmsr */
				return I486_FAULT;
			case 0x40: case 0x41: case 0x42: case 0x43:
			case 0x44: case 0x45: case 0x46: case 0x47:
			case 0x48: case 0x49: case 0x4a: case 0x4b:
			case 0x4c: case 0x4d: case 0x4e: case 0x4f:
				if (decode_modrm(vm, &rm))
					return I486_FAULT;
				if (cond_taken(vm, op2 & 0xf)) {
					if (rm_read(vm, &rm, 4, &v))
						return I486_FAULT;
					reg_w(vm, rm.reg, 4, v);
				}
				break;
			case 0x80: case 0x81: case 0x82: case 0x83:
			case 0x84: case 0x85: case 0x86: case 0x87:
			case 0x88: case 0x89: case 0x8a: case 0x8b:
			case 0x8c: case 0x8d: case 0x8e: case 0x8f:
				if (fetch32(vm, &v))
					return I486_FAULT;
				if (cond_taken(vm, op2 & 0xf))
					s->eip += (int32_t)v;
				break;
			case 0x90: case 0x91: case 0x92: case 0x93:
			case 0x94: case 0x95: case 0x96: case 0x97:
			case 0x98: case 0x99: case 0x9a: case 0x9b:
			case 0x9c: case 0x9d: case 0x9e: case 0x9f:
				if (decode_modrm(vm, &rm))
					return I486_FAULT;
				if (rm_write(vm, &rm, 1,
				    cond_taken(vm, op2 & 0xf) ? 1 : 0))
					return I486_FAULT;
				break;
			case 0xa0: case 0xa1: case 0xa8: case 0xa9:
				return I486_FAULT;	/* push/pop sreg */
			case 0xa2:			/* cpuid */
				s->regs[R_EAX] = 0;
				s->regs[R_EBX] = 0;
				s->regs[R_ECX] = 0;
				s->regs[R_EDX] = 0;
				break;
			case 0xa3: case 0xab: case 0xb3: case 0xbb: {
							/* bt/bts/btr/btc r/m, r */
				uint32_t bit;
				if (decode_modrm(vm, &rm))
					return I486_FAULT;
				if (rm_read(vm, &rm, 4, &v))
					return I486_FAULT;
				bit = reg_r(vm, rm.reg, 4) & 31;
				s->eflags = (s->eflags & ~I486_CF) |
				    ((v >> bit) & 1 ? I486_CF : 0);
				if (op2 != 0xa3) {
					uint32_t b = 1u << bit;
					if (op2 == 0xab)
						v |= b;
					else if (op2 == 0xb3)
						v &= ~b;
					else
						v ^= b;
					if (rm_write(vm, &rm, 4, v))
						return I486_FAULT;
				}
				break;
			}
			case 0xaf: {			/* imul r, rm */
				int32_t a, b, c;
				if (decode_modrm(vm, &rm))
					return I486_FAULT;
				if (rm_read(vm, &rm, 4, &v))
					return I486_FAULT;
				a = (int32_t)s->regs[rm.reg];
				b = (int32_t)v;
				c = (int32_t)((uint32_t)a * (uint32_t)b);
				s->regs[rm.reg] = c;
				vm->s.eflags &= ~(I486_CF | I486_OF);
				if ((int64_t)a * b != c)
					vm->s.eflags |= I486_CF | I486_OF;
				break;
			}
			case 0xb0: case 0xb1: {		/* cmpxchg */
				uint32_t acc;
				if (op2 == 0xb0)
					sz = 1;
				acc = reg_r(vm, R_EAX, sz);
				if (decode_modrm(vm, &rm))
					return I486_FAULT;
				if (rm_read(vm, &rm, sz, &v))
					return I486_FAULT;
				if (acc == v) {
					if (rm_write(vm, &rm, sz,
					    reg_r(vm, rm.reg, sz)))
						return I486_FAULT;
					s->eflags |= I486_ZF;
				} else {
					reg_w(vm, R_EAX, sz, v);
					s->eflags &= ~I486_ZF;
				}
				break;
			}
			case 0xb6: case 0xb7:		/* movzx */
				if (decode_modrm(vm, &rm))
					return I486_FAULT;
				if (rm_read(vm, &rm, op2 == 0xb6 ? 1 : 2, &v))
					return I486_FAULT;
				reg_w(vm, rm.reg, 4, v);
				break;
			case 0xbc: case 0xbd: {		/* bsf/bsr */
				if (decode_modrm(vm, &rm))
					return I486_FAULT;
				if (rm_read(vm, &rm, 4, &v))
					return I486_FAULT;
				if (v == 0) {
					s->eflags |= I486_ZF;
					break;
				}
				s->eflags &= ~I486_ZF;
				for (imm = 0; ; imm++) {
					if (op2 == 0xbc ? (v & (1u << imm)) :
					    (v & (1u << (31 - imm)))) {
						reg_w(vm, rm.reg, 4,
						    op2 == 0xbc ? imm :
						    31 - imm);
						break;
					}
				}
				break;
			}
			case 0xbe: case 0xbf:		/* movsx */
				if (decode_modrm(vm, &rm))
					return I486_FAULT;
				{
					int osz = op2 == 0xbe ? 1 : 2;
					if (rm_read(vm, &rm, osz, &v))
						return I486_FAULT;
					reg_w(vm, rm.reg, 4, sext(v, osz));
				}
				break;
			case 0xba: {			/* bt group /4-/7 */
				uint32_t bit;
				if (decode_modrm(vm, &rm))
					return I486_FAULT;
				if (rm.reg < 4)
					return I486_FAULT;
				if (fetch8(vm, &bit))
					return I486_FAULT;
				if (rm_read(vm, &rm, 4, &v))
					return I486_FAULT;
				s->eflags = (s->eflags & ~I486_CF) |
				    ((v >> (bit & 31)) & 1 ? I486_CF : 0);
				if (rm.reg != 4) {
					uint32_t b = 1u << (bit & 31);
					if (rm.reg == 5)
						v |= b;
					else if (rm.reg == 6)
						v &= ~b;
					else
						v ^= b;
					if (rm_write(vm, &rm, 4, v))
						return I486_FAULT;
				}
				break;
			}
			case 0xa4: case 0xa5: case 0xac: case 0xad: {
							/* shld/shrd */
				uint32_t d, src, cnt, res, w = sz * 8;
				if (decode_modrm(vm, &rm))
					return I486_FAULT;
				if (op2 == 0xa4 || op2 == 0xac) {
					if (fetch_imm(vm, 1, &cnt))
						return I486_FAULT;
				} else
					cnt = reg_r(vm, R_ECX, 1);
				if (rm_read(vm, &rm, sz, &d))
					return I486_FAULT;
				src = reg_r(vm, rm.reg, sz);
				cnt &= w - 1;
				if (cnt == 0)
					break;
				if (op2 == 0xa4 || op2 == 0xa5)
					res = (d << cnt) |
					    (src >> (w - cnt));
				else
					res = (d >> cnt) |
					    (src << (w - cnt));
				res &= sz_mask(sz);
				if (rm_write(vm, &rm, sz, res))
					return I486_FAULT;
				set_logic_flags(vm, res, sz);
				if (op2 == 0xa4 || op2 == 0xa5) {
					if ((d >> (w - cnt)) & 1)
						vm->s.eflags |= I486_CF;
					if (cnt == 1 &&
					    ((res ^ d) & sz_sign(sz)))
						vm->s.eflags |= I486_OF;
				} else {
					if ((d >> (cnt - 1)) & 1)
						vm->s.eflags |= I486_CF;
				}
				break;
			}
			case 0xb9:			/* ud1 */
				return I486_FAULT;
			case 0xc0: case 0xc1: {		/* xadd */
				uint32_t r;
				if (op2 == 0xc0)
					sz = 1;		/* xadd r/m8, r8 */
				if (decode_modrm(vm, &rm))
					return I486_FAULT;
				if (rm_read(vm, &rm, sz, &v))
					return I486_FAULT;
				r = reg_r(vm, rm.reg, sz);
				if (rm_write(vm, &rm, sz, (v + r) &
				    sz_mask(sz)))
					return I486_FAULT;
				set_add_flags(vm, v, r, v + r, sz);
				reg_w(vm, rm.reg, sz, v);
				break;
			}
			case 0xc7:			/* 0f c7: /1 = cmpxchg8b */
				if (decode_modrm(vm, &rm))
					return I486_FAULT;
				if (rm.reg != 1 || rm.isreg)
					return I486_FAULT;
				{
					uint64_t cur, acc, nw;
					uint8_t *p;
					p = i486_h(&vm->m, rm.va);
					if (p == NULL || (uint32_t)(rm.va -
					    vm->m.vbase) + 8 > vm->m.size)
						return I486_FAULT;
					cur = 0;
					for (imm = 0; imm < 8; imm++)
						cur |= (uint64_t)p[imm] <<
						    (8 * imm);
					acc = ((uint64_t)s->regs[R_EDX] <<
					    32) | s->regs[R_EAX];
					if (cur == acc) {
						nw = ((uint64_t)
						    s->regs[R_ECX] << 32) |
						    s->regs[R_EBX];
						for (imm = 0; imm < 8; imm++)
							p[imm] = nw >>
							    (8 * imm);
						s->eflags |= I486_ZF;
					} else {
						s->regs[R_EAX] = (uint32_t)cur;
						s->regs[R_EDX] = (uint32_t)
						    (cur >> 32);
						s->eflags &= ~I486_ZF;
					}
				}
				break;
			case 0xc8: case 0xc9: case 0xca: case 0xcb:
			case 0xcc: case 0xcd: case 0xce: case 0xcf: {
				/* bswap */
				int r = op2 & 7;
				v = s->regs[r];
				s->regs[r] = ((v & 0xff) << 24) |
				    ((v & 0xff00) << 8) |
				    ((v >> 8) & 0xff00) | ((v >> 24) & 0xff);
				break;
			}
			case 0xae: {			/* fence/xsave: nop */
				if (decode_modrm(vm, &rm))
					return I486_FAULT;
				break;
			}
			/* ---- SSE / SSE2 (see x_rd/x_st notes; rep/sz hold
			 * the mandatory prefix: F3/F2/66 -> prec 2/3/1) ---- */
			case 0x10: case 0x11: case 0x12: case 0x13:
			case 0x14: case 0x15:
			case 0x28: case 0x29: case 0x2a: case 0x2c:
			case 0x2d: case 0x2e: case 0x2f:
			case 0x51: case 0x54: case 0x55: case 0x56:
			case 0x57: case 0x58: case 0x59: case 0x5a:
			case 0x5b: case 0x5c: case 0x5d: case 0x5e:
			case 0x5f: case 0x6e: case 0x6f: case 0x70: case 0x7e:
			case 0x7f: case 0xc6: case 0xd6: case 0xdb:
			case 0xdf: case 0xeb: case 0xef:
				if (decode_modrm(vm, &rm))
					return I486_FAULT;
				{
					uint8_t a[16], *dst = vm->xmm[rm.reg];
					int prec, nb, i;
					prec = rep == 1 ? 2 : rep == 2 ? 3 :
					    (sz == 2 ? 1 : 0);	/* ps pd ss sd */
					nb = prec == 2 ? 4 : prec == 3 ? 8 : 16;
					i = 0;

					switch (op2) {
					case 0x10: case 0x28:	/* load */
						if (x_rd(vm, &rm, a, nb))
							return I486_FAULT;
						x_cpy(dst, a, nb);
						break;
					case 0x12:		/* movlps/lpd/ldup */
						if (prec == 2) {
							if (x_rd(vm, &rm, a, 4))
								return I486_FAULT;
							x_putf(dst, x_getf(a));
							x_putf(dst + 4, x_getf(a));
						} else {
							if (x_rd(vm, &rm, a, 8))
								return I486_FAULT;
							x_cpy(dst, a, 8);
						}
						break;
					case 0x11: case 0x29:	/* store */
						if (x_st(vm, &rm, dst, nb))
							return I486_FAULT;
						break;
					case 0x13:		/* store low 8 */
						if (x_st(vm, &rm, dst, 8))
							return I486_FAULT;
						break;
					case 0x14: case 0x15: {	/* unpck l/h */
						uint8_t t[16];
						const int lo[4] = { 0, 0, 2, 2 };
						const int hi[4] = { 1, 1, 3, 3 };
						const int *sel;
						if (x_rd(vm, &rm, a, 16))
							return I486_FAULT;
						x_cpy(t, dst, 16);
						if (prec == 1) {	/* pd: 8B lanes */
							if (op2 == 0x14) {
								x_cpy(dst, t, 8);
								x_cpy(dst + 8, a, 8);
							} else {
								x_cpy(dst, a + 8, 8);
								x_cpy(dst + 8, t + 8, 8);
							}
							break;
						}
						sel = op2 == 0x14 ? lo : hi;
						for (i = 0; i < 4; i++)
							x_cpy(dst + i * 4,
							    ((i & 1) ? a : t) +
							    sel[i] * 4, 4);
						break;
					}
					case 0x54: case 0x55: case 0x56:
					case 0x57: case 0xdb: case 0xdf:
					case 0xeb: case 0xef:	/* 16B bitwise */
						if (x_rd(vm, &rm, a, 16))
							return I486_FAULT;
						for (i = 0; i < 16; i++) {
							switch (op2) {
							case 0x54: case 0xdb:
								dst[i] &= a[i];
								break;
							case 0x55: case 0xdf:
								dst[i] = (uint8_t)~dst[i] & a[i];
								break;
							case 0x56: case 0xeb:
								dst[i] |= a[i];
								break;
							default:
								dst[i] ^= a[i];
								break;
							}
						}
						break;
					case 0x51: case 0x58: case 0x59:
					case 0x5c: case 0x5d: case 0x5e:
					case 0x5f: {		/* lane arithmetic */
						int nl = prec >= 2 ? 1 :
						    prec == 1 ? 2 : 4;
						if (x_rd(vm, &rm, a, nb))
							return I486_FAULT;
						for (i = 0; i < nl; i++) {
							if (prec == 1 || prec == 3) {
								double x = x_getd(dst + i * 8);
								double y = x_getd(a + i * 8);
								double r = 0;
								switch (op2) {
								case 0x58: r = x + y; break;
								case 0x59: r = x * y; break;
								case 0x5c: r = x - y; break;
								case 0x5e: r = x / y; break;
								case 0x51: r = fp_sqrt(x); break;
								default:
									r = op2 == 0x5d ?
									    (x < y ? x : y) :
									    (x > y ? x : y);
									break;
								}
								x_putd(dst + i * 8, r);
							} else {
								float x = x_getf(dst + i * 4);
								float y = x_getf(a + i * 4);
								float r = 0;
								switch (op2) {
								case 0x58: r = x + y; break;
								case 0x59: r = x * y; break;
								case 0x5c: r = x - y; break;
								case 0x5e: r = x / y; break;
								case 0x51: r = (float)fp_sqrt((double)x); break;
								default:
									r = op2 == 0x5d ?
									    (x < y ? x : y) :
									    (x > y ? x : y);
									break;
								}
								x_putf(dst + i * 4, r);
							}
						}
						break;
					}
					case 0x5a:	/* ss<->sd, ps<->pd */
						if (x_rd(vm, &rm, a, nb))
							return I486_FAULT;
						if (prec == 2)
							x_putd(dst, (double)x_getf(a));
						else if (prec == 3)
							x_putf(dst, (float)x_getd(a));
						else if (prec == 0) {	/* cvtps2pd */
							x_putd(dst, (double)x_getf(a));
							x_putd(dst + 8, (double)x_getf(a + 4));
						} else {		/* cvtpd2ps */
							x_putf(dst, (float)x_getd(a));
							x_putf(dst + 4, (float)x_getd(a + 8));
						}
						break;
					case 0x5b: {	/* cvtdq2ps / cvt(ps2dq|ttps2dq) */
						if (x_rd(vm, &rm, a, 16))
							return I486_FAULT;
						if (rep == 0 && sz != 2) {
							for (i = 0; i < 4; i++) {
								int32_t q;
								x_cpy((uint8_t *)&q, a + i * 4, 4);
								x_putf(dst + i * 4, (float)q);
							}
						} else {
							for (i = 0; i < 4; i++) {
								uint32_t q = x_cvt2si(
								    (double)x_getf(a + i * 4),
								    rep == 1);
								x_cpy(dst + i * 4,
								    (const uint8_t *)&q, 4);
							}
						}
						break;
					}
					case 0x2a:	/* cvtsi2ss/sd: int src */
						if (rm_read(vm, &rm, 4, &v))
							return I486_FAULT;
						if (prec == 3 || prec == 1)
							x_putd(dst, (double)(int32_t)v);
						else
							x_putf(dst, (float)(int32_t)v);
						break;
					case 0x2c: case 0x2d: {	/* cvt[sd|ss]2si */
						double t;
						if (x_rd(vm, &rm, a, nb))
							return I486_FAULT;
						t = (prec == 3 || prec == 1) ?
						    x_getd(a) : (double)x_getf(a);
						reg_w(vm, rm.reg, 4,
						    x_cvt2si(t, op2 == 0x2c));
						break;
					}
					case 0x2e: case 0x2f: {	/* (u)comis */
						int un, lt, eq;
						uint32_t f;
						if (x_rd(vm, &rm, a, nb))
							return I486_FAULT;
						if (prec == 3 || prec == 1) {
							double x = x_getd(dst);
							double y = x_getd(a);
							un = !(x == x) || !(y == y);
							lt = x < y;
							eq = x == y;
						} else {
							float x = x_getf(dst);
							float y = x_getf(a);
							un = !(x == x) || !(y == y);
							lt = x < y;
							eq = x == y;
						}
						f = s->eflags & ~(I486_CF | I486_ZF | I486_PF);
						if (un)
							f |= I486_CF | I486_ZF | I486_PF;
						else if (lt)
							f |= I486_CF;
						else if (eq)
							f |= I486_ZF;
						s->eflags = f;
						break;
					}
					case 0x70: {	/* pshuflw(66)/pshufhw(F3)/
							 * pshufd(none): xmm, xmm/m128, ib */
						uint32_t ib;
						if (fetch8(vm, &ib) ||
						    x_rd(vm, &rm, a, 16))
							return I486_FAULT;
						if (sz == 2) {	/* pshuflw: low 4 words from src */
							for (i = 0; i < 4; i++)
								x_cpy(dst + i * 2,
								    a + ((ib >> (2 * i)) & 3) * 2, 2);
						} else if (rep == 1) {/* pshufhw: high 4 words */
							for (i = 0; i < 4; i++)
								x_cpy(dst + 8 + i * 2,
								    a + 8 + ((ib >> (2 * i)) & 3) * 2, 2);
						} else {		/* pshufd: 4 dwords from src */
							for (i = 0; i < 4; i++)
								x_cpy(dst + i * 4,
								    a + ((ib >> (2 * i)) & 3) * 4, 4);
						}
						break;
					}
					case 0x6e:	/* movd/movq -> xmm */
						if (rep == 1) {
							if (x_rd(vm, &rm, a, 8))
								return I486_FAULT;
							x_cpy(dst, a, 8);
							for (i = 8; i < 16; i++)
								dst[i] = 0;
						} else {
							if (rm_read(vm, &rm, 4, &v))
								return I486_FAULT;
							x_cpy(dst, (const uint8_t *)&v, 4);
							for (i = 4; i < 16; i++)
								dst[i] = 0;
						}
						break;
					case 0x7e:	/* movd xmm -> r/m32, F3 movq m64 */
						if (rep == 1) {
							if (x_st(vm, &rm, dst, 8))
								return I486_FAULT;
						} else {
							uint32_t low = (uint32_t)dst[0] |
							    ((uint32_t)dst[1] << 8) |
							    ((uint32_t)dst[2] << 16) |
							    ((uint32_t)dst[3] << 24);
							if (rm_write(vm, &rm, 4, low))
								return I486_FAULT;
						}
						break;
					case 0x6f:	/* movdqa/movq load */
					{
						int m = sz == 2 ? 16 : 8;
						if (x_rd(vm, &rm, a, m))
							return I486_FAULT;
						x_cpy(dst, a, m);
						for (i = m; i < 16; i++)
							dst[i] = 0;
						break;
					}
					case 0x7f:	/* movdqa/movq store */
						if (x_st(vm, &rm, dst, sz == 2 ? 16 : 8))
							return I486_FAULT;
						break;
					case 0xd6:	/* movq xmm -> xmm/m64 */
						if (rm.isreg) {
							x_cpy(vm->xmm[rm.rmreg], dst, 8);
							for (i = 8; i < 16; i++)
								vm->xmm[rm.rmreg][i] = 0;
						} else if (x_st(vm, &rm, dst, 8))
							return I486_FAULT;
						break;
					case 0xc6: {	/* shufps / shufpd */
						uint8_t t[16];
						uint32_t ib;
						if (fetch8(vm, &ib) ||
						    x_rd(vm, &rm, a, 16))
							return I486_FAULT;
						x_cpy(t, dst, 16);
						if (sz == 2) {	/* pd: 1 bit/lane */
							x_cpy(dst, (ib & 1) ? t : a, 8);
							x_cpy(dst + 8, (ib & 2) ? t + 8 : a + 8, 8);
						} else {		/* ps: 2 bits/lane */
							for (i = 0; i < 4; i++) {
								int sel = (ib >> (2 * i)) & 3;
								x_cpy(dst + i * 4,
								    (sel < 2 ? a : t) +
								    (sel & 1) * 4, 4);
							}
						}
						break;
					}
					default:
						vm->fault_va = 0xf0000000u | op2;
						return I486_FAULT;	/* SSE form not modelled */
					}
				}
				break;
			default:
				vm->fault_va = 0xf0000000u | op2;
				return I486_FAULT;
			}
			break;

		default:
			vm->fault_va = 0xf0000000u | op;
			return I486_FAULT;
		}
	}
}
