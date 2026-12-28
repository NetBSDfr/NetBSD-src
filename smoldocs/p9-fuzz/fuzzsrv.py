#!/usr/bin/env python3
# fuzzsrv.py -- minimal hostile-capable 9P server for mount_9p safety rows.
# Serves a tiny in-memory tree over TCP; FAULT env selects the corruption:
#   none            honest server (control)
#   maxreq_inflate  Rversion msize = 256MB (F4: client must cap at its own offer)
#   frame_huge      Rversion size field claims 32MB (F3: OOM/hang w/o frame check)
#   frame_tiny      Rversion size field = 5 (F3: uninit tag -> crossed responses)
#   read_ovr        R_read payload+count = requested+4096 (F1: overrun of kernel buf)
#   write_short     R_write count = chunk/2, honest partial store (F2: short write)
#   stat_drift      R_read dir stats declare legacy size on dotu wire (F5: alignment)
import os, socket, struct, sys, hashlib, time

FAULT = os.environ.get("FAULT", "none")
PORT = int(os.environ.get("FUZZPORT", "9700"))
LOG = open(os.environ.get("FUZZLOG", "/tmp/fuzzsrv.log"), "w", buffering=1)

def log(*a):
    # ts appended (not prepended): row parsers anchor on line starts
    LOG.write(" ".join(str(x) for x in a) + f" ts={time.monotonic():.6f}\n")

# ---------------------------------------------------------------- fs tree
class N:
    def __init__(self, name, data=b"", isdir=False, kids=None):
        self.name, self.data, self.isdir = name, data, isdir
        self.kids = {k.name: k for k in (kids or [])}
        self.qidvers = 0
        self.ino = abs(hash(name)) & 0xFFFFFFFF

DIR = N("/", isdir=True, kids=[
    N("hello", b"hello\n"),
    N("big", bytes(65 + (i % 26) for i in range(1 << 20))),
    N("dir", isdir=True, kids=[N("d1", b"aa\n"), N("d2", b"bb\n"), N("d3", b"cc\n")]),
])

def lookup(names):
    n = DIR
    for name in names:
        if not n.isdir or name not in n.kids:
            return None
        n = n.kids[name]
    return n

dotu = False  # set at Tversion time if client asks 9P2000.u

def s(b):
    b = b if isinstance(b, bytes) else b.encode()
    return struct.pack("<H", len(b)) + b

def qid(n):
    t = 0x80 if n.isdir else 0x00
    # wire order per spec: type[1] version[4] path[8]
    return struct.pack("<BIQ", t, n.qidvers & 0xFFFFFFFF, n.ino)

def stat(n, drift=False):
    """classic stat; dotu extras appended unless drift (F5: legacy size on dotu wire)"""
    mode = (0o040000 | 0o755) if n.isdir else (0o100000 | 0o644)
    body = struct.pack("<HIQIIQQ", 0, 0, n.ino, n.qidvers, mode,
                       1700000000, 1700000000)
    body = struct.pack("<HI", 0, 0) + qid(n) + struct.pack("<IIIQ", mode, 1700000000, 1700000000, len(n.data))
    body += s(n.name) + s(b"root") + s(b"wheel") + s(b"")
    if dotu and not drift:
        body += s(b"") + struct.pack("<III", 0, 0, 0xFFFFFFFF)
    # declared size = wire size (or truncated to legacy when drifting under dotu)
    declared = len(body)
    if drift and dotu:
        legacy = len(body) - (len(s(b"")) + 12)
        declared = legacy
    return struct.pack("<H", declared) + body

def dirblob(n):
    out = b""
    for k in n.kids.values():
        out += stat(k, drift=(FAULT == "stat_drift"))
    return out

# ---------------------------------------------------------------- codec
class RD:
    def __init__(self, b): self.b, self.o = b, 0
    def take(self, k):
        v = self.b[self.o:self.o+k]; self.o += k; return v
    def u8(self):  return struct.unpack("<B", self.take(1))[0]
    def u16(self): return struct.unpack("<H", self.take(2))[0]
    def u32(self): return struct.unpack("<I", self.take(4))[0]
    def u64(self): return struct.unpack("<Q", self.take(8))[0]
    def st(self):  return self.take(self.u16())

def wr(c, size, mtype, tag, payload, force_size=None):
    frame = struct.pack("<IBH", force_size if force_size else size, mtype, tag) + payload
    c.sendall(frame)
    log(f"-> t={mtype} tag={tag} declared={force_size or size} real={len(frame)}")

