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
 * wio: wasm I/O -- a paravirtual point-to-point network interface.
 *
 * The wasm kernel has no device model, so a real NIC cannot be driven.
 * wio0 instead presents a point-to-point link that carries raw IPv4
 * packets (no Ethernet, no ARP) straight to the JS host:
 *
 *   output:  ip_output -> wio_output -> host.net_tx(ptr, len)
 *            (the host reads the linearised packet from linear memory).
 *   input:   the host appends a framed packet to a guest-owned ring in
 *            linear memory; wio_rx_drain(), called at every syscall
 *            entry, turns each entry into an mbuf and enqueues it on
 *            ip_pktq, which ip_input_drain() then delivers.
 *
 * The epoch model runs no softints and the host must never re-enter the
 * wasm engine, so the ring + syscall-boundary drain is the delivery
 * mechanism (mirroring the loopback path).  The interface only attaches
 * when the host advertises net support (host.net_enabled() != 0), so the
 * default browser demo is provably unchanged.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/device.h>
#include <sys/errno.h>
#include <sys/ioctl.h>
#include <sys/mbuf.h>
#include <sys/socket.h>
#include <sys/socketvar.h>

#include <net/bpf.h>
#include <net/if.h>
#include <net/if_types.h>
#include <net/pktqueue.h>
#include <net/route.h>

/* netinet/in_var.h, without dragging in the whole netinet header chain. */
extern pktqueue_t *ip_pktq;

/*
 * Host bindings.  net_enabled() gates attachment (0 => no interface, so
 * the base demo is untouched); net_tx() hands one linearised IPv4 packet
 * to the host, which reads it synchronously from linear memory.
 */
uint32_t wasm_net_enabled(void)
			    __attribute__((import_module("host"),
			    import_name("net_enabled")));
void wasm_host_net_tx(uint32_t, uint32_t)
			    __attribute__((import_module("host"),
			    import_name("net_tx")));

/*
 * Inbound ring, in linear memory so the host can write it directly.
 * Layout (all u32 little-endian, byte indices are monotonic counters):
 *   [0] tail  -- guest read index (guest writes)
 *   [4] head  -- host write index (host writes)
 *   [8..] data area of WASM_NET_DATA bytes; byte i lives at 8+(i&MASK).
 * A packet is framed as a u32 length followed by that many bytes.  The
 * host appends only when (head-tail)+4+len fits; the guest drains whole
 * frames at syscall entry.  Host and guest never run concurrently (the
 * epoch model), so no atomics are required.
 *
 * WASM_NET_DATA (the masked data area, NOT the whole ring) must be a
 * power of two so that (i & MASK) is a true modulo.  The 8-byte header
 * sits outside the masked region; making the *total* a power of two
 * would leave DATA = total-8 non-power-of-two and alias the length word.
 */
#define WASM_NET_HDR		8
#define WASM_NET_DATA		65536		/* power of two */
#define WASM_NET_RING_SZ	(WASM_NET_HDR + WASM_NET_DATA)
#define WASM_NET_MASK		(WASM_NET_DATA - 1)
#define WASM_NET_MTU		1500

static uint8_t wasm_net_ring[WASM_NET_RING_SZ];

static struct ifnet *wio0ifp;

/* wasm32 traps on unaligned i32 loads; the frame length sits at an
 * arbitrary byte offset, so go through memcpy. */
static uint32_t
wio_rd32(const uint8_t *p)
{
	uint32_t v;

	memcpy(&v, p, sizeof(v));
	return v;
}

static void
wio_wr32(uint8_t *p, uint32_t v)
{

	memcpy(p, &v, sizeof(v));
}

/* Host calls these once to locate the ring (exported via --export-all). */
uint32_t wasm_net_rxbuf(void);
uint32_t wasm_net_rxbuflen(void);

/* Called from wasm_net_drain() (wasm_loader.c) and autoconf (ioconf.h). */
int	wio_rx_drain(void);
int	wio_rx_pending(void);
void	wioattach(int);

uint32_t
wasm_net_rxbuf(void)
{

	return (uint32_t)(uintptr_t)wasm_net_ring;
}

uint32_t
wasm_net_rxbuflen(void)
{

	return WASM_NET_RING_SZ;
}

static int
wio_init(struct ifnet *ifp)
{

	ifp->if_flags |= IFF_RUNNING;
	ifp->if_link_state = LINK_STATE_UP;

	return 0;
}

static void
wio_stop(struct ifnet *ifp, int deactivate)
{

	ifp->if_flags &= ~IFF_RUNNING;
	ifp->if_link_state = LINK_STATE_DOWN;
}

static void
wio_rtrequest(int cmd, struct rtentry *rt, const struct rt_addrinfo *info)
{

	if (rt != NULL && wio0ifp != NULL)
		rt->rt_rmx.rmx_mtu = wio0ifp->if_mtu;
}

/*
 * if_addr_init() calls SIOCINITIFADDR (via if_ioctl) when the interface
 * has no if_initaddr; ifioctl_common returns ENOTTY for it, which makes
 * in_ifinit fail and the address assignment abort.  Handle it here the
 * way loop does: mark the interface up and give the address a route
 * handler.  Everything else falls through to the common handler.
 */
