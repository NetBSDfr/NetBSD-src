# fuzz rows — protocol-conformance safety suite (TCP lane, fuzzsrv.py)

Server: /tmp/intercom/p9-verify/fuzz/fuzzsrv.py (host-side, python3, no deps).
Run: `FAULT=<row> FUZZPORT=9700 FUZZLOG=<record> python3 fuzzsrv.py`
Guest: `mount_9p -u -p 9700 10.0.2.2:/ /mnt9p` (dotu; add no -c). Assumes guest
can reach host on 9700 (SLIRP 10.0.2.2; peer knows rig net). Old-vs-new A/B:
mount_9p md5 23cf65bd (image, shipped) vs 4920a9ef (out/mount_9p-validate).
TTL era (2026-12-28): the repo copy of fuzzsrv.py (this dir) is the tested
one, md5 eb5cd05efb76b80529bbbfb60f91dcd4 — adds Twrite(off,cnt,stored)
logging to FUZZLOG. Current-era clients: 6d306d92c38 code (binary dc67635c)
plus the write-continuation follow-up (wcont, see pf-write-short).

## Row grammar (extend peer driver with these lines; host computes verdict)
SAFETY <row-id> mount=<ok|fail|hang> daemon=<alive|dead|gone> rc_ls=<n> rc_cat=<n>
 rc_cp=<n> md5=<match|NA|differ> verdict=<PASS|FAIL>
Probes per row (guest, in order, each with 20 s watchdog `timeout 20`):
  P1 `ls -l /mnt9p`            -> rc_ls   (dir stats + readdir)
  P2 `md5 /mnt9p/hello`        -> rc_cat, md5 vs known e0778845...  ("hello\n")
  P3 `cp /mnt9p/hello /tmp/c && md5 /tmp/c` -> rc_cp, md5 match
  P4 `dd if=/mnt9p/big of=/dev/null bs=64k count=4` -> fold into rc_cat (nonzero=fail)
  P5 `pgrep mount_9p` on guest -> daemon state (hang counts as alive-but-stuck:
     if any probe hits watchdog, mark that rc=124 and daemon=alive anyway)
  P6 `umount /mnt9p || umount -f /mnt9p` within 15 s -> umount=<ok|fail|hang>
Host keeps FUZZLOG per row as the record artifact (server-side protocol view).

## Rows + expectations (new binary 4920a9ef unless stated)
| row | FAULT | new expected | old 23cf65bd expected-if-bug |
|---|---|---|---|
| pf-control | none | all ok, md5 match; fuzzsrv log: `Tversion msize=65536` (64K era, verified pf-64k-control-20261228; pre-64K rows show 16384) | (identical; sanity) |
| pf-maxreq | maxreq_inflate | mount ok; fuzzsrv log: every Tread count<=65512 and every Twrite count<=65504 - client caps the 256MB offer at its own 64K (verified pf-64k-maxreq-20261228, caps hit exactly) | historical (pre-64K): old stack issued Tread 65536 over a negotiated 16384 |
| pf-frame-huge | frame_huge | mount=fail (EPROTO/EIO), daemon=gone, no guest OOM | hang (waiting 32MB) or OOM churn |
| pf-frame-tiny | frame_tiny | mount=fail, daemon=gone | crossed tags: hang or wrong-data md5=differ |
| pf-read-ovr | read_ovr | rc_cat nonzero (EIO) from P2; daemon=alive; P6 ok | overrun of kernel buf: garbage md5, possible crash |
| pf-write-short | write_short | P3 rc_cp=0, md5 match — daemon continues short R_WRITEs inline until complete (FUZZLOG shows the halving Twrite chain converging, 18 Twrite for one 64 KB write, ends cnt=1 stored=1); kernel retries remain backstop only. Verified: fuzz-finalA-write-short-20261228-1049.log (c594f08c); re-verified on the reconstruction 090df951 (commit `05969c5f62c`): final-WS-wcont-20261228-1127 and -1133, 18/18 tuples equal across two boots | cp fails: "Protocol error" (EPROTO) |
| pf-stat-drift | stat_drift | rc_ls!=0 or truncated-but-bounded list; no hang; daemon=alive | unbounded-ish parse: possible hang/wrong entries |

