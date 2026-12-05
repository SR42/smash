# Smash TLA+ Models (+ Lean proofs)

> Re-run everything: `bash model/run_all.sh /path/to/tla2tools.jar`. Current status, the code↔model mapping and what is and isn't covered: **"2026-12 audit"** below.

This directory contains TLA+/PlusCal models of Smash's core state machine, plus
machine-checked Lean 4 formalizations of the corresponding safety properties.

## Files

### TLA+ / PlusCal
- `SmashCore.tla` / `.cfg` — the allocator↔compressor PROT/state model. A single
  `BuggyMode` constant selects fixed (`FALSE`) vs. pre-fix (`TRUE`) behaviour;
  there is no separate `*Buggy.tla` file. Run the buggy demonstration with
  `SmashCore_buggy.cfg` (`BuggyMode = TRUE`). Phase 2's compress-finish models
  all three outcomes: immediate reclaim (`COMPRESSED`), deferred reclaim
  (`COMPRESSED_SHADOW`), and the ratio-gate failure (`kMinCompressRatio` not
  met → no blob stored, `PROT_RW` restored, back to `ACTIVE`, cold streak
  consumed via `coldCount := 0` — compressPage's gate-failure path with the
  per-page fail-count backoff). The failure branch also exists in
  `SmashCoreSym.tla`'s `CompCompress` and as `compressFail` / `p2Fail` in the
  Lean modules.
- `SmashCoreSym.tla` / `.cfg` / `_buggy.cfg` — **symmetry-reduced** companion to
  `SmashCore.tla`. `Pages` / `AppThreads` / `Compressors` are model-valued
  constants and the compressor's integer cursor is replaced by a
  non-deterministic page pick, so `SYMMETRY AllSymmetry` applies. This is the
  scalable way to model-check `SmashCore` at 3+ pages (`SmashCore.tla` itself,
  with integer pages, cannot use SYMMETRY and blows up).
- `SmashRestoreRace.tla` + `_atomic.cfg` / `_split_buggy.cfg` /
  `_procmem_fixed.cfg` — the decompress-on-fault TOCTOU model (see below).

  **Zero-page sentinel note.** The all-zero-page fast path (no blob stored;
  `algo=NONE`, restore via `memset(0)`) sits *below* this model's abstraction
  and needs no model change: `snapshot` is the page's logical value at
  compress time (here: zero), and restore is `backing := snapshot` regardless
  of the mechanism (codec vs. memset). The zero path funnels through the same
  `restorePageContents()` populate-before-readable ordering, so the verified
  `procmem` variant covers it. Likewise `SmashCore`'s `hasBlob` maps to
  "`compressed_[]` entry recorded" — the sentinel *is* a recorded entry, so
  `BlobIntegrity` is unaffected.
- `SmashThreadCreate.tla` / `.cfg` / `_fixed.cfg` — the pthread_create-time
  TLS-fault model.
- `SmashForkPause.tla` + `_checkthenset_buggy.cfg` / `_setthencheck_fixed.cfg`
  — the compressor fork-pause handshake (coordEntry / pauseForFork).
  `tick()` holds per-page and CompressStore shard spinlocks, so fork() must
  never fire mid-tick (the child inherits the locks locked, no owner). The
  pre-fix coordinator order — check `paused` THEN set `inTick` — is a TOCTOU:
  prepare can set `paused` and observe `inTick = 0` inside the gap, and
  fork() proceeds concurrently with tick() (`NoForkDuringTick` violated).
  The fixed Dekker-style order — publish `inTick` FIRST, then check `paused`,
  backing off if set — passes. Both sides use seq_cst in the code; the model
  assumes SC. The 50 ms cap on the prepare wait is intentionally not modeled
  (deliberate best-effort deadlock-avoidance tradeoff).
