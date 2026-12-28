# P9 work handoff — state as of 2026-12-28 (campaign CLOSED, everything shipped)

Companion to `smoldocs/p9_improvement_smolBSD.md` (the narrative:
§1–5 kernel + userspace story, §6 perf with the consolidated baselines
in §6.5, §7 the server-death campaign), `smoldocs/p9-weekly-summary-20261228.md`
(that week's before/after tables and shipping record) and
`smoldocs/p9-upstream-notes.md` (upstream candidates). This file is
the operational state for whoever resumes.

## Status: DONE

The full stack is published and verified end-to-end on 2026-12-28:

- Kernel SMOL #51, SMOLX and i386 SMOL published; site digests
  matched the locally built objects byte-for-byte (amd64 `smolbsd`
  sha256 `ed772119…`, i386 `1fc9efb8…`, `smolbsdx` `b8bd541a…`).
  The aarch64 kernel asset was deliberately left untouched (not
  boot-testable on this host; no regression to the prior asset).
- Client `mount_9p` (msize 64K + attr TTL + write continuation) in
  both published sets — amd64 member md5 `bc3d07b2…`, aarch64
  `da5893d2…`. A clean rebuild of the publish path reproduced
  `bc3d07b2` **bit-for-bit**: the set build is deterministic from a
  clean tree at HEAD, so the published binary and the verified
  binary are the same object by construction.
- Final gate on a freshly built production image: installed client
  probed in-image, production lane auto-mounted at boot, read/write
  smoke verified on both ends, guest `uname` `(SMOL) #51`. Rig
  records: `maki/p9-probe/finalgate-fg-20261228-1530.raw.txt`.
- A standard unmodified image build passes the kernel+sidecar
  validation (kernfetch) — the release-mismatch window opened by
  the publish pause is closed and self-healing.

## Repos

- **NetBSD-src** fork, branch **`supasmol`**: the whole campaign
  (driver, client, docs, harness rules) is pushed. Only docs-only
  commits (this file, the weekly summary, upstream notes) may be
  unpushed at the moment of writing — check `git log origin/supasmol..HEAD`.
- **smolBSD** (image pipeline): `sets/<arch>/smolset.tar.xz` refreshed
  from the tree (2026-12-28, predecessors kept as `*.bak-20261228`);
  test services `p9test`/`p9build` and share payloads as before.

## If you resume — the remaining work, in order

1. **Upstreaming**: `smoldocs/p9-upstream-notes.md` — five candidate
   items (viocon `enqueue_prep` KASSERT boot-panic under DIAGNOSTIC;
   `vfs_mount()` VFS_START error-leg leak; puffs self-LOOKUP
   EDEADLK guard; puffs FS_TTL dirty-residue reclaim hazard;
   historical Tread-over-msize note) plus one refuted non-finding
   kept as a methodology caution. Needs per-item review and shaping
   for gnats / tech-kern; nothing fork-side blocks it.
2. **Publish-flow design**: the publish script rebuilds the sets and
   uploads whatever tar `obj/` holds; a list entry that cannot build
   aborts packaging *silently* and the stale tar ships (observed
   2026-12-28: the hand-built `wsfb_drv.so` entry made aarch64
   publish a pre-fix client; the entry is now commented with a
   hazard note in `diverges/aarch64.list`). Real fix: build wsfb
   with the documented `XORG_VERSION_CURRENT` hand-step, or make the
   publish fail loudly instead of uploading stale bytes.
3. **Perf backlog**: dotl readdir batching (the next lever after the
   64K msize round); attr-TTL interaction with dotl lookups is
   unexplored territory.
4. **Robustness backlog**: vio9p pool slots have no timeout path — a
   permanently broken server strands INFLIGHT requests forever;
   `S_IFIFO` not mappable over dotl; write-short EIO-vs-shortcount
   contract needs a doc sentence; fuzz server fixture mtimes drift
   and suite rows must re-pin (see harness rules).
5. **9P2000.L scope**: only `TREADLINK` is negotiated; audit other
   dotl opcodes before ever using them (the 72/TMKDIR enum-collision
   class of bug).

## Gotchas (cost hours, respect them)

- **mount_9p has no `.depend`**: objects build in-tree; editing any
  header silently reuses stale `.o`. ALWAYS `rm -f *.o mount_9p`
  before nbmake after header edits, and check the compile lines
  appear in the output.
- p9test VM lifecycle: after `kill -9` ALWAYS re-bake the image
  (`mkimg.sh -s p9test -m 512 -i images/p9test-amd64.img`) or ext2
  corruption panics the next run; remove BOTH pidfiles
  (`qemu-p9test.pid` + `/tmp/p9qemu.pid`) or startnb.sh silently
  refuses.
- QEMU 11: no msize capping (rejects only < 8192, cap ~4 MB);
  `-trace enable='v9fs_*'` needs the separate `-trace` arg form;
  a halted `-d` VM still burns ~90 % CPU.
- Test flow: rc remounts `/mnt/mount_9p.new` from the host share,
  runs `test.sh` then `bench.sh` (both present in `~/src/p9share`
  on the amd64 box; report → `/mnt/report-rc.txt` before halt).
  To bench: share must contain `bench/` dir + `bench.sh`.
- **Set provenance**: the publish path REBUILDS the sets (stamp
  guard forces a cleandir on arch switch); gate what the SITE serves
  after publishing (member md5 + ELF `e_machine` — `mksmolset.sh`
  already enforces the latter), never assume your staged tar is what
  shipped. Rebuilds are byte-reproducible (verified 2026-12-28), so
  member drift means the tree moved. Embedded `__FILE__` path form
  (absolute vs relative, build-cwd dependent) was once mistaken for
  a source difference — normalized disassembly settles it.
- **Image md5s are boot-unstable** (rw root writes during boot):
  a post-build hash is only valid with the writer process gone +
  `sync` + double read; a hash of a booted image must be annotated
  boot-drift, and old images never pick up new sets (sets apply at
  image-build time only).
- **Capability gate ≠ capability**: `O_DIRECT` passes the mount_9p
  open gate but is silently ignored; guest-written data never
  re-reads from the server, so cold-read benches need host-seeded
  files. Measure drains with an independent host clock.
- Timestamps: always `date -u` (and `%H:%M:%S`, NetBSD `date` has no
  `%N`); cite digests only from raw command output and record names
  only from post-hoc `ls` (harness rules: `smoldocs/p9-fuzz/rows.md`).

## Verification model (fast re-verify)

- The rig boots the HOST kernel slot (`kernels/<arch>/smolbsd`,
  startnb.sh `-k`), which the image-build's kernfetch refreshes from
  the publish site; the site serves what images bake at build time.
- Production lane auto-mounts at boot; known pins: `bench2.sh` read
  md5 `0c56d7ee…`; write probes are compared both-ends (guest
  `cat` + host file md5).
- Kernel identity: `uname -a` banner `#NN` + slot md5 (host-side boot
  log alone does not show `#NN`).