Note pf-write-short nuance: with FAULT active forever, old binary's EPROTO is
visible immediately; new binary converges (each retry writes half again -> file
completes). md5 match = PASS either way for new; old FAILs at first cp.
Pre-continuation TTL binaries (dc67635c) FAIL this row differently: rc=0 but
the tail is LOST (size stuck mid-file, final-A probes: final-WS-dc67635c-20261228-1049)
because FS_TTL lets the vnode reclaim with dirty pages; this is why the
daemon-side continuation is load-bearing, not cosmetic (upstream hazard:
puffs FS_TTL + genfs reclaim drops dirty pages).

## Verdict notes (agreed 2026-12-27, post re-pin)
- A/B binaries: old = image /usr/sbin/mount_9p (23cf65bd), new = staged
  /tmp/mount_9p.cand (4920a9ef); exec line + md5 pinned per row as in re-pin.
- Wrap the MOUNT in the watchdog too (timeout 20). frame_huge old-side expected
  bug IS the mount hang (rc=124 = contrast demonstrated).
- frame_tiny: old may also clean-fail ("server invalid tag" errx) -> both PASS
  is an honest result; do not force contrast.
- read_ovr: old-side bug signal = md5 differ / wrong-size read, NOT a required
  crash. New PASS needs no crash, just clean EIO + daemon alive + umount ok.
- maxreq: verdict from FUZZLOG max T_read.count, not guest rc; old may show
  <=16K if kernel never asks bigger — record as-is.
- mount fails at P0 -> P6 umount=NA (not hang).
- One fuzzsrv process per row (FAULT via env), FUZZLOG per row, server binds
  0.0.0.0; 10.0.2.2 = SLIRP host.
- fi-*: if timeout/sha256/pgrep missing in image, staging via share is fine but
  pin tool provenance in the identity block.

## Failure-injection rows (vio9p + TCP lanes) — writer shape
Writer loop (guest):
  i=0; while [ $i -lt 60 ]; do
    timeout 30 dd if=/dev/urandom of=<target>/w$i bs=16k count=64 2>/dev/null; echo "w$i rc=$?" >>/tmp/w.log;
    sha256 -q <target>/w$i >>/tmp/w.sha 2>/dev/null; i=$((i+1)); sleep 0.5
  done
Reader loop (guest, parallel): `timeout 30 md5 <steady>` every 2 s -> /tmp/r.log
SAFETY row: SAFETY fi-<row> writer=<ok|err|hang> reader=<ok|err|hang>
 sha=<match|mismatch> panic=<yes|no> daemon=<alive|dead> umount=<ok|fail|hang> verdict=

Row set (re-specced 2026-12-27 after fi-mv ran VACUOUS):
- fi-mv-visibility (vio9p): t+10 mv /tmp/p9share away, t+16 back.
  EXPECTED = ZERO observable effect: qemu 11.0.2 local fsdev serves through the
  open dirfd; top-dir rename/rmdir is invisible (rmdir NOT worth a run - Linux
  keeps it alive under open fd). PASS == silent; this is a qemu-behavior pin /
  change-detector for future qemu. (First run safety-fi-mv-20261227-1117 is
  the baseline of this pin: writer 60/60, sha match, zero errors during 6 s.)
- fi-subdir-read (vio9p): steady.bin lives in /tmp/p9share/sub/; mv sub away
  t+10, back t+16. EXPECTED: reader rc!=0 while gone (per-op name resolution
  under the dirfd must fail), NEVER hang=124, rc=0 after restore, sha unchanged.
- fi-subdir-write (vio9p): writer targets /tmp/p9share/w/ only; same window.
  EXPECTED: creates rc!=0 while gone; recorded-good sha contract after restore.
  ** If subdir rows are ALSO silent: major finding (full path resolution
  caching) -> vio9p has no fault knob; all failure semantics move to TCP. **
- fi-chmod (vio9p): chmod 000 export t+10, 755 t+16. EXPECTED VISIBLE (EACCES):
  resolution through a 000 dir is required even with the root dirfd held.
  Silent result = same major-finding branch as subdir rows.
- fi-kill (TCP lane, THE real server-death row): FAULT=none fuzzsrv under
  writer+reader loop; kill -TERM server at t+10. EXPECTED: in-flight IO errors
  within watchdog (clean TCP close -> daemon EOF -> framev closes mount ->
  later ops EIO, never hang); daemon may exit (dead is PASS if mountpoint ops
  EIO quickly); umount must succeed (-f needed = finding, not failure); guest
  never hangs on stat/ls after. Kernel-independent (TCP FIN delivered; the
  stalled-request reaper 2b1d6e2fc5c only covers silent stalls) - run once
  with shipped and once with staged mount_9p for the daemon-side delta.