- `SmashDeferredProtNone.tla` + `_guarded_buggy.cfg` / `_unconditional_fixed.cfg`
  — the deferred-reclaim compress-snapshot PROT_NONE crash (root-caused
  2026-07-08, full-mode rocksdb SIGSEGV/livelock; fixed in PR #55). A monitoring
  ESCALATOR arms `PROT_NONE` on a page whose state reads `ACTIVE`
  (escalateToDeepMonitoring), and the compressor's deferred-branch snapshot read
  restored `PROT_RW` only for a captured state of `ACTIVE_MONITORING` — so it read
  a `PROT_NONE` page directly and faulted. `guarded` (pre-fix) violates
  `NoProtNoneRead`; `unconditional` (the fix — restore `PROT_RW` before every
  snapshot) satisfies it. `NoStaleRead` holds in BOTH variants (the page is still
  backed, so the fix recovers live data — the crash was a fault, not corruption).
  This is precisely `SmashCore`'s `ActiveImpliesRW` broken by a transition
  `SmashCore` never modeled (the escalation arm); this model adds the arm AND the
  consumer read, and checks safety AT THE READ. TLC (run with `-deadlock`):
  `_guarded_buggy` → `NoProtNoneRead is violated`; `_unconditional_fixed` → No
  error.

### Lean 4 (machine-checked, `lean <file>.lean`)
- `SmashThreadCreate.lean` — pre-create-workers safety.
- `SmashForkPause.lean` — companion to `SmashForkPause.tla`. Inductive
  invariant `WFP` ⇒ `reachable_safe` (fixed ordering: fork never fires
  mid-tick, every reachable state); `buggy_reachable_violates` exhibits the
  check-then-set TOCTOU trace concretely.
- `SmashRestoreRace.lean` — coherence invariant ⇒ `NoStaleRead` for the atomic
  and procmem restores; concrete counterexample for the split restore.
- `SmashCore.lean` — inductive invariant `WF ⇒ SafetyInv` (fixed mode preserved
  by every transition); buggy mode reaches `state = ACTIVE ∧ pageProt = PROT_NONE`,
  violating `ActiveImpliesRW`. Single page, atomic whole-operation transitions.
- `SmashCoreConc.lean` — the **concurrent** strengthening of `SmashCore.lean`.
  Removes the single-page / atomic-operation abstraction: the state is
  `Sys ι := ι → Page` for an *arbitrary* index type `ι` (unbounded pages), and
  `Step` is a nondeterministic relation ("some thread fires some enabled
  transition on some page; all other pages unchanged") whose reachable closure
  is *every* interleaving of *any* number of threads — the thing bounded model
  checking can only sample. Multi-step compressor operations are modeled as
  separate steps, so intermediate states are observable to concurrent threads.
  Proves `reachable_safe`: `SafetyInv` holds for every page in every reachable
  state of the fixed system, for all interleavings, unbounded in both pages and
  threads. `buggy_reachable_violates` exhibits the pre-fix decommit trace.
  Machine-checked; both headline theorems depend only on `propext` (no `sorry`,
  no `Classical.choice`, no `native_decide`).
- `SmashDeferredProtNone.lean` — companion to `SmashDeferredProtNone.tla`. The
  deferred-reclaim compress-snapshot `PROT_NONE` crash (PR #55). `FixedInv`
  (`badRead = false ∧ backed`) is an inductive invariant of the `unconditional`
  variant (init + escalate/capture/snapshot preservation) ⇒ `fixed_inv_implies_safe`
  (`NoProtNoneRead`). `BackedInv` is a variant-generic invariant ⇒
  `backed_inv_implies_safe` (`NoStaleRead` in BOTH variants — the fix recovers
  live data, not decommitted zeros). `guarded_violates_safe` exhibits the exact
  crash trace (escalate arms PROT_NONE → worker captures ACTIVE → snapshot reads
  under PROT_NONE), and `guarded_crash_is_fault_not_corruption` shows that crash
  is a fault (`NoStaleRead` still holds). All five headline theorems depend on
  **zero axioms** (no `sorry`, `Classical.choice`, or `native_decide`).

### Added by the 2026-12 audit (see "2026-12 audit" below)
TLA+ module + `_buggy` / `_fixed` cfgs + Lean companion for each:
- `SmashShadowReclaim` — the DEFAULT deferred-reclaim lifecycle with data
  values (unprotected snapshot, unlocked `zeroFreeSlots`, allocation on
  COMPRESSING/SHADOW pages, Phase B uffd MOVE+compare / classic
  PROT_READ+compare, uffd-wp vs soft-dirty tracking).
- `SmashRestoreThirdParty` — a restore by a third party (prefetch,
  `makeInert`, shutdown drain, waiter scan, another thread's fault) while the
  owner runs unlocked: split (macOS pre-#156 / Linux fallback) vs procmem vs
  PR #156 alias-write vs atomic swap.
- `SmashNonDeferredFail` — `SMASH_DEFERRED_RECLAIM=0` give-up exits that
  write the snapshot back over a writable page.
- `SmashForkRestore` — fork() vs an in-flight fault restore (child inherits
  an RW page still marked COMPRESSED); fix options.
- `SmashUffdMoveBack` — uffd Phase B mismatch path when MOVE-back and COPY
  both fail (scratch frame dropped).
- `SmashLockToken` — PR #153's one-word page lock across fork on macOS
  (Mach port tokens reassigned in the child).
- `run_all.sh` — re-runs every cfg (with `-deadlock` for the terminating
  models) and every `.lean` (`#print axioms`).

## The Bug (Found May 2024)

> **2026-12 note:** the `slotPageCompressed` fix described here no longer
> exists. `Span::classifySlotPage` (span.h:282-312) treats page state only as
> a placement preference and the slab allocates on COMPRESSING and
> COMPRESSED_SHADOW pages. In the default deferred mode the zeroed-live-slot
> hazard is closed by Phase B's content compare instead (`SmashShadowReclaim`);
> in non-deferred mode the snapshot is taken under PROT_READ (writes fault),
> but the give-up write-back is the `SmashNonDeferredFail` bug.

The original model only included `AppThread` (read/write) and `Compressor` processes,
but **did not model the Allocator**. This missed a critical race condition:

### Race Condition: Allocation During Compression

```
Allocator                          Compressor
─────────                          ──────────
                                   lock(page)
                                   state = COMPRESSING
                                   bufferData = pageData  [copy]
                                   
check: state != COMPRESSED?
  → TRUE (it's COMPRESSING)
slotFree[slot] = FALSE
pageData[slot] = "valid"  [write vtable]
                                   
                                   bufferData[slot] = "zero"  [zeroFreeSlots]
                                   state = COMPRESSED
                                   prot = PROT_NONE
                                   unlock(page)

...later, app reads slot...
  → fault (PROT_NONE)
  → decompress: pageData = bufferData
  → pageData[slot] = "zero"  ← CORRUPTION!
  → "pure virtual method called"
```

### The Fix

In `span.h`, `slotPageCompressed()` must return true for **all** compression-related
states, not just `COMPRESSED`:

```cpp
// OLD (buggy):
return page_states->get(page_idx) == PageState::COMPRESSED;

// NEW (fixed):
PageState st = page_states->get(page_idx);
return st != PageState::ACTIVE && st != PageState::EMPTY;
```

## Running the Models

Use the command-line tools (`tla2tools.jar` + a JDK on the PATH):

```bash
# SmashCore — fixed (expect: No error). Large state space; bounded constants.
java -jar tla2tools.jar -config SmashCore.cfg       SmashCore.tla

# SmashCore — buggy (expect: SafetyInv violated) via the BuggyMode=TRUE cfg.
java -jar tla2tools.jar -config SmashCore_buggy.cfg SmashCore.tla

# SmashCoreSym — symmetry-reduced; the practical way to model-check at 3+ pages.
java -jar tla2tools.jar -config SmashCoreSym.cfg        SmashCoreSym.tla   # fixed → No error
java -jar tla2tools.jar -config SmashCoreSym_buggy.cfg  SmashCoreSym.tla   # buggy → SafetyInv violated
```

The buggy run reports `Invariant SafetyInv is violated`, with a trace ending in
the **freelist-PROT_NONE** state: a page is freed while non-RW (COMPRESSED →
PROT_NONE, or MONITORING → PROT_READ), the buggy `processDecommitEntry` skips
`commitPages`, and the allocator pops it `EMPTY → ACTIVE` with the kernel bits
still non-RW — so `state = ACTIVE` coexists with `pageProt ≠ PROT_RW`, violating
`ActiveImpliesRW`. (The fixed `DecProcess` restores `PROT_RW` before the run is
pushed to the freelist.)

> Note: an earlier revision of this model used the `state = "ACTIVE"`-only free
> guard, under which the buggy violation was **not reachable** (an ACTIVE page is
> always PROT_RW). The free guard now fires on any non-EMPTY page, faithfully to
> the real free path (which does not decompress), so the bug is reachable.

## Key Invariants

- **BlobIntegrity**: Compressed pages have blobs, active pages don't
- **ProtectionSafety**: Protection bits match state
- **NoCorruptedAllocation**: Allocated slots never contain corrupted (zeroed) data

## Model Parameters

- `NumPages = 2` — Number of pages to model
- `NumSlots = 2` — Slots per page (for allocation granularity)  
- `ColdThreshold = 1` — Ticks before a page is eligible for compression

---

# SmashRestoreRace — decompress-on-fault TOCTOU (Found June 2026)

`SmashSnapshotRace1-4` all model the COMPRESS side (snapshot → madvise → mprotect)
and the writer/reader races around it. Crucially, every one of them models the
*decompress-restore* in the fault handler as a **single atomic step**
(`pageVal := snapshot; backing := BACKED; prot := RW` all at once). The real
C++ code did not: `handleFault()` / `prefetchAdjacent()` did

```cpp
decompress(blob -> scratch);
commitPages(page_addr);              // mprotect(PROT_RW): page READABLE
memcpy(page_addr, scratch, 4096);    // decompressed data lands HERE
```

Between the `mprotect` and the `memcpy` the page is **readable but still holds
the stale/zero backing** that madvise dropped. A concurrent application reader
doing an ordinary load does not fault and does not take the per-page lock, so it
reads zeros where structured data should be → the ~67% nondeterministic
full-mode failure on neuron-cc.

`SmashRestoreRace.tla` models exactly this. The fault handler's restore is
parameterized by `RestoreVariant`:

- `"atomic"` — the OLD models' single-step restore. `NoStaleRead` **holds** —
  this is *why* the previous models never caught the bug.
- `"split"` — the real pre-fix code (mprotect-RW then memcpy, two steps).
  `NoStaleRead` is **violated**; TLC produces the reader-in-the-window trace.
- `"procmem"` — the fix (`restorePageContents`): write the decompressed bytes
  through `/proc/self/mem` while the page is still PROT_NONE, *then* flip to
  PROT_RW. `NoStaleRead` **holds**.

### Running

```bash
# Buggy (real pre-fix code) — expect: Invariant NoStaleRead is violated
java -jar tla2tools.jar -config SmashRestoreRace_split_buggy.cfg   SmashRestoreRace.tla

# Old models' assumption — expect: No error (shows why they missed it)
java -jar tla2tools.jar -config SmashRestoreRace_atomic.cfg        SmashRestoreRace.tla

# The fix — expect: No error
java -jar tla2tools.jar -config SmashRestoreRace_procmem_fixed.cfg SmashRestoreRace.tla
```

### Key invariant

- **NoStaleRead**: no reader ever observes physical backing that disagrees with
  the page's current logical value. Violated only by the `"split"` restore.

The corresponding fix lives in `src/compress/compressor_thread.h`
(`CompressorThread::restorePageContents()`).

---

---

# 2026-12 audit: models vs. the code at master c4cf368

Re-audit of every model against the code after PRs #61–#156 (userfaultfd
reclaim, COMPRESSED_SHADOW + Phase B, fork handling, deferred madvise, wait
pins, adaptive prefetch, #153 metadata trim, #156 macOS alias-write). This
section supersedes the 2026-06-18 status table below.

Three kinds of claim appear here, kept distinct:
- **proven**: a Lean theorem, unbounded in the stated parameters. Checked with
  `lean` 4.36; no `sorry`; `#print axioms` shows only `propext`, or nothing.
- **model-checked**: TLC exhausted the state space at the stated bounds.
- **argued**: informal reasoning from the code. Not checked.

No refinement proof connects any model to the C++. The models are
hand-written abstractions of the orderings cited (file:line at 84f0bb9 unless
noted). All models assume sequentially consistent memory.

## How a COMPRESSED page is restored, per platform

`restorePageContents`, compressor_thread.h ~5307-5430.

| Platform / path | Mechanism | Atomic w.r.t. unlocked app threads? | Model |
|---|---|---|---|
| Linux, uffd arena page (6.8+, default) | `UFFDIO_COPY` into the MISSING page | yes: atomic install | `SmashRestoreThirdParty` "swap" (proven, checked) |
| Linux, uffd page PROT_NONE'd for fork | `UFFDIO_COPY` (exist_ok) **then** `mprotect(RW)` (#138) | yes | "procmem" (proven, checked) |
| Linux classic | `pwrite(/proc/self/mem)` while PROT_NONE, **then** `mprotect(RW)` | yes | `SmashRestoreRace` "procmem", `SmashRestoreThirdParty` "procmem" (proven, checked) |
| macOS (since #156) | write through a `mach_vm_remap` alias while PROT_NONE, **then** `mprotect(RW)`; if that mprotect fails the page stays COMPRESSED | yes | `SmashRestoreThirdParty` "alias" (checked; proven as "procmem") |
| macOS #156 fallback (alias creation fails) | `commitPages` **then** `memcpy` | **no** (split) | `_alias_fallback_buggy` (violated) |
| Linux fallback (no `/proc/self/mem`, or `mprotect(RW)` ENOMEM after the pwrite) | `commitPages`/`remapPages` **then** `memcpy`; remapPages installs a fresh zero page RW first | **no** (split) | `_split_dropped_buggy` (violated). **Open: not fixed.** |
| macOS before #156 | `commitPages` **then** `memcpy` | **no** | `_split_kept_buggy` (violated). Fixed by #156. |

Measured on macOS 26 / arm64, 16 KiB pages (`tmp/formal/macos/madv_probe.c`):
`MADV_FREE_REUSABLE` fails with EPERM on PROT_NONE **and** on PROT_READ pages,
and the bytes stay. Phase B (4922 then 4940) and the deferred-madvise sweeper
(6736 then 6738) mprotect PROT_NONE **before** `decommitPages`. So in the
default deferred mode, macOS never frees a compressed page's frame. That is an
RSS issue, not a data issue: the frame keeps its bytes, which is why the
pre-#156 split restore showed lost writes but no zero reads.

## Code ↔ model mapping

✔ = the abstraction still matches the code. △ = it diverged; the effect is
stated.

| Model element | Code (84f0bb9 / c4cf368) | Status |
|---|---|---|
| SmashCore page states EMPTY…COMPRESSED_SHADOW | `PageState` page_state.h:19-26 | ✔ |
| SmashCore Phase 2 = lock, PROT_READ, snapshot, PROT_NONE | default is the **deferred** branch: no PROT_READ, snapshot of a **writable** page, then SHADOW (compressPage 3088-3348, 3690-3704). The PROT_READ path is `SMASH_DEFERRED_RECLAIM=0` only | △ SmashCore has no data values, so it can't express a lost write; covered by `SmashShadowReclaim` |
| SmashCore Phase B = PROT_READ → verify → reclaim | classic: same (4866-4941). uffd (default on 6.8+): **UFFDIO_MOVE out → compare the moved frame → drop / MOVE back** (uffdReclaim 4470-4522, reclaimBatch 4527-4604) | △ new path; `SmashShadowReclaim` "uffd" |
| SmashCore free guard / allocator excludes compression states (README "The Bug") | `classifySlotPage` (span.h:282-312): page state is a **preference only**; allocation on COMPRESSING/SHADOW pages is allowed | △ the May-2024 fix is gone; safety now rests on the Phase B compare (`SmashShadowReclaim`, proven) |
| SmashCore fault handler = blocking page lock | handleFaultImpl 10855-11190 | ✔ (plus uffd SIGBUS cases) |
| `accessed_` / soft-dirty as "written since snapshot" | used **only** to discard (4843-4861). The comment at 3699-3701 ("writes after the snapshot reach accessed_ via the next write scan") is **false** in soft-dirty mode: `clearSoftDirty()` runs at tick end, after Phase 2 (tick 7513-7517) | △ safe today; `_track_only_*_buggy` shows tracking alone is unsound in **both** modes |
| SmashRestoreRace: the restorer is the fault handler; readers only | restorers now include prefetch (4214-4330, cross-span, up to 8 pages per direction), makeInert (7062), drainAllForShutdown (8966), waiter scan (10627-10828). Writers matter, not only readers | △ `SmashRestoreThirdParty` |
| SmashForkPause: NoForkDuringTick | pauseForFork / coordEntry 1802-1960 | ✔, but insufficient: `SmashForkRestore` |
| uffdPrepareFork (MISSING never reaches the child) | 824-858: COMPRESSED and SHADOW checked under the page lock; every MOVE path checks `forkPending()` under the lock (4473, 4559, 4451) | ✔ `SmashForkRestore` "master" NoMissingLiveInChild (checked) |
| a fork child with an in-flight restore | handleFault 10954 RW → 10982 `releaseBlob` (shard lock held by atfork prepare) → 10994 ACTIVE | **race on master**; fixed by the fork gate (00814fb): `SmashForkRestore` "gate" |
| deferred madvise sweeper | 6633-6753: tryLock, recheck COMPRESSED + pending, PROT_NONE, decommit | ✔ (argued; same per-page pattern as SmashCore DecProcess) |
| wait pins | checked under the page lock in compressPage (3100), escalate (2918), armReadCheck (991), Phase B (4824). flushPhase3Run mprotects after unlocking (2990-3013) | ✔ for data (argued); #150 and the Phase 3 gap are EFAULT/hang, not corruption |
| #149 fast recompress of prefetched-untouched pages | `pf_mark_` only lowers floors (2671-2672); reclaim still goes through compressPage + Phase B compare | ✔ (argued); safe *because* of the compare (`SmashShadowReclaim`) |
| non-deferred give-up exits | ratio 3567-3572, store 3615-3620, FixAv 3741-3745: protect RW, then memcpy the snapshot | **race** (non-default): `SmashNonDeferredFail` |
| uffd verify-mismatch error path | 4505-4508, 4586, 4599: scratch dropped even if MOVE-back and COPY both failed | **fail-unsafe**: `SmashUffdMoveBack` |
| PR #153 one-word page lock across fork (macOS Mach port token) | smash-meta 779e4e7 page_state.h ~100-190 | **crash/hang** (not corruption): `SmashLockToken` |
| SmashExternalRace / SmashFreePoolRace / SmashThreadCreate / SmashDeferredProtNone | unchanged code paths | ✔ |

## Ranked gaps, and what covers them now

1. **macOS split restore by a third party** (lost writes). Fixed by #156.
   `SmashRestoreThirdParty`: checked and proven. Residual: the #156 fallback
   and the Linux fallback are still split (`_alias_fallback_buggy`,
   `_split_dropped_buggy`).
2. **Fork-child restore window** (lost child write, or a zero page in the child).
   **Fixed by the fork gate** (fix/fork-restore-window 00814fb, `util/fork_gate.h`).
   `SmashForkRestore` variant "gate" models the shipped ordering:
   - The gate closes before any smash lock is taken. On Linux the order is
     gate close, then `pauseForFork`, then the uffd scan; on macOS,
     `pauseForFork` runs first, in the atfork prepare.
   - It drains in-flight gated sections; app-thread restores (fault,
     prefetch, `pinWaitPage`, detach) wait at a closed gate.
   - `pauseForFork` waits for the compressor tick **without a cap**
     (`in_tick_` is published, then `paused_` is checked). Compressor-thread
     fault restores are exempt from the gate and are drained by that wait.
   - makeInert and the waiter-scan pin use `tryEnter`: a closed gate makes
     them bail and retry, so no compressor thread ever waits on the gate.

   Also modeled: the ungated large-block free and the forking thread's own
   `protectForFork` restore.

   **TLC** (fixed configs run WITHOUT `-deadlock`, stuttering allowed only
   after fork):
   - `_gate_{uffd,classic}_linux_fixed`, `_gate_classic_macos_fixed`, and
     `_gate_classic_exempt_{linux,macos}_fixed` pass exhaustively, with no
     deadlock.
   - Reachability probes confirm these all occur:
     - an exempt compressor restore in progress while the forker waits;
     - makeInert/pin bailing at a closed gate (Linux order);
     - fork mid-free (the child leaks the block);
     - the child reusing a fully freed block.
   - Buggy configs still violate:
     - master (uffd, classic);
     - publishFirst;
     - buggyB / buggyScan;
     - `_gateCapped_classic_exempt_buggy`: b1ecca3's 50 ms cap lets fork
       split an exempt compressor restore;
     - `_gateStrictWait_classic_linux_deadlock_buggy`: an uncapped tick wait
       plus a compressor that *waits* at the gate gives "Deadlock reached".

   **Lean:** `gate_safe` (propext) covers the gated restorer. The compressor
   tick, `tryEnter`, the free path and deadlock freedom are TLC-only.

   Nested entries are argued only: the outer section is already counted by
   the drain.

   "Publish ACTIVE before blocking" is **not** a fix (`_publishFirst_buggy`).
   Reconciliation and wait-for-restores are alternatives that also pass.
3. **Default deferred lifecycle with data** (unprotected snapshot + allocation
   on SHADOW pages). No new bug. `SmashShadowReclaim` proves the Phase B
   compare makes it safe for **any** blob, and shows that compare-first or
   tracking-only orderings lose writes.
4. **Non-deferred give-up write-back** (`SMASH_DEFERRED_RECLAIM=0`).
   `SmashNonDeferredFail`: checked and proven. Not fixed.
5. **uffd MOVE-back + COPY double failure drops the only copy.**
   `SmashUffdMoveBack`: checked and proven (fixes: retry, or park). Not
   fixed; requires two syscall failures.
6. **#153 macOS lock token in the fork child** (crash/hang).
   `SmashLockToken`: checked and proven. The record-forker fix exists
   locally at smash-meta 6bab4d0.
7. **Not modeled (argued only)**:
   - ARM64 ordering of the unlocked bitmap read in `zeroFreeSlots` against
     an app store. It can only zero a slot in the blob; deferred mode's
     compare re-reads it one or more ticks later. Non-deferred without
     SYS_membarrier (macOS) has no later compare. Theoretical.
   - `makeResidentPageWritable`'s destructive `remapPages` fallback
     (5791-5813) zeroes a live page if mprotect fails.
   - Syscall EFAULT retry semantics (agents/syscall-compat.md).
   - #152 routing memo and #154 thrash backoff: audited, they affect policy
     only, never protection, restore or pin ordering.
   - Liveness: no cfg checks a PROPERTY. The SmashCore liveness formulas are
     defined but unused.

## Results (TLC 2026.12.03, `-workers 8`; Lean 4.36)

| cfg | expected | result | distinct states | depth | trace (states) |
|---|---|---|---|---|---|
| `SmashCore` | pass | No error (exhaustive) | 951058914 | 162 | - |
| `SmashCoreSym` | pass | No error (exhaustive) | 24804 | 34 | - |
| `SmashCoreSym_buggy` | violated | **SafetyInv is violated.** | 239 (at stop) | 9 | 8 |
| `SmashCore_buggy` | violated | **SafetyInv is violated.** | 1523334 (at stop) | 23 | 23 |
| `SmashDeferredProtNone_guarded_buggy` | violated | **NoProtNoneRead is violated.** | 6 (at stop) | 4 | 4 |
| `SmashDeferredProtNone_unconditional_fixed` | pass | No error (exhaustive) | 6 | 4 | - |
| `SmashExternalRace_locked_fixed` | pass | No error (exhaustive) | 7 | 5 | - |
| `SmashExternalRace_unlocked_buggy` | violated | **NoUnmappedRead is violated.** | 10 (at stop) | 5 | 5 |
| `SmashForkPause_checkthenset_buggy` | violated | **NoForkDuringTick is violated.** | 20 (at stop) | 8 | 7 |
| `SmashForkPause_setthencheck_fixed` | pass | No error (exhaustive) | 16 | 6 | - |
| `SmashForkRestore_buggyB_nomissing_buggy` | violated | **NoMissingLiveInChild is violated.** | 424 (at stop) | 15 | 11 |
| `SmashForkRestore_buggyScan_nomissing_buggy` | violated | **NoMissingLiveInChild is violated.** | 325 (at stop) | 14 | 12 |
| `SmashForkRestore_gateCapped_classic_exempt_buggy` | violated | **ChildCoherent is violated.** | 5313 (at stop) | 22 | 20 |
| `SmashForkRestore_gateStrictWait_classic_linux_deadlock_buggy` | violated | Error: Deadlock reached. | 2080 | 16 | 14 |
| `SmashForkRestore_gate_classic_exempt_linux_fixed` | pass | No error (exhaustive) | 7285 | 36 | - |
| `SmashForkRestore_gate_classic_exempt_macos_fixed` | pass | No error (exhaustive) | 6793 | 36 | - |
| `SmashForkRestore_gate_classic_linux_fixed` | pass | No error (exhaustive) | 26267 | 42 | - |
| `SmashForkRestore_gate_classic_macos_fixed` | pass | No error (exhaustive) | 22327 | 42 | - |
| `SmashForkRestore_gate_uffd_linux_fixed` | pass | No error (exhaustive) | 28557 | 43 | - |
| `SmashForkRestore_master_classic_coherent_buggy` | violated | **ChildCoherent is violated.** | 485 (at stop) | 18 | 17 |
| `SmashForkRestore_master_coherent_buggy` | violated | **ChildCoherent is violated.** | 702 (at stop) | 20 | 17 |
| `SmashForkRestore_master_nomissing_fixed` | pass | No error (exhaustive) | 1137 | 32 | - |
| `SmashForkRestore_master_nozero_buggy` | violated | **ChildNoZero is violated.** | 857 (at stop) | 23 | 18 |
| `SmashForkRestore_publishFirst_buggy` | violated | **ChildCoherent is violated.** | 876 (at stop) | 21 | 17 |
| `SmashForkRestore_reconcile_fixed` | pass | No error (exhaustive) | 1023 | 31 | - |
| `SmashForkRestore_waitRestores_fixed` | pass | No error (exhaustive) | 845 | 31 | - |
| `SmashFreePoolRace_locked_fixed` | pass | No error (exhaustive) | 5 | 4 | - |
| `SmashFreePoolRace_unlocked_buggy` | violated | **NoCorrupt is violated.** | 7 (at stop) | 4 | 3 |
| `SmashLockToken_linux_fixed` | pass | No error (exhaustive) | 864 | 5 | - |
| `SmashLockToken_macos_NoFalseHeld_buggy` | violated | **NoFalseHeld is violated.** | 1364 (at stop) | 4 | 4 |
| `SmashLockToken_macos_NoStaleOwner_buggy` | violated | **NoStaleOwner is violated.** | 1413 (at stop) | 4 | 4 |
| `SmashLockToken_macos_buggy` | violated | **ForkerKeeps is violated.** | 1224 (at stop) | 4 | 4 |
| `SmashLockToken_record_forker_fixed` | pass | No error (exhaustive) | 2304 | 5 | - |
| `SmashLockToken_release_all_fixed` | pass | No error (exhaustive) | 1176 | 4 | - |
| `SmashNonDeferredFail_fixed` | pass | No error (exhaustive) | 1115 | 17 | - |
| `SmashNonDeferredFail_writeback_buggy` | violated | **NoLostWrite is violated.** | 442 (at stop) | 12 | 9 |
| `SmashNonDeferredFail_writeback_stale_buggy` | violated | **AccessibleCoherent is violated.** | 298 (at stop) | 11 | 8 |
| `SmashNonDeferredFail_writeback_zeroslot_buggy` | violated | **NoZeroedNewSlot is violated.** | 438 (at stop) | 11 | 9 |
| `SmashRestoreRace_atomic` | pass | No error (exhaustive) | 684 | 22 | - |
| `SmashRestoreRace_procmem_fixed` | pass | No error (exhaustive) | 828 | 24 | - |
| `SmashRestoreRace_split_buggy` | violated | **NoStaleRead is violated.** | 207 (at stop) | 10 | 8 |
| `SmashRestoreThirdParty_alias_dropped_fixed` | pass | No error (exhaustive) | 720 | 16 | - |
| `SmashRestoreThirdParty_alias_fallback_buggy` | violated | **NoLostWrite is violated.** | 325 (at stop) | 9 | 8 |
| `SmashRestoreThirdParty_alias_kept_fixed` | pass | No error (exhaustive) | 555 | 16 | - |
| `SmashRestoreThirdParty_procmem_dropped_fixed` | pass | No error (exhaustive) | 555 | 16 | - |
| `SmashRestoreThirdParty_procmem_kept_fixed` | pass | No error (exhaustive) | 555 | 16 | - |
| `SmashRestoreThirdParty_split_dropped_buggy` | violated | **AccessibleCoherent is violated.** | 77 (at stop) | 7 | 4 |
| `SmashRestoreThirdParty_split_kept_buggy` | violated | **NoLostWrite is violated.** | 197 (at stop) | 9 | 7 |
| `SmashRestoreThirdParty_split_kept_stale_buggy` | violated | **NoStaleRead is violated.** | 290 (at stop) | 9 | 7 |
| `SmashRestoreThirdParty_swap_dropped_fixed` | pass | No error (exhaustive) | 555 | 16 | - |
| `SmashRestoreThirdParty_swap_kept_fixed` | pass | No error (exhaustive) | 555 | 16 | - |
| `SmashShadowReclaim_classic_cmp_first_buggy` | violated | **CoherenceInv is violated.** | 1261015 (at stop) | 23 | 21 |
| `SmashShadowReclaim_classic_cmp_first_lostread_buggy` | violated | **NoLostWrite is violated.** | 2747168 (at stop) | 27 | 26 |
| `SmashShadowReclaim_classic_softdirty` | pass | No error (exhaustive) | 7050053 | 58 | - |
| `SmashShadowReclaim_classic_wpscan` | pass | No error (exhaustive) | 6428433 | 58 | - |
| `SmashShadowReclaim_track_only_softdirty_buggy` | violated | **CoherenceInv is violated.** | 212058 (at stop) | 19 | 17 |
| `SmashShadowReclaim_track_only_softdirty_lostread_buggy` | violated | **NoLostWrite is violated.** | 610408 (at stop) | 23 | 22 |
| `SmashShadowReclaim_track_only_wpscan_buggy` | violated | **CoherenceInv is violated.** | 229598 (at stop) | 19 | 17 |
| `SmashShadowReclaim_track_only_wpscan_lostread_buggy` | violated | **NoLostWrite is violated.** | 543609 (at stop) | 23 | 22 |
| `SmashShadowReclaim_uffd_cmp_first_buggy` | violated | **CoherenceInv is violated.** | 475899 (at stop) | 23 | 21 |
| `SmashShadowReclaim_uffd_cmp_first_lostread_buggy` | violated | **NoLostWrite is violated.** | 1009610 (at stop) | 27 | 26 |
| `SmashShadowReclaim_uffd_softdirty` | pass | No error (exhaustive) | 5057238 | 57 | - |
| `SmashShadowReclaim_uffd_wpscan` | pass | No error (exhaustive) | 4899645 | 57 | - |
| `SmashThreadCreate` | violated | **SafetyInv is violated.** | 2879 (at stop) | 22 | 21 |
| `SmashThreadCreate_fixed` | pass | No error (exhaustive) | 36306 | 40 | - |
| `SmashUffdMoveBack_master_buggy` | violated | **DataExists is violated.** | 93 (at stop) | 15 | 8 |
| `SmashUffdMoveBack_master_read_buggy` | violated | **NoDataLoss is violated.** | 114 (at stop) | 17 | 12 |
| `SmashUffdMoveBack_park_fixed` | pass | No error (exhaustive) | 115 | 15 | - |
| `SmashUffdMoveBack_retry_fixed` | pass | No error (exhaustive) | 111 | 15 | - |

With 8 TLC workers the violated runs' stop counts and counterexample lengths vary slightly from run to run; the passes are exhaustive and deterministic.

Lean (`lean` 4.36; each file ends with `#print axioms` for its headline theorems):

| file | headline theorems | axioms |
|---|---|---|
| `SmashShadowReclaim.lean` | `uffd_safe`, `classic_safe` (any slot type σ, any values, any blob); `classicCmpFirst_violates`, `uffdCmpFirst_violates` | propext |
| `SmashRestoreThirdParty.lean` | `procmem_safe` (= #156 alias, Linux procmem), `swap_safe`; `split_violates` | propext / none |
| `SmashNonDeferredFail.lean` | `fixed_safe` (any σ); `writeback_violates` | propext / none |
| `SmashForkRestore.lean` | `gate_safe` (the shipped fork gate), `reconcile_safe`, `waitRestores_safe`; `master_violates_stale`, `master_violates_zero`, `publishFirst_violates` (gated restorer only; the free path and the exempt compressor restore are TLC-only) | propext |
| `SmashUffdMoveBack.lean` | `retry_safe`, `park_safe`; `master_violates`, `master_m6_no_data` | propext / none |
| `SmashLockToken.lean` | `fixed_safe` (record_forker, release_all given its premise, linux; any thread/page type, injective nonzero tokens); `macos_violates` | propext / none |
| existing 8 files | unchanged statements | propext / none (SmashRestoreRace previously also used Classical.choice + Quot.sound via `simp` over `Int` `!=`; now `decide`) |

No `sorry` anywhere. All 14 files check with zero errors.

TLC bounds: SmashShadowReclaim Slots={s1,s2}, Vals={0,1}, 2 app threads, MaxOps=3, MaxComp=3 ticks;
SmashRestoreThirdParty MaxCycles=3, MaxOwnerOps=4, 2 restorers; SmashNonDeferredFail Slots={s1,s2}, Vals={1,2}, MaxOps=4, MaxComp=2;
SmashForkRestore one page, MaxW=2, MaxCW=1, MaxComp=2, MaxFault=2, MaxTick=2, uffd and classic modes, Linux and macOS prepare orderings; SmashUffdMoveBack MaxFail=2, MaxW=2, MaxComp=2;
SmashLockToken 3 threads, 2 pages, Tokens {1,2,3,4}, one fork. `*_lostread_buggy` cfgs check only NoLostWrite, so the trace ends at the app's stale read of its own lost write
(the plain `_buggy` cfgs stop earlier, at the CoherenceInv precursor: the blob disagrees with the data).
Violated runs report the distinct states at the point TLC stopped; the trace length is TLC's shortest (BFS) counterexample.

`SmashCore.cfg` (2 pages, 2 app threads, 2 compressors, ColdThreshold=1, MaxReleases=1) is **exhausted**: No error, 951,058,914 distinct states (7.19 G generated), depth 162, 31 min on 40 workers (cloudnew, TLC 2026.12.03). `SmashCore_buggy` there: SafetyInv violated, 23-state trace.
The symmetry-reduced `SmashCoreSym.cfg` (3 pages) is exhaustive.


Baseline notes:
- `SmashThreadCreate.tla` was committed without its PlusCal translation (cfgs
  failed with "SafetyInv not defined"). It is now translated.
- `SmashExternalRace` and the other run-to-completion models need
  `-deadlock`; `run_all.sh` passes it.

---

# Model status / code sync (verified 2026-06-18)

> Historical; superseded by the 2026-12 audit above.

Re-checked every model in this directory against the current code. TLC results
(`tla2tools.jar` + JDK 21); Lean results (`lean <file>.lean`, zero errors):

| Model | Config | Result | Corresponds to |
|-------|--------|--------|----------------|
| `SmashRestoreRace` | `_atomic` | PASS (no error) | old models' atomic restore (why they missed the bug) |
| `SmashRestoreRace` | `_split_buggy` | **VIOLATED** NoStaleRead | the pre-fix mprotect-then-memcpy restore |
| `SmashRestoreRace` | `_procmem_fixed` | PASS (no error) | the shipped `restorePageContents` fix |
| `SmashCore` | `SmashCore.cfg` (BuggyMode=FALSE) | no violation found (state space large; not exhausted in bounded time) | allocator↔compressor PROT/state desync |
| `SmashCore` | `SmashCore_buggy.cfg` (BuggyMode=TRUE) | **VIOLATED** SafetyInv | freelist-PROT_NONE on the decommit→alloc-pop path |
| `SmashCoreSym` | `SmashCoreSym.cfg` (3 pages, symmetry) | **PASS, exhaustive** (24,804 distinct states) | symmetry-reduced `SmashCore`, fixed |
| `SmashCoreSym` | `SmashCoreSym_buggy.cfg` | **VIOLATED** SafetyInv | symmetry-reduced `SmashCore`, buggy |

Lean formalizations (machine-checked safety, independent of TLC):

| Lean file | Proves |
|-----------|--------|
| `SmashThreadCreate.lean` | pre-create-workers ⇒ `threadCreateSafe` (inductive invariant) |
| `SmashRestoreRace.lean` | coherence inv ⇒ `NoStaleRead` (atomic, procmem); split ⇒ concrete violation |
| `SmashCore.lean` | `WF ⇒ SafetyInv`, `WF` preserved by all fixed-mode transitions; buggy trace ⇒ violation (single page, atomic ops) |
| `SmashCoreConc.lean` | `reachable_safe`: `SafetyInv` for every page in every reachable state of the concurrent system — unbounded pages, unbounded threads, all interleavings; buggy trace ⇒ violation |

Note: the historical table referenced `SmashSnapshotRace4` and `SmashCoreBuggy`;
those files were never committed (the compress-side races are now subsumed by
`SmashRestoreRace`, and the buggy `SmashCore` is selected by `BuggyMode=TRUE`
rather than a separate module).

Notes:
- `SmashCore.tla` (the broad allocator+compressor PlusCal model) was left
  **untranslatable** by commit 823515f (double `lock[target]` assignment under
  one label). Fixed and re-translated; it model-checks again. Its state space
  is large; exhaustive runs are best done with bounded constants.
- The two race-specific models (`SmashRestoreRace`, `SmashSnapshotRace4`) are
  the ones that map 1:1 to the shipped data-race fixes and are confirmed in
  sync — each passes in the fixed configuration and produces a counterexample
  in the buggy configuration.
- TLC error-trace artifacts (`*_TTrace_*.tla/.bin`) are generated on a
  violation and are not source; they can be deleted.