static int
wioioctl(struct ifnet *ifp, u_long cmd, void *data)
{
	struct ifaddr *ifa;

	switch (cmd) {
	case SIOCINITIFADDR:
		ifp->if_flags |= IFF_UP;
		ifa = (struct ifaddr *)data;
		if (ifa != NULL)
			ifa->ifa_rtrequest = wio_rtrequest;
		return 0;
	default:
		return ifioctl_common(ifp, cmd, data);
	}
}

/*
 * Output path.  ip_output() calls this synchronously (no softint), so we
 * linearise the packet and hand it straight to the host.  The host reads
 * the bytes during the import call while the guest is running, so the
 * buffer is stable for the duration.
 */
static int
wio_output(struct ifnet *ifp, struct mbuf *m, const struct sockaddr *dst,
    const struct rtentry *rt)
{
	uint32_t len;

	if ((ifp->if_flags & IFF_UP) == 0) {
		m_freem(m);
		return ENETDOWN;
	}
	if (m_defrag(m, M_DONTWAIT) == NULL) {
		m_freem(m);
		return ENOBUFS;
	}
	len = m->m_pkthdr.len;
	if (len > 0xffff) {
		m_freem(m);
		return EMSGSIZE;
	}
	wasm_host_net_tx((uint32_t)(uintptr_t)mtod(m, void *), len);
	if_statadd2(ifp, if_opackets, 1, if_obytes, len);
	m_freem(m);

	return 0;
}

/*
 * True when the host has queued at least one whole inbound frame that the
 * guest has not drained yet.  wasm_child_runnable() polls this so a child
 * blocked in poll()/read() on a socket wakes when host-delivered data
 * arrives (the ring write happens in a host callback, not a syscall, so
 * nothing else makes the waiter runnable).
 */
int
wio_rx_pending(void)
{

	if (wio0ifp == NULL)
		return 0;
	return wio_rd32(&wasm_net_ring[4]) != wio_rd32(&wasm_net_ring[0]);
}

/*
 * Drain the inbound ring.  Called from wasm_net_drain() at every syscall
 * entry, before ip_input_drain(), so freshly received packets are on
 * ip_pktq before that runs.  Enqueues whole frames only; a partial frame
 * (host mid-append) is left for the next drain.  Returns the number of
 * frames moved (wasm_net_drain bumps the activity counter on that, so
 * poll-blocked socket readers wake even when another process did the
 * drain and emptied the ring).
 */
int
wio_rx_drain(void)
{
	struct ifnet *ifp = wio0ifp;
	int n = 0;

	if (ifp == NULL)
		return 0;

	for (;;) {
		uint32_t head = wio_rd32(&wasm_net_ring[4]);
		uint32_t tail = wio_rd32(&wasm_net_ring[0]);
		uint32_t len, off, c1;
		struct mbuf *m;

		if (head == tail)
			break;
		if (head - tail < 4)
			break;			/* partial header */
		len = wio_rd32(&wasm_net_ring[WASM_NET_HDR + (tail & WASM_NET_MASK)]);
		if (len == 0 || len > WASM_NET_MTU) {
			/* corrupt or oversize: resync by dropping the ring */
			wio_wr32(&wasm_net_ring[0], head);
			break;
		}
		if (head - tail < 4 + len)
			break;			/* partial payload */

		MGETHDR(m, M_DONTWAIT, MT_DATA);
		if (m == NULL)
			break;
		if (len > MHLEN) {
			MCLGET(m, M_DONTWAIT);
			if ((m->m_flags & M_EXT) == 0) {
				m_freem(m);
				break;
			}
		}
		off = (tail + 4) & WASM_NET_MASK;
		c1 = MIN(len, WASM_NET_DATA - off);
		m_copyback(m, 0, c1, &wasm_net_ring[WASM_NET_HDR + off]);
		if (c1 < len)
			m_copyback(m, c1, len - c1,
			    &wasm_net_ring[WASM_NET_HDR]);
		m->m_len = m->m_pkthdr.len = len;
		m->m_pkthdr.rcvif_index = ifp->if_index;

		tail += 4 + len;
		wio_wr32(&wasm_net_ring[0], tail);

		if (pktq_enqueue(ip_pktq, m, 0) == 0) {
			m_freem(m);		/* queue full: we still own it */
			continue;
		}
		if_statadd2(ifp, if_ipackets, 1, if_ibytes, len);
		n++;
	}
	return n;
}

void
wioattach(int n)
{
	struct ifnet *ifp;

	if (wasm_net_enabled() == 0)
		return;			/* host net off: base demo unchanged */

	ifp = if_alloc(IFT_OTHER);
	if (ifp == NULL)
		return;

	if_initname(ifp, "wio", 0);
	ifp->if_mtu = WASM_NET_MTU;
	ifp->if_flags = IFF_POINTOPOINT | IFF_MULTICAST;
	ifp->if_init = wio_init;
	ifp->if_stop = wio_stop;
	ifp->if_ioctl = wioioctl;
	ifp->if_output = wio_output;
	ifp->if_type = IFT_OTHER;
	ifp->if_hdrlen = 0;
	ifp->if_addrlen = 0;
	ifp->if_dlt = DLT_NULL;
	IFQ_SET_READY(&ifp->if_snd);

	if_initialize(ifp);
	ifp->if_link_state = LINK_STATE_UP;
	ifp->if_flags |= IFF_RUNNING;
	wio0ifp = ifp;
	if_register(ifp);

	printf("wio0: paravirt point-to-point IPv4 NIC (host bridge)\n");
}