def rlerr(c, tag, e):
    if dotu:  # 9P2000.u Rerror carries ecode
        p = s(os.strerror(e).encode()) + struct.pack("<I", e)
        wr(c, 7 + len(p), 107, tag, p)
    else:     # Rlerror
        wr(c, 11, 109, tag, struct.pack("<I", e))

# ---------------------------------------------------------------- handlers
fids = {}  # fid -> (node, omode/flags)

def handle(c, size, mtype, tag, rd):
    global dotu
    if mtype == 100:  # Tversion
        msize = rd.u32(); ver = rd.st()
        log(f"Tversion msize={msize} ver={ver!r} FAULT={FAULT}")
        dotu = b".u" in ver
        m = 1 << 28 if FAULT == "maxreq_inflate" else min(msize, 1 << 20)
        p = struct.pack("<I", m) + s(ver if ver else b"9P2000.L")
        if FAULT == "frame_huge":
            # real payload but bogus 32MB size field; HOLD the connection so
            # an unchecked client blocks forever (the old-side contrast).
            c.sendall(struct.pack("<IBH", 32 << 20, 101, tag) + p)
            log("fault frame_huge: conn held; old client hangs, new EPROTOs")
            import time; time.sleep(120); raise SystemExit
        if FAULT == "frame_tiny":
            # declared 5 < 7-byte minimum frame: type readable, tag not
            c.sendall(struct.pack("<IB", 5, 101))
            log("fault frame_tiny: 5-byte frame sent"); raise SystemExit
        wr(c, 7 + len(p), 101, tag, p)
    elif mtype == 104:  # Tattach
        fid = rd.u32(); rd.u32(); rd.st(); rd.st()
        fids[fid] = (DIR, 0)
        p = qid(DIR)
        wr(c, 7 + len(p), 105, tag, p)
    elif mtype == 110:  # Twalk
        fid, nf, nw = rd.u32(), rd.u32(), rd.u16()
        names = [rd.st() for _ in range(nw)]
        node = fids.get(fid, (None, 0))[0]
        qs = []
        for nm in names:
            nxt = node.kids.get(nm.decode()) if node and node.isdir else None
            if nxt is None:
                # NetBSD mount_9p (node.c:129) treats nq != nw as EPROTO:
                # its ENOENT channel is an ERROR frame, like qemu/v9fs.
                # Do NOT answer with a partial walk.
                rlerr(c, tag, 2)
                return
            node = nxt
            qs.append(qid(node))
        if node and names:
            fids[nf] = (node, 0)
        elif not names and node is not None:
            fids[nf] = (node, 0)  # dupfid walk (nw=0): success is nq=0
        p = struct.pack("<H", len(qs)) + b"".join(qs)
        wr(c, 7 + len(p), 111, tag, p)
    elif mtype in (102, 112):  # Tauth / Topen (legacy/dotu 112)
        fid = rd.u32()
        if mtype == 112:
            rd.u8()  # mode
        if fid not in fids:
            rlerr(c, tag, 2); return
        node = fids[fid][0]
        p = qid(node)  # legacy/dotu Ropen = qid[13]; extra iounit is ignored
        wr(c, 7 + len(p), 113 if mtype != 102 else 103, tag, p)
    elif mtype == 116:  # Tread
        fid, off, cnt = rd.u32(), rd.u64(), rd.u32()
        node, _ = fids.get(fid, (DIR, 0))
        blob = dirblob(node) if node.isdir else node.data
        data = blob[off:off + cnt]
        if FAULT == "read_ovr" and not node.isdir:
            # complete the request, then EXCEED it: count = requested + 4096,
            # always > chunk -> the new client must reject; the old one
            # memcpy-overruns the kernel's read buffer.
            data = data + b"\0" * (cnt - len(data)) + b"X" * 4096
        p = struct.pack("<I", len(data)) + data  # count = len(payload)
        log(f"Tread fid={fid} off={off} req={cnt} count={len(data)}")
        wr(c, 7 + 4 + len(data), 117, tag, p)
    elif mtype == 118:  # Twrite (legacy/dotu)
        fid, off, cnt = rd.u32(), rd.u64(), rd.u32()
        data = rd.take(cnt)
        node, _ = fids.get(fid, (DIR, 0))
        buf = bytearray(node.data); need = off + len(data)
        buf += b"\0" * max(0, need - len(buf))
        half = max(1, len(data) // 2) if FAULT == "write_short" else len(data)
        buf[off:off + half] = data[:half]      # short fault: store only half
        node.data = bytes(buf)
        log(f"Twrite fid={fid} off={off} cnt={cnt} stored={half} len={len(node.data)}")
        wr(c, 11, 119, tag, struct.pack("<I", half))
    elif mtype == 114:  # Tcreate: fid[4] name[s] perm[4] type[1] [ext[s] dotu]
        fid = rd.u32(); name = rd.st(); perm = rd.u32(); rd.u8()
        if dotu:
            rd.st()
        parent = fids.get(fid, (None, 0))[0]
        if parent is None or not parent.isdir:
            rlerr(c, tag, 2); return
        nm = name.decode()
        if nm in parent.kids:
            rlerr(c, tag, 17); return  # EEXIST
        kid = N(nm, isdir=bool(perm & 0x80000000))
        parent.kids[nm] = kid
        fids[fid] = (kid, 1)  # create returns an OPEN fid
        p = qid(kid)
        wr(c, 7 + len(p), 115, tag, p)
    elif mtype == 122:  # Tremove: detach the node the fid refers to
        fid = rd.u32()
        node = fids.get(fid, (None, 0))[0]
        def detach(cur):
            for k, v in list(cur.kids.items()):
                if v is node or detach(v):
                    if v is node:
                        del cur.kids[k]
                        return True
            return False
        detach(DIR)
        wr(c, 7, 123, tag, b"")
    elif mtype == 124:  # Tstat (legacy/dotu) -> Rstat: size[2] + stat
        fid = rd.u32()
        node = fids.get(fid, (DIR, 0))[0]
        st = stat(node, drift=(FAULT == "stat_drift"))
        p = struct.pack("<H", len(st)) + st
        wr(c, 7 + len(p), 125, tag, p)
    elif mtype == 126:  # Twstat -- accept silently (skip the stat payload)
        wr(c, 7, 127, tag, b"")
    elif mtype == 120:  # Tclunk
        fids.pop(rd.u32(), None)
        wr(c, 7, 121, tag, b"")
    elif mtype == 108:  # Tflush
        wr(c, 7, 109, tag, b"")
    elif mtype == 8:    # Tstatfs (dotl ext) -> Rstatfs
        p = struct.pack("<IQIIIIII", 0x01021997, 4096, 1 << 20, 1 << 19,
                        1000, 900, 100, 255)
        wr(c, 7 + len(p), 9, tag, p)
    else:
        log(f"unknown T{mtype} -> ENOTSUP")
        rlerr(c, tag, 95)

def serve(c, peer):
    global fids
    fids = {}
    log(f"conn from {peer}")
    while True:
        hdr = recvn(c, 4)
        if hdr is None: return
        size, = struct.unpack("<I", hdr)
        rest = recvn(c, size - 4)
        if rest is None: return
        mtype, tag = rest[0], struct.unpack("<H", rest[1:3])[0]
        log(f"<= t={mtype} tag={tag} size={size}")
        handle(c, size, mtype, tag, RD(rest[3:]))

def recvn(c, k):
    b = b""
    while len(b) < k:
        try: n = c.recv(k - len(b))
        except Exception: return None
        if not n: return None
        b += n
    return b

# ---------------------------------------------------------------- selfcheck
# A faithful replay of mount_9p's client sequences (lookup cross-check,
# dupfid walk, open, read, readdir framing) with spec-order parsing hardcoded
# INDEPENDENTLY of the server encoders above. Run: fuzzsrv.py --selfcheck
# (FAULT must be none). Catches testbed-encodes-a-wrong-wire bugs themselves.
def selfcheck():
    if FAULT != "none":
        print("SELFCHK SKIP: only valid with FAULT=none")
        return 2
    import threading

    ls = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    ls.bind(("127.0.0.1", 0))
    port = ls.getsockname()[1]
    ls.listen(1)
    def once():
        c, _ = ls.accept()
        try: serve(c, "selfcheck")
        except Exception as e: log(f"selfcheck conn end {e!r}")
        finally: c.close()
    threading.Thread(target=once, daemon=True).start()

    s = socket.create_connection(("127.0.0.1", port), timeout=5)
    def send(t, tag, p): s.sendall(struct.pack("<IBH", 7+len(p), t, tag)+p)
    def recv():
        h = b""
        while len(h) < 4: h += s.recv(4-len(h))
        size, = struct.unpack("<I", h); rest = b""
        while len(rest) < size-4: rest += s.recv(size-4-len(rest))
        return rest[0], struct.unpack("<H", rest[1:3])[0], rest[3:]
    def ck(cond, msg):
        if not cond: raise AssertionError(msg)
    def parse_qid(b, o):  # spec order, independent of qid() above
        return b[o], struct.unpack("<I", b[o+1:o+5])[0], struct.unpack("<Q", b[o+5:o+13])[0]
    def parse_stat(b, o, isdotu=True):
        """returns (size, qidtuple, mode, length, name, consumed)"""
        start = o
        size, = struct.unpack("<H", b[o:o+2]); o += 2
        o += 2 + 4  # type, dev
        q = parse_qid(b, o); o += 13
        mode, = struct.unpack("<I", b[o:o+4]); o += 4
        o += 8  # atime mtime
        length, = struct.unpack("<Q", b[o:o+8]); o += 8
        nl, = struct.unpack("<H", b[o:o+2]); name = b[o+2:o+2+nl]; o += 2+nl
        for _ in range(3):  # uid gid muid
            l, = struct.unpack("<H", b[o:o+2]); o += 2+l
        if isdotu:
            l, = struct.unpack("<H", b[o:o+2]); o += 2+l
            o += 12
        return size, q, mode, length, name, (o-start)
    def lookup(fdfid, nf, name):
        send(110, 20+nf, struct.pack("<IIH", fdfid, nf, 1) +
             struct.pack("<H", len(name)) + name.encode())
        t, _, p = recv(); ck(t == 111, f"lookup {name}: t={t}")
        nq, = struct.unpack("<H", p[:2]); ck(nq == 1, f"lookup {name}: nq={nq}")
        q = parse_qid(p, 2)
        send(124, 21+nf, struct.pack("<I", nf))
        t, _, p = recv(); ck(t == 125, f"lookup {name}: stat t={t}")
        size, sq, mode, ln, nm, consumed = parse_stat(p, 2)
        ck(q[2] == sq[2], f"lookup {name}: qidpath cross-check walk={q[2]} stat={sq[2]} (node.c:148)")
        ck(consumed == size + 2, f"stat {name}: framing drift consumed={consumed} declared={size+2}")
        return q, mode, ln, nm
    try:
        send(100, 0xFFFF, struct.pack("<I", 16384) + struct.pack("<H", 8) + b"9P2000.u")
        t, tg, p = recv(); ck(t == 101 and tg == 0xFFFF, "version")
        v = p[6:6+struct.unpack('<H', p[4:6])[0]]; ck(b".u" in v, f"version echo {v!r}")
        send(104, 1, struct.pack("<II", 1, 0xFFFFFFFF) + struct.pack("<H", 4) + b"root" + struct.pack("<H", 0))
        t, _, p = recv(); ck(t == 105, "attach")
        rq = parse_qid(p, 0); ck(rq[0] & 0x80, "root qid not DIR")

        qh, mh, ln_, nm = lookup(1, 2, "hello")
        ck(ln_ == 6 and nm == b"hello", f"hello stat len={ln_} name={nm!r}")
        ck((mh & 0o170000) == 0o100000 and (mh & 0o7) == 4, f"hello mode={oct(mh)}")
        qd, _, _, _ = lookup(1, 3, "dir")
        ck(qd[0] & 0x80, "dir qid type")
        ck(0 not in (qh[2], qd[2]) and qh[2] != qd[2],
           f"qidpaths not unique/nonzero: hello={qh[2]} dir={qd[2]}")

        # node_open file: proto_cc_dupfid (nw=0 -> nqids MUST be 0) + Topen
        send(110, 30, struct.pack("<IIH", 2, 5, 0)); t, _, p = recv()
        ck(t == 111 and struct.unpack("<H", p[:2])[0] == 0, "dupfid nq != 0")
        send(112, 31, struct.pack("<IB", 5, 0)); t, _, p = recv(); ck(t == 113, "open")
        send(116, 32, struct.pack("<IQI", 5, 0, 8192)); t, _, p = recv(); ck(t == 117, "read")
        cnt, = struct.unpack("<I", p[:4])
        ck(cnt == 6 and p[4:10] == b"hello\n", f"hello content {cnt} {p[4:10]!r}")

        # readdir strict framing: every record's consumed == declared (dotu)
        send(112, 33, struct.pack("<IB", 3, 0)); recv()   # open dir fid 3
        names, off = [], 0
        while True:
            send(116, 34, struct.pack("<IQI", 3, off, 8192)); t, _, p = recv()
            cnt, = struct.unpack("<I", p[:4])
            if cnt == 0: break
            o = 4
            while o < 4 + cnt:
                size, q, m, l, nm, consumed = parse_stat(p, o)
                ck(consumed == size + 2, f"readdir {nm!r} drift consumed={consumed} decl={size+2}")
                ck(q[2] != 0, f"readdir {nm!r} zero qidpath")
                names.append(nm.decode()); o += size + 2
            off += cnt
            ck(off < 1 << 20, "readdir runaway")
        ck(sorted(names) == ["d1", "d2", "d3"], f"readdir names {names}")

        # write roundtrip on hello (fid 5 already open mode 1 would be needed;
        # reopen rw via fresh dup+open mode 2 = RDWR)
        send(110, 40, struct.pack("<IIH", 2, 6, 0)); recv()
        send(112, 41, struct.pack("<IB", 6, 2)); t, _, _ = recv(); ck(t == 113, "open rw")
        w = b"HELLO\n"
        send(118, 42, struct.pack("<IQI", 6, 0, len(w)) + w); t, _, p = recv()
        ck(t == 119 and struct.unpack("<I", p[:4])[0] == len(w), "wwrite count")
        send(116, 43, struct.pack("<IQI", 5, 0, 8192)); t, _, p = recv()
        ck(p[4:10] == b"HELLO\n", f"readback after write {p[4:10]!r}")

        # create path (Tcreate on a dup'd fid, per nodecreate wire). The
        # real VFS create flow STARTS with a lookup that must fail with an
        # ERROR frame (node.c:129 makes nq!=nw an EPROTO, so spec-style
        # partial walk is NOT this client's ENOENT channel -- qemu/v9fs
        # answer Rerror and so must we; asserting this caught testbed
        # defects #2 and #3 by construction).
        send(110, 59, struct.pack("<IIH", 1, 7, 1) + struct.pack("<H", 3) + b"new")
        t, _, p = recv()
        ck(t == 107, f"missing-name lookup must answer error frame, got t={t}")
        ec, = struct.unpack("<I", p[len(p)-4:])  # dotu Rerror: ename[s] ecode[4]
        ck(ec == 2, f"missing-name lookup ecode={ec} (want ENOENT=2)")
        send(110, 60, struct.pack("<IIH", 1, 7, 0)); recv()          # dup root
        cp = struct.pack("<I", 7) + struct.pack("<H", 3) + b"new" + \
             struct.pack("<IB", 0o644, 0) + struct.pack("<H", 0)     # dotu ext
        send(114, 61, cp); t, _, p = recv()
        ck(t == 115, f"Tcreate t={t}")
        nq_q = parse_qid(p, 0); ck(nq_q[2] != 0, "create qid zero")
        send(120, 62, struct.pack("<I", 7)); t, _, _ = recv(); ck(t == 121, "clunk after create")
        send(110, 63, struct.pack("<IIH", 1, 8, 1) + struct.pack("<H", 3) + b"new")
        t, _, p = recv(); ck(t == 111 and struct.unpack("<H", p[:2])[0] == 1, "walk to created")
        ck(parse_qid(p, 2)[2] == nq_q[2], "created qid mismatch walk vs Rcreate")
        send(112, 64, struct.pack("<IB", 8, 2)); t, _, _ = recv(); ck(t == 113, "open created")
        send(118, 65, struct.pack("<IQI", 8, 0, 3) + b"xyz"); t, _, p = recv()
        ck(t == 119 and struct.unpack("<I", p[:4])[0] == 3, "write created")
        send(116, 66, struct.pack("<IQI", 8, 0, 8192)); t, _, p = recv()
        cnt, = struct.unpack("<I", p[:4]); ck(p[4:4+cnt] == b"xyz", f"readback created {p[4:4+cnt]!r}")
        send(122, 67, struct.pack("<I", 8)); t, _, _ = recv(); ck(t == 123, "Tremove")
        send(120, 68, struct.pack("<I", 8)); recv()
        send(110, 69, struct.pack("<IIH", 1, 9, 1) + struct.pack("<H", 3) + b"new")
        t, _, p = recv(); ck(t == 107, f"removed file: lookup t={t}, want error frame")
        send(120, 70, struct.pack("<I", 9)); recv()

        for f in (2, 3, 5, 6):
            send(120, 50+f, struct.pack("<I", f)); t, _, _ = recv(); ck(t == 121, "clunk")
        print("SELFCHK PASS (lookup cross-check, dupfid nq=0, content, readdir strict framing, qidpath uniqueness, write roundtrip)")
        return 0
    except AssertionError as e:
        print(f"SELFCHK FAIL: {e}")
        return 1
    except Exception as e:
        print(f"SELFCHK ERROR: {e!r}")
        return 1

if __name__ == "__main__":
    if "--selfcheck" in sys.argv:
        sys.exit(selfcheck())
    ls = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    ls.bind(("0.0.0.0", PORT))
    ls.listen(4)
    sys.stderr.write(f"fuzzsrv FAULT={FAULT} port={PORT}\n")
    while True:
        c, peer = ls.accept()
        try: serve(c, peer)
        except (SystemExit, ConnectionError, BrokenPipeError) as e:
            log(f"conn end: {e!r}")
        finally: c.close()