### TTL-era re-specs (attrcache mount, `-o ttl=1`, 2026-12-28)
Visibility of host-side changes is now bounded by the cache lifetime,
per the signed-off staleness contract: errors must appear within
ttl+epsilon (practically <=~1.2 s at ttl=1), never a sustained
stale-success window.
- fi-mv (TCP-lane writer shape, TTL mount): reader failure onset
  +526->+651 ms after mv-away (ttl-fimvb-20261228-1031); ENOENT is
  immediate post-expiry — the puffs kernel never negative-caches
  ENOENT under FS_TTL (puffs_vnops.c ~512) — and there is NO extra
  ENOENT window after restore beyond ttl.
- fi-chmod (TTL mount): chmod 000 visible to the probe within
  ttl+eps, measured +482->+596 ms (ttl-fichmodu-20261228-1034,
  PROBEUID=1000 proof line in record). The probe MUST run as a
  non-root uid: root bypasses DAC and makes the row vacuous.
- fi-kill is unchanged by the TTL client: shape preserved, w23/r24
  tallies identical to the pre-TTL pin (safety-fi-kill-new-20261228-1042).
- Concurrency guard (A3 regression class): 20/20 mount-hammer boots
  dmesg-clean under FS_TTL (ttl-hammer-20261228-1055.raw.txt; the
  earlier -1044 was a harness false-fail, not a crash).

## Harness rules (learned the expensive way, 2026-12-28, ~25 min lost)
- DAC-visibility probes (chmod/search-perm rows) MUST run as a
  non-root uid; keep the PROBEUID proof line in the record.
- NetBSD `su` has no `-s`/`-c`: drive fixtures as a real user with
  a `/bin/sh` script file instead.
- pty markers: never grep for literal marker strings — the echoed
  command line self-matches. Use computed values (or inverted
  markers) for completion detection. Root's shell is bash: its
  readline redraw can fake "continuation" lines in captures.
- The boot wrapper backgrounds qemu; killing only the wrapper
  process LEAKS THE VM, which holds the image lock and turns every
  later boot into "focus FAILED". pidfile-kill the qemu pid on
  every exit path, or use harness-native backgrounding.
- fuzzsrv `--selfcheck` must PASS in-record before any FAULT row;
  fixture files carry hardcoded atime/mtime=1700000000
  (fuzzsrv.py:53-58), so `ls` shows 2023-11-14 dates — a follow-up
  should refresh mtime on Twrite.
- Kill/fault rows must PROVE the server they kill is the one
  serving the mount: before injection check the port was free,
  the fuzzsrv child is alive, and the mount rc is value-checked
  (`MRC rc=0`). A stale server left on the port produces all-OK
  I/O after "kill" = false PASS (cost one discarded fi-kill
  attempt, -1127 boot).
- Row gates must not pin wire literals that vary per session: Twrite
  fid numbers shift (16 vs 8) — compare (off,cnt,stored) tuples
  fid-agnostically.
- Bulk writes on fuzzsrv are 2 Twrite lines per 64 KiB record
  (65504 + 32 split): N records => 2N lines, offsets unique and
  strictly monotonic, final len exact.
- NetBSD `date` has NO `%N`: no nanosecond guest clocks, and integer
  seconds can't bracket sub-second deltas. Independent timing means:
  host-side size poller (writes) or server-side ts= frames (TCP).
- A capability gate is not a capability: `iflag=direct` opens fine
  yet is silently ignored on 9p mounts (direct-on-warm == warm
  == 8.4 GB/s); `oflag=direct` fails rc=1 with an odd ENOENT
  (mechanism unresolved, out of scope). Pair any capability probe
  with a behavior test (cold-vs-warm numbers).
- Reads of guest-written data NEVER hit the server (UBC keeps the
  dirty data; srvlog shows 0 Tread). Measure honest cold reads only
  on files the guest never opened — seed them from the host side.
Safety contract for all error-expected rows (verdict=PASS):
  - while gone: rc != 0 within watchdog (error, NEVER hang=124)
  - after restore: fresh IO rc=0; steady sha unchanged from boot pin
  - every recorded-good w$i re-hashes to its logged sha after restore
  - no panic string in capture; umount ok without hangs
