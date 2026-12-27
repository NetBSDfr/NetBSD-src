# mount_9p protocol-trust audit — findings & fixes (2026-12-27)

Static audit of usr.sbin/puffs/mount_9p (upstream Kantee code, unmodified until this
patch). Theme: **every count/length the server sends is trusted unchecked**. "Server"
here includes honest-but-buggy and Linux-fs/9p on the other end; hostile is a superset.
All fixes in one patchset: `validate-counts-v1.patch` (fs.c, ninebuf.c, nineproto.c,
node.c). Built clean -Werror. Binary: `out/mount_9p-validate` md5 `4920a9efcbb843b3b742af067c9f0947`.

## F1 HIGH — R_READ count not validated (heap overflow of kernel buffer)
`node.c puffs9p_node_read`: `count` from R_READ was passed straight to
`p9pbuf_read_data(pb, buf+nread, count)`. `puffs_framebuf_getdata` bounds-checks the
**source framebuf only**; the destination is the kernel's read buffer (chunk bytes).
Server (or wire corruption) with count > requested → memcpy overrun. Also `*resid -=
count` wrapped size_t. **Fix:** hoist requested `chunk`, reject `count > chunk` EPROTO,
check `get_4` rv.

## F2 HIGH — R_WRITE count accounted before validation
`node.c puffs9p_node_write`: `*resid -= count; nwrite += count;` executed BEFORE the
sanity check. Bogus count → *resid underflow → next T_WRITE reads past the source
buffer. **Fix:** validate `count > chunk → EPROTO` first, then account.
**Behavior change:** legitimate short R_WRITE (spec-legal, e.g. ENOSPC) now returns a
short write to the kernel instead of EPROTO-failing the whole write. This also removes
the mirror-divergence: previously the write was counted in nwrite (and thus in the
attr mirror at :586) while the kernel was told EPROTO.

## F3 HIGH — frame length unchecked in p9pbuf_read
`ninebuf.c`: server frame `size` went straight into reserve_space+read loop.
- `size > msize`: allocates/receives up to 4GB per frame → OOM-kills mount_9p → all I/O
  on the mount hangs (DoS, no corruption needed — a confused server suffices).
- `size < 7`: `p9pbuf_get_type()/get_tag()` use `getdata_atoff` whose ENOBUFS return is
  IGNORED → uninitialized tag → response matched to WRONG request → cross-request data
  corruption (a short read answered into a stat request's caller, etc.).
**Fix:** reject `framelen < 7 || framelen > p9p->maxreq` with EPROTO (framev closes the
connection → mount errors cleanly, daemon survives).

## F4 MED — handshake adopts server msize blindly
Wire evidence (pf-maxreq, 2026-12-27): shipped image client issues
Tread req=65536 despite negotiated msize=16384 — overshoots the
negotiated pipe on the wire; fixed client caps at 16360 (= maxreq-24
header budget). Both survive an honest server, but a strict server
(9p2000.L servers EOVERFLOW oversized IO) would fail the old one.
`fs.c:103` set `p9p->maxreq = server_msize` regardless of what we offered
(P9P_DEFREQLEN=16K). Server inflates → inflates the new F3 bound too. **Fix:**
`maxreq = min(ours, server's)` per spec.
**Behavior note for perf baselines:** on any rig where server msize > 16K, IO chunk is
now capped at our 16K offer (was: server's value). virtio default msize=8192 → NO
change on the vio9p rig. TCP/virtfs servers with 128K msize WILL see smaller chunks —
that's a perf knob to tune deliberately later (raise P9P_DEFREQLEN), not regress.

## F5 MED — readdir stat misalignment + count underflow
`node.c readdir`: `count` from R_READ unchecked (`get_4` rv ignored → uninitialized);
`proto_getstat` never verified that the fields consumed match the *declared* stat size →
a server whose stat size disagrees with protocol (dotu vs legacy shapes) drifts every
following entry → garbage dir entries delivered to kernel before anything detects it;
`count -= statsize` uint32 wrap extended the garbage loop.
**Fix:** readdir checks `statsize > count` → EPROTO before feeding `puffs_nextdent`;
proto_getstat now seeks to `start + declared_size` at end (GETFIELD/GETSTR already
guarantee consumed ≤ declared, so this only advances — re-aligns every record).

## F6 LOW — leaks & robustness (same patch)
- proto_getstat failure after name/uid/gid allocated leaked them (macros now
  `goto outbad` with cleanup; readdir caller can no longer see uninitialized *name).
- readdir `get_4` failure path now clunks the dirfid (`releasedf`) instead of leaking
  the server fid.

## Clean (audited, no action)
- lookup: nqid==1 + qidpath/fileid cross-check, clunk paths OK.
- p9pbuf_get_data: remaining<len → EPROTO OK. NEXTFID/NEXTTAG wrap handling OK.
- proto_getstat uid/gid free on success; dirfid list lifecycle (storedf/nukealldf) OK
  (uncached fid-per-telldir growth is theoretically unbounded — note only).
- fs.c statvfs/unmount; fsync unimplemented is fine (writes are synchronous).
- CHECK()=abort() on OUTGOING put overflow: our own bug only, fail-stop acceptable.

## Testbed notes (NOT client defects — recorded so rows read right)
- mount_9p's ENOENT channel is an ERROR frame: lookup treats Rwalk with
  nq != nw as EPROTO (node.c:129), matching qemu/v9fs server behavior of
  answering missing-name walks with Rerror(ENOENT). Spec-style partial
  walk is legal wire but not this client's protocol; fuzzsrv must (and
  v5+ does) answer missing children with Rerror. Selfcheck asserts this.
- Retry-3-then-EPROTO on failed creates: identical old-vs-new, documented
  client/vfs retry behavior. Explicitly NOT a candidate regression.
- Shadow-path durability cliff after server death (fi-kill, both binaries
  identical): once the daemon exits and the mount self-destructs, the
  mountpoint becomes a plain empty directory and subsequent writes
  silently succeed against local shadow paths. Invisible durability
  cliff -- not a candidate issue, but worth knowing: "write succeeded"
  post-mortem proves nothing about the share.

## write-short adjudication (v5 rows, 2026-12-27)
rows.md predicted new-side "converges"; measured: data COMPLETE (readback
md5 match) but app-visible EIO, old side EPROTO. ADJUDICATED: PASS on the
corrected contract -- the new client treats a spec-legal short R_WRITE as
a short write (honest, data-consistent, never hangs) instead of the old
client's protocol-level rejection; retry-until-full is the CALLER's job
under POSIX, and mount_9p surfacing the shortfall honestly IS the F2
improvement. Follow-up (non-blocking): trace why the app-visible errno is
EIO rather than the bare short count propagating -- nicer error text,
behavior already safe.

## Not fixed (documented follow-ups)
- O_APPEND offset from mirror `pn_va.va_size` (node.c write :552): stale under
  concurrent server-side growth; dotu Tlopen(O_APPEND) is the real fix (A3-adjacent).
- read loop bounded by mirror va_size (:510): stale mirror truncates reads until next
  getattr (2.3-class; removal needs perf check — extra T_READ to discover EOF).
- tag-only response matching (p9pbuf_cmp): can't detect server sending right-tag
  wrong-order... single-threaded cc serializes this; benign today.

## Verification asks (rig)
See peer brief: F1/F3/F5 are only provable with the fake-server harness (TCP lane,
A/B old vs new mount_9p); F2 short-write needs ENOSPC or fake server. vio9p failure
injection rows (backend-dir mv/chmod) cover the honest-failure paths.
