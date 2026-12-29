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

### Page pins vs. the compressor (PR #175)
Both model the pin protocol (pinWaitIndex: atomic { pins++;
settlePinnedLocked }, the compressor's pin checks, the page lock), not the
per-syscall wrappers, so they apply to any caller that pins the pages a
syscall will write. A step that holds a page lock is one atomic step; the
places where the code drops the lock are explicit program counters.
Invariants: `InFlightWritable` (between "kernel consumed" and "kernel wrote"
every pinned page is PROT_RW and resident) and `NoLostMessage`.
- `SmashPhase3Pin` — a pin racing Phase 3's PROT_READ arm (flushPhase3Run).
  `_unlocked_buggy` (pre-#175: checks under the lock, unlock, mprotect):
  CAS, flush drops the lock, the pin settles the page to RW/ACTIVE, the
  PROT_READ lands on the pinned page, the kernel write fails.
  `_locked_fixed` (#175: mprotect under the lock): no error, 13 states.
  Lean: `reachable_safe`, `buggy_lost`.
- `SmashBlockedFault` — glibc frees cached thread stacks with every signal
  blocked (start_thread -> __nptl_deallocate_stack -> __nptl_free_stacks ->
  _dl_deallocate_tls) and reads each one's DTV, an ld.so allocation; a
  fault there cannot be handled (the kernel forces the default action).
  Found with clangd (SIGBUS after closing files: its worker threads exit)
  and rust-analyzer / cargo at shutdown. Threads `old` (stack cached) and
  `ex` (its exit frees old's stack, then its own); the compressor reclaims
  any untouched DTV in smash memory. `_smash_buggy` (DTVs in smash's heap)
  and `_warm_buggy` (touch only the exiting thread's own DTV before the
  signals are blocked): Alive violated. `_system_fixed` (ld.so's
  allocations come from the system allocator): no error.
  Lean (`SmashBlockedFault.lean`, any number of threads, any set of cached
  stacks freed): `reachable_safe` (no axioms), `smash_dies`, `warm_dies`.
- `SmashKernelPin` — a pin held across a blocking syscall racing every path
  that makes a page inaccessible: Phase 3, armReadCheck,
  escalateToDeepMonitoring, compressPage (deferred; non-deferred with
  SMASH_P2_CHUNK on and off), Phase B shadow reclaim, the deferred sweeper,
  plus faults from other threads. t1 pins {p1, p2}, t2 pins {p1} (pin counts,
  `PinCount`); settle may fail (VMA cap).
  Buggy cfgs, one per hole: `_nopin` (pre-#175 retry path), `_p3unlocked`,
  `_ndgap` (non-deferred compressPage dropped the lock around its snapshot
  mprotect(PROT_READ) and never re-checked the pin), `_defermadvise`
  (unlocked state check, mprotect(PROT_NONE), repair afterwards),
  `_settlefail_notouch` (the guard did not touch a pinned page, so a failed
  settle left it protected). The last three were found by this model in #175
  as first pushed and are fixed in the code.
  Fixed cfgs (2 compressor actors, 2 syscalls per thread): `_deferred`,
  `_nondeferred`, `_nondeferred_defermadvise`.
  Lean (`SmashKernelPin.lean`): arbitrary page type, arbitrary guard page
  list, any number of other pin holders (an environment that pins/unpins any
  page), every compressor transition; `reachable_safe` (propext only),
  `buggy_lost`.
  Assumption: uffd write-protect tracking is WP_ASYNC (the kernel resolves
  it itself), so it never blocks a kernel write and is not modeled.
- `SmashStdioPin` — a stdio call (fgets / fread / getline / fgetc) whose
  glibc-internal read() blocks in the kernel while the compressor may
  reclaim the FILE buffer; the kernel copies the data in whenever it
  arrives. Found with clangd under smash: fgets(stdin) waiting for the next
  LSP request, the FILE buffer reclaimed under it after the cold timeout,
  the request's copy failed with EFAULT ("Transport error: Bad address").
  The compressor is one abstract step that reclaims any unpinned page (the
  pin itself vs every compressor path is `SmashKernelPin`); a lazily
  allocated buffer may land on an already-reclaimed page.
  `_warm_buggy` (the wrappers before the fix: touch on entry, no pin):
  block, reclaim, copy fails. `_pinlazy_buggy` (pin only a buffer that
  already exists): the first call's buffer is allocated inside glibc and
  never pinned. `_pinalloc_fixed` (`_IO_doallocbuf` first, pin for the
  whole call): no error. Invariants `BlockedWritable`, `NoEFault`.
  Lean (`SmashStdioPin.lean`, unbounded calls): `reachable_safe` (propext
  only), `warm_efault`, `pinlazy_efault`.
  Since then the FILE and its buffer are system memory (`fromStdioAllocSite`),
  so this protocol now covers the caller's buffer that glibc hands the kernel
  directly (`CallerPin`: fread / fwrite / fputs / puts).
  macOS (#186): `_pinsys_fixed` (Mode "pinsys", Rounds = 3): nothing at the
  stdio entry point; the syscall guard's wrapper of read$NOCANCEL /
  write$NOCANCEL, which libsystem_c's `__sread` / `__swrite` call, pins the
  buffer before the kernel call: no error. macOS master was `_warm_buggy`
  (its stdio wrappers and the per-tick warm of the std streams only touched
  the buffer). Lean: `reachable_safe_sys` (propext only).
- `SmashStdioBufPin` — the pin on an application buffer given to setvbuf /
  setbuf / setbuffer, released by the fclose / freopen wrapper, racing the
  compressor and a new stream that reuses the FILE address and pins its own
  buffer under the same key. `_early_buggy` (release, then fclose: its final
  flush reads a reclaimed buffer), `_lookup_buggy` (fclose, then release "the
  pin of this address": by then it is the new stream's), `_detach_fixed`
  (take the slot out of the table first, release it after fclose): no error.
  Lean (`SmashStdioBufPin.lean`): `reachable_safe` (no axioms),
  `early_lost`, `lookup_lost`.
- `SmashStdioFallback` — fail closed when the startup probe of glibc's stream
  allocation sites finds nothing: the stdio wrappers pin the stream buffer
  per call (`StreamPin`), under a flag decided at the constructors before the
  compressor starts. Both probe outcomes are explored; an allocation before
  the decision is smash memory. `_nofallback_buggy` (master: probe missed, no
  pins): EFAULT. `_probeonly_buggy` (flag := probe missed, ignoring a buffer
  allocated before the probe): EFAULT. `_lateflag_buggy` (the flag starts
  off: a call entered before the decision is unpinned when the compressor
  starts): EFAULT. `_decide_fixed` (flag starts on; decided as probe missed or
  an existing stream in smash memory, Rounds = 4): no error. Lean
  (`SmashStdioFallback.lean`, unbounded calls): `reachable_safe` (propext
  only), `nofallback_efault`, `probeonly_efault`, `lateflag_efault`.

### Chunked trim with lock handoff (SmashTrimHandoff)
`CompressStore::trim()` (src/compress/compress_store.h: `trimShardChunked`,
`trimBinChunked`, `trimHandOff`) takes each shard lock in short holds
(128 free-list nodes, or 16 madvise runs) and, before each hold, lets a
store/release that is waiting for the lock go first (tickets:
`Shard::arrivals` / `served`; the trimmer spins, then yields, then sleeps
until every ticket it saw is served). Between
two holds a store can take any node, split a slot and push the remainder, or
release a blob. The pass is correct because of three things:
- a candidate page (dead at the snapshot) stops being one as soon as a slot
  on it becomes live (`clearDead`) or a free-list header is written on it
  (`pushFree`), so only pages that stayed dead with no header on them are
  decommitted;
- the walk resumes from the node it kept last only if the bin's `bin_gen`
  (bumped on every unlink) is unchanged; otherwise it restarts the bin, and
  after 8 restarts it gives up the region for this pass;
- the trimmer acquires only when every waiting store/release has been
  served, whether or not the waiter is on a CPU. (The first version waited
  only while it spun, 2^14 spin hints; a waiter that had yielded in
  `Spinlock::lockSlow` or was preempted was not waited for. On a 3-core
  macOS CI runner, and on a 12-core Mac with 24 busy processes, one release
  spanned up to 2342 trim lock holds.)

`SmashTrimHandoff.tla`: one region, three pages, two bins, the slots of the
regression scenarios in `tests/test_trim_stress.cpp` (a slot whose split
remainder's header lands exactly at the start of a dead page; free slots on a
dead page; a kept node a store can take). One node per hold, so it has every
interleaving of the code's chunk sizes. Invariants: `NoLiveOnGone`,
`NoHeaderOnGone`, `NoStaleResume`, `WaitBound` (a waiting store/release waits
for at most one trim hold), `FreeListed`, `TypeOK`.
The client can be off a CPU while it waits (`OffCpu` / `OnCpu`).
- `_fixed` (the code): no error, 7,768,927 distinct states, depth 50.
- `_nocleardead_buggy`: `NoLiveOnGone` violated (a store takes a slot on a
  candidate page after the snapshot; the page is decommitted under it).
- `_nopushclear_buggy`: `NoHeaderOnGone` violated (the split remainder is
  pushed on a bin the walk has finished; its header page is decommitted).
- `_nogen_buggy`: `NoStaleResume` violated (a store takes the walk's cursor
  node; the walk follows its `next_offset`, which is now blob bytes).
- `_nohandoff_buggy`: `WaitBound` violated.
- `_spinonly_buggy` (the first handoff): `WaitBound` violated (the waiter
  goes off its CPU during a hold; the trimmer re-acquires).

`SmashTrimHandoff.lean`, for any slot type, page type, header map, coverage
relation and number of bins, with the trimmer's steps (snapshot, keep/drop a
node of any bin in any order, restart, abandon, decommit) interleaved
arbitrarily with stores, releases, unlinks and pushes: `reachable_safe` (no
live slot and no free-list header on a decommitted page; propext only),
`nocleardead_lost`, `nopushclear_lost` (concrete traces, no axioms);
`resume_sound` (bin_gen unchanged implies the cursor node is still on the
bin) and `nogen_stale`; `handoff_wait_bound` (ticket handoff, the waiter
on or off a CPU), `nohandoff_waits_two`, `spinonly_waits_two`.

Not modeled: `resetRegion` during a pass (it clears the candidates and bumps
every `bin_gen`), several regions, and the handoff's time cap
(`kTrimHandoffMaxNs` = 20 ms): after it the trimmer takes the lock anyway
(and only spins for that ticket until it is served), so `WaitBound` holds
only for waiters that get a CPU within 20 ms.
Whether `dead_bits` matches "no live slot on the page" is the page_live
accounting, assumed here (the model's snapshot takes any subset of the pages
with no live slot).

### Stack-base query vs. glibc's pthread_getattr_np (SmashStackBaseQuery)
`callsiteArena()` needs the thread's stack base, which smash resolved on the
thread's first allocation with `pthread_getattr_np(pthread_self())`
(smash_heap.h `computeThreadStackBase`). glibc's `pthread_getattr_np(u)`
holds u's descriptor lock (`lll_lock`, not recursive) while it `realloc()`s
the affinity mask. When that realloc is the calling thread's first
allocation (a Ruby thread's first act: `native_thread_init_stack`), smash's
query nests inside it and waits for the lock its own caller holds: every
Puma / Rails 7.2 thread hung at birth. The fix resolves the base in
`SmashHeap::threadInit` (before app code runs, holding no lock); the realloc
glibc makes inside that query finds smash's reentrancy guard set.

`SmashStackBaseQuery.tla`: two threads, their descriptor locks, the cached
base and the guard; each thread primes (fix only) and then makes one app
`pthread_getattr_np(u)` for any u (or, `CrossOnly`, only the other thread).
Deadlock checking on (`CHECK-DEADLOCK`; the only terminal state is all
done). Invariants: `NoSelfWait`, `NoHoldAndWait`, `TypeOK`.
- `_prime_fixed`, `_prime_cross_fixed`: no error, no deadlock.
- `_lazy_buggy`: `NoSelfWait` violated (5 states).
- `_lazy_cross_buggy`: deadlock (each thread holds the other's lock and
  waits for its own).

`SmashStackBaseQuery.lean`, for any thread type: `reachable_inv` (with
priming, smash's nested query is unreachable and each lock is held exactly
by a thread at a holding step) and `progress` (every reachable state with a
thread not done has an enabled step), propext only; `lazy_deadlock` (one
thread, no priming, reaches a state with no enabled step; no axioms).
Regression test: `test_thread_getattr_first_alloc_lo{0,1}` (hangs against
master; a watchdog fails it after 20 s).

### Alternate signal stacks in smash's heap (SmashAltStackPin)
The kernel writes the frame of every `SA_ONSTACK` signal (smash's fault
handler is installed `SA_ONSTACK`) onto the registered alternate stack; on a
page smash compressed that kernel-mode write fails and the process is killed
(SIGSEGV, `si_code` `SI_KERNEL`, `si_addr` 0) on the thread's next touch of
any compressed page. An app's malloc'd alternate stack (Ruby: 16 KiB per
thread) is smash heap memory and cold until a signal arrives; the
sigaltstack interposers only untracked EXTERNAL ranges. They now pin the
stack's pages (`AltStackPins`, `sigaltstackPinned` in smash_heap.h): pin the
new stack, register it, then unpin the previous one; thread exit unpins.

`SmashAltStackPin.tla`: one thread registers A, replaces it by B, disables
it; the compressor compresses any unpinned stack at any time (malloc'd
memory may start cold); a signal may arrive at any time.
- `_fixed`: no error (`NoFatalSignal`, `RegisteredPinned`, `PinsReleased`).
- `_nopin_buggy` (master): `NoFatalSignal` violated (register, compress,
  signal).
- `_unpinfirst_buggy` (unpin the old stack before registering the new one):
  `NoFatalSignal` violated.

`SmashAltStackPin.lean`: `reachable_safe` (fixed program: no fatal signal,
the registered stack pinned and not compressed, all pins released at the
end; propext only), `nopin_reaches_fatal`, `unpinfirst_reaches_fatal`
(concrete traces, no axioms). Not modeled: more than one thread (pins are
per-thread state; the per-page pin count is shared and saturating, as for
futex pins), a settle that fails (VMA cap; the interposer then write-touches
the page, as `KernelGuard` does), stacks larger than 16 pages (only the top
16 pages are pinned). Regression test: `test_altstack_heap_pin{,_nouffd}`, with
`test_altstack_heap_pin_nofix_fails` (`SMASH_ALTSTACK_PIN=0`, must be
killed).

### Where the fault handler's frame lands (SmashSmallStackFault)
A fault on a compressed page makes the kernel push a signal frame, and
smash's handler runs on top of it: on the thread's alternate stack iff the
handler was installed `SA_ONSTACK` and the thread has one, otherwise on the
stack the thread is running on. A coroutine, fiber or goroutine stack is
small and has no guard page, so a frame there overwrites the memory below
it. On master `altStackWanted()` (src/vm/fault_handler.h) gave threads a
64 KiB alternate stack and the handler `SA_ONSTACK` only if external tracking
might be on: on Linux `SMASH_TRACK_EXTERNAL` != 0, on macOS only
`SMASH_TRACK_EXTERNAL=1`. go-ycsb (Go + SQLite) at `SMASH_TRACK_EXTERNAL=0`
died of Go heap corruption in 9 of 10 runs (0 of 4 with `SMASH_ALTSTACK=1`).
The fix: always, unless `SMASH_ALTSTACK=0` (negative tests only).

`SmashSmallStackFault.tla`: the environment (platform,
`SMASH_TRACK_EXTERNAL`, `SMASH_ALTSTACK`) is chosen in `Init` from the cfg's
sets; each thread runs `threadInit` (`installThreadAltStack`: a smash stack
iff wanted and the thread has none), then in any order registers its own
alternate stack (the sigaltstack interposers keep it), disables it (only with
`AppMayDisable`), switches between its own stack and a small one, and faults.
Invariants: `NoFrameOnSmallStack`, `RunningHasAltStack`, `TypeOK`.
- `_fixed` (3 threads, both platforms, TE unset/0/1, `SMASH_ALTSTACK`
  unset/1): no error, 8,748 distinct states, depth 13.
- `_master_te0_linux_buggy` (go-ycsb's config): `NoFrameOnSmallStack`
  violated (5-state trace: the thread has an alternate stack of its own, but
  the handler is not `SA_ONSTACK`).
- `_master_macos_buggy` (macOS default): `NoFrameOnSmallStack` violated.
- `_master_linux_te_on_fixed` (master, TE unset or 1, 3 threads): no error,
  2,916 distinct states (why only the TE=0 runs corrupted on Linux).
- `_nofix_buggy` (`SMASH_ALTSTACK=0`): `NoFrameOnSmallStack` violated.
- `_appdisable_residual_buggy`: the fix, but the app disables its thread's
  alternate stack (`SS_DISABLE`) and then faults on a small stack:
  `NoFrameOnSmallStack` violated. Not fixed (the app chose to have no
  alternate stack; the interposers pass `SS_DISABLE` through).

`SmashSmallStackFault.lean`, for any thread type and every interleaving (a
step lets any set of threads take one local step each), every platform and
TE value: `fixed_safe` (fixed `altStackWanted`, `SMASH_ALTSTACK` not 0, no app
`SS_DISABLE`: no handler frame on a small stack; every started thread has an
alternate stack and the handler is `SA_ONSTACK`); `master_te0_linux_corrupts`,
`master_macos_corrupts`, `nofix_corrupts`, `appdisable_corrupts` (concrete
traces). No axioms. Not modeled: a thread that runs app code before
`threadInit` (one not created through alloc8's `pthread_create` interposer),
an `mmap` or `sigaltstack` failure in `installThreadAltStack` (that thread
then has no alternate stack), an app alternate stack too small for smash's
handler, nested faults. Regression test: `test_small_stack_fault` (and
`_classic` on Linux), with `test_small_stack_fault_nofix_fails`
(`SMASH_ALTSTACK=0`, must fail).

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
- `SmashGateRetry` — EAGAIN on an external page's ioctl: retry outside every
  section, give up only when nested.
- `SmashTwinDrop` — freeing the twin scratch's frames without a REMOVE
  event (unregister, madvise, register again) vs the other ways considered.
- `SmashLockToken` — PR #153's one-word page lock across fork on macOS
  (Mach port tokens reassigned in the child).
- `SmashLiveness` — progress of the fault / deferred-reclaim protocol (the
  other models check safety only). Properties: `AccessCompletes` (every access
  completes, even if the page is reclaimed again before the retry),
  `LocksReleased`, `ColdCompressed` (a compressible page nobody touches ends up
  COMPRESSED and stays so). Results and assumptions: "Liveness" below.
- `run_all.sh` — re-runs every cfg (with `-deadlock` for the terminating
  models) and every `.lean` (`#print axioms`).

### Liveness (`SmashLiveness`)

| Config | Expect | Result | Distinct states | Trace |
|---|---|---|---|---|
| `_uffd_fixed` (2 pages, 2 threads, 1 fault slot) | pass | all three properties hold | 9846 | - |
| `_classic_fixed` (mprotect path, one incompressible page) | pass | all three hold | 12776 | - |
| `_prefetch_fixed` | pass | `AccessCompletes`, `LocksReleased` hold | 14855 | - |
| `_threads3_fixed` (1 page, 3 threads) | pass | all three hold | 981 | - |
| `_prefetch_untimed_buggy` | violated | livelock: the page is reclaimed during every prefetch | 9715 (at stop) | 38 |
| `_blockprefetch_buggy` | violated | deadlock: a prefetch that waits for a lock while holding a slot | 4674 (at stop) | 23 |
| `_weaklocks_buggy` | violated | starvation on a lock / slot / retry | 9846 | 89 |

Progress is conditional. It assumes:
1. **Fair locks.** Page locks and fault slots are test-and-set spins with no
   queue; the code does not bound how often a thread can lose the race
   (`_weaklocks_buggy`).
2. **Prefetch does not always outlast the cold timeout.** The handler restores
   the page, prefetches, then retries; the compressor could in principle take
   the page back in between, every time (`_prefetch_untimed_buggy`). The window
   is microseconds against seconds, but nothing enforces it.

`ColdCompressed` is not claimed with prefetch on (a neighbour's faults can keep
restoring a cold page). Not modeled: fork, external memory, thrash back-off (a
bounded delay), a restore that fails for lack of VMAs. 2 pages with 3 threads
has 79,610 states, but its temporal check did not finish in 85 s on one laptop
core; it has not been completed. The older `FaultedThreadResumed` formula in
`SmashCore.tla` is violated under that module's `Spec` (weak fairness only, 1
page), as expected for a lock without a queue.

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

# 2026-12 audit: models vs. the code (re-anchored to master 1fe4dbe)

Re-audit of every model against the code after PRs #61–#156. Re-anchored after
the merge train **#159, #167, #165, #166, #164, #153, #158, #163, #160**:
file:line references below are to master **1fe4dbe** (`src/compress/
compressor_thread.h` unless noted). This section supersedes the 2026-06-18
status table at the end of this file.

Three kinds of claim appear here, kept distinct:
- **proven**: a Lean theorem, unbounded in the stated parameters. Checked with
  `lean` 4.36; no `sorry`; `#print axioms` shows only `propext`, or nothing.
- **model-checked**: TLC exhausted the state space at the stated bounds.
- **argued**: informal reasoning from the code. Not checked.

No refinement proof connects any model to the C++. The models are
hand-written abstractions of the orderings cited. All models assume
sequentially consistent memory.

## Merged fixes for the races this audit found

| Race | Merged fix | Model (buggy → fixed) |
|---|---|---|
| macOS split restore by a third party (lost writes) | #156 (c4cf368): `writeViaAlias` | `SmashRestoreThirdParty` `_split_*_buggy` → `_alias_*_fixed` |
| Linux / macOS commit-then-copy restore fallbacks | #167 (44f55add): removed. Linux falls back to `vm::swapInPage` (mremap of a filled page); otherwise the page stays COMPRESSED and re-faults | `_split_dropped_buggy`, `_alias_fallback_buggy` → `_swap_*_fixed` |
| fork() lands inside a restore | #165 (038f1049): fork gate (`util/fork_gate.h`), uncapped `pauseForFork` tick wait, `tryEnter` for makeInert / waiter pin | `SmashForkRestore` `_master_*_buggy` → `_gate_*_fixed` |
| Non-deferred give-up write-back | #167: `handBackSnapshotPage` (2133) | `SmashNonDeferredFail` `_writeback_*_buggy` → `_handback167_fixed` |
| uffd MOVE-back + COPY double failure | #159 (36e52015): `restoreScratchLocked` (1013) | `SmashUffdMoveBack` `_master_*_buggy` → `_retry_fixed`. The merged chain itself has a residual window, see gap 5 |
| #153 macOS fork lock token | #153 (c2b2f862): `releaseForeignForFork` with `fork_token_` (vm/page_state.h:147-191) | `SmashLockToken` `_macos_*_buggy` → `_record_forker_fixed` |
| `makeResidentPageWritable` destructive `remapPages` fallback | #167: removed; on failure the page stays inaccessible and re-faults (6324) | argued |

## How a COMPRESSED page is restored, per platform

`restorePageContents` (5765). Every failure leaves the page COMPRESSED with its
blob, and the access re-faults.

| Platform / path | Mechanism | Atomic w.r.t. unlocked app threads? | Model |
|---|---|---|---|
| Linux, uffd arena page (6.8+, default) | `UFFDIO_COPY` into the MISSING page | yes: atomic install | `SmashRestoreThirdParty` "swap" (proven, checked) |
| Linux, uffd page PROT_NONE'd for fork | `UFFDIO_COPY` (exist_ok) **then** `mprotect(RW)` (#138) | yes | "procmem" (proven, checked) |
| Linux classic | `pwrite(/proc/self/mem)` while PROT_NONE, **then** `mprotect(RW)`. If that mprotect fails: return false, the page stays COMPRESSED | yes | `SmashRestoreRace` / `SmashRestoreThirdParty` "procmem" (proven, checked) |
| Linux, no `/proc/self/mem` or pwrite failed | `vm::swapInPage` (vm/platform_mem.h:290): `mremap(MREMAP_FIXED)` of a filled private page over the target. Failure: stays COMPRESSED | yes: atomic mapping replacement | "swap" (proven, checked) |
| macOS (#156) | write through a `mach_vm_remap` alias while PROT_NONE (vm/platform_mem.h:314), **then** `mprotect(RW)`. Alias or mprotect failure: stays COMPRESSED (#167 removed the fallback) | yes | "alias" (checked; proven as "procmem") |
| **Historical, no longer shipped**: macOS before #156, and the commit-then-copy fallbacks removed by #167 | `commitPages`/`remapPages` **then** `memcpy` | no | `_split_kept_buggy`, `_split_dropped_buggy`, `_alias_fallback_buggy`: kept as counterexamples of the removed orderings |

Measured on macOS 26 / arm64, 16 KiB pages (`tmp/formal/macos/madv_probe.c`):
`MADV_FREE_REUSABLE` fails with EPERM on PROT_NONE **and** on PROT_READ pages,
and the bytes stay. Phase B (`reclaimShadowRange` 5224: PROT_NONE at 5380, then
decommit) and the deferred-madvise sweeper (`sweepDeferredMadvise` 7161)
mprotect PROT_NONE before `decommitPages`. So in deferred mode macOS never
frees a compressed page's frame. That is an RSS issue, not a data issue.

## Code ↔ model mapping (master 1fe4dbe)

✔ = the abstraction still matches the code. △ = it diverged; the effect is
stated.

| Model element | Code | Status |
|---|---|---|
| SmashCore page states EMPTY…COMPRESSED_SHADOW | `PageState`, vm/page_state.h | ✔ |
| SmashCore Phase 2 = lock, PROT_READ, snapshot, PROT_NONE | default is the **deferred** branch of `compressPage` (3522): no PROT_READ, snapshot of a **writable** page, then SHADOW. The PROT_READ path is `SMASH_DEFERRED_RECLAIM=0` only | △ SmashCore has no data values; covered by `SmashShadowReclaim` |
| SmashCore Phase B = PROT_READ → verify → reclaim | classic: `reclaimShadowRange` (5224; PROT_READ, `shadowMatches` 5355, PROT_NONE 5380). uffd (default on 6.8+): `uffdReclaim` (4924) / `reclaimBatch` (4978): **UFFDIO_MOVE out → `reclaimVerify` (952, a test-hook wrapper of `shadowMatches` 2543) → drop, or restore via `restoreScratchLocked`** | △ new path; `SmashShadowReclaim` "uffd" |
| Allocator excludes compression states (README "The Bug") | `Span::classifySlotPage` (core/span.h:316): page state is a **preference only**; `takeSlot` (427) has no page lock | △ the May-2024 fix is gone; safety rests on the Phase B compare (`SmashShadowReclaim`, proven) |
| SmashCore fault handler = blocking page lock | `handleFault` (11457) → `handleFaultImpl` (11480) | ✔ (plus uffd SIGBUS cases and the fork gate) |
| `accessed_` / soft-dirty as "written since snapshot" | used **only** to discard (5302). The comment at 4132 ("writes after the snapshot reach accessed_ via the next write scan") is **false** in soft-dirty mode: `clearSoftDirty()` (6756) runs at tick end (8055), after Phase 2 | △ safe today; `_track_only_*_buggy` shows tracking alone is unsound in **both** modes |
| SmashRestoreRace: the restorer is the fault handler; readers only | restorers include prefetch (`prefetchPage` 4725), makeInert (7598) → `restoreCompressedLocked` (7568), `drainAllForShutdown` (9535), the waiter pin (`pinWaitIndex` 11236 → `settlePinnedLocked` 11421). Writers matter, not only readers | △ `SmashRestoreThirdParty` |
| SmashForkPause: NoForkDuringTick | `pauseForFork` (2170): **uncapped** `in_tick_` wait (2197) since #165 | ✔, but insufficient: `SmashForkRestore` |
| uffdPrepareFork (MISSING never reaches the child) | `uffdPrepareFork` (830): COMPRESSED and SHADOW checked under the page lock; every MOVE path checks `forkPending()` (605) under the lock | ✔ `SmashForkRestore` `_master_nomissing_fixed` |
| fork gate | `ForkGate` (util/fork_gate.h:47; `tryEnter` 68, `close` 80); closed first in `SmashHeap::lock()` (smash_heap.h:2216) on Linux. Blocking enter: `handleFault` (11464; skipped when the thread already holds the page lock, 11462), `pinWaitPage` (11231), detaches, `drainAllForShutdown` (9544). `tryEnter`: makeInert (7606), `pinWaitIndex` (11242) | ✔ `SmashForkRestore` "gate" (all listed, incl. drain and the skip); the bounded slot table and nested entries: `SmashForkGate` |
| deferred madvise sweeper | `sweepDeferredMadvise` (7161): tryLock, recheck COMPRESSED + pending, PROT_NONE, decommit | ✔ (argued; same per-page pattern as SmashCore DecProcess) |
| wait pins | checked under the page lock in `compressPage`, `escalateToDeepMonitoring` (3326), `armReadCheck` (1105), Phase B. `flushPhase3Run` (3418) mprotects after unlocking | ✔ for data (argued); #150 and the Phase 3 gap are EFAULT/hang, not corruption |
| #149 fast recompress of prefetched-untouched pages | `pf_mark_` only lowers floors in `phase2Range` (2931); reclaim still goes through `compressPage` + the Phase B compare | ✔ (argued); safe *because* of the compare |
| non-deferred give-up exits | `handBackSnapshotPage` (2133; called at 4009, 4052, 4184, 4240): protect RW, no copy-back | ✔ fixed by #167: `SmashNonDeferredFail` `_handback167_fixed` |
| uffd verify-mismatch error path | `restoreScratchLocked` (1013): MOVE back; rounds of COPY, `/proc/self/mem`, PROT_NONE + ZEROPAGE + pwrite + PROT_RW; abort | ✔ data never silently dropped; **residual window** in step 3 (gap 5): `SmashUffdMoveBack` "chain159" |
| #153 one-word page lock across fork (macOS Mach port token) | vm/page_state.h:147-191 (`fork_token_`, `noteForkPrepare`) | ✔ fixed: `SmashLockToken` `_record_forker_fixed` |
| large-block free path | `releaseCompressedPages` (12065) from core/large_alloc.h:304 `deallocate` (no lock the fork prepare takes before the store locks) | ✔ `SmashForkRestore` actor F (fork mid-free only leaks the block in the child) |
| SmashExternalRace / SmashFreePoolRace / SmashThreadCreate / SmashDeferredProtNone | unchanged code paths | ✔ |
| SmashStackBaseQuery: prime, then the app's `pthread_getattr_np` | `SmashHeap::threadInit` → `threadStackBase()` (Linux) before the trampoline runs app code; `computeThreadStackBase`'s `computing` guard; glibc `pthread_getattr_np` holds `thread->lock` across `realloc` | ✔ (threads created through alloc8's `pthread_create` interposer, and the main thread via the priority-201 constructor; a thread created any other way still resolves lazily) |
| SmashAltStackPin: pin new, register, unpin old | `sigaltstackPinned` (smash_heap.h) from both sigaltstack interposers; pins are `pinWaitPage` / `unpinWaitPage`; `releaseAltStackPins` in `threadCleanup` | ✔ (top 16 pages only; a thread that exits without `threadCleanup` keeps its pins: never compressed, no fault) |
| SmashSmallStackFault: alternate stack + `SA_ONSTACK` always, unless `SMASH_ALTSTACK=0` | `altStackWanted` / `installThreadAltStack` (vm/fault_handler.h:172, 190), `SA_ONSTACK` in both sigactions (781, 878), `SmashHeap::threadInit` (smash_heap.h:2530) | ✔ (threads created through alloc8's `pthread_create` interposer, and the main thread; an app `SS_DISABLE` is a residual: `_appdisable_residual_buggy`) |
| SmashHandlerMask: the mask a handler runs with (app sa_mask, smash's own handler, a chained app handler) | `sigaction` wrapper (linux_syscall_wrappers.cpp) / `smash_sigaction` (smash_heap.cpp, macOS); `handlerMask`, `enterChainedMask` (vm/fault_handler.h) | ✔ added with the fix (go-ycsb); see "Signal handler masks" below |
| raw madvise(DONTNEED) of an external uffd page smash holds (UFFD_EVENT_REMOVE) | "Discards smash does not see": `removeReaderLoop`, the gate, `zapPendingLocked` / `zapSettleLocked`, the post-MOVE `removedFlag` check, `refillExternalRange` | ✔ `SmashRawDiscard` (protocol as encoded there; see its section) |
| EAGAIN on an ext_uffd_ ioctl (an unread event): retry or give up | the `nested` test before the shared section in `uffdCopy`, `uffdMove`, `zeroFillObservedLocked` (`gateNested`) | ✔ `SmashGateRetry` (see its section) |
| freeing the twin scratch's frames (no REMOVE event) | `dropTwin` / `twinRegister` / `dropScratch` (reclaimBatch, uffdReclaim); the EINVAL re-register in `uffdMove` | ✔ `SmashTwinDrop` (see its section) |
| the REMOVE-event reader's lifetime (destruction, stop(), fork) | `removeReaderLoop` (the eventfd `rm_wake_fd_`, `rm_stop_`), `stopRemoveReader` from `~CompressorThread`, `resetForFork` | ✔ `SmashReaderLifetime` (see its section) |
| raw mremap / munmap of an external uffd page smash holds (UFFD_EVENT_REMAP / _UNMAP) | the remap note at `ext_uffd_`; the reader's re-key (`rekeyExternalRange`) and UNMAP drop; `extTarget` and the in-section `pageAddress` of `uffdCopy` / `uffdResolve` / `uffdMove` / `restoreScratchLocked`; the ext MOVE out into the twin scratch `ext_twin_`; `snapRead` (`vm::SnapGuard`); `vm::extChangeWait` in `ext::registerRange` / `ext::detachRange` | ✔ `SmashRawRemap` (protocol as encoded there; see its section) |
| SmashAllocSettle: refill settle, alloc hold, stale lanes | `settleRefillBatch` (smash_heap.cpp) from `ThreadCache::refill` → `settleAllocPage`; `ThreadCache::markCachedLanes` → `holdCachedRange` (`scanThreadCaches`, after `scanFutexWaiters` in the tick); the stale bit in `ThreadCache::allocate` / `deallocate` (core/thread_cache.h) and `settleStaleLane` from `refill` / `drain`; `allocHeld` in `phase1Range` (uses the hold), `phase2Range`, `compressPage` (after the CAS, fenced), `armReadCheck`, `escalateToDeepMonitoring`, `flushPhase3Run` (compressor_thread.h) | ✔ refill path proven (Lean, every floor, Phase 3 on or off); cache path TLC only, with the residual windows below |
| SmashAllocScan: the scan against the owner, step by step | `ThreadCache::markCachedLanes` (count load, OR, slot loads) against `allocate` / `deallocate` / `refill` / `drain` / `drainAll` / `reset` (core/thread_cache.h, smash_heap.cpp), every lane access atomic (`putSlot` / `putCount`) | ✔ TLC (2 blocks, weak and sc reads) and Lean (unbounded ticks, one tracked block) with untorn reads; a torn read violates; non-TAP age orders (`_notap_buggy`) and the default order's old re-check short cut (`_latch_buggy`) violate, both fixed (`Slab::coldFreeEnabled`, `Span::slotPageWarmForCache`) |
| SmashSigChain: the app's SIGSEGV/SIGBUS handler is chained to, never told smash's is the old one; re-entry from smash's own chained call takes the default action | `FaultHandler::appSigaction`, `AppDisposition`, `ChainScope` / `inChainCycle` (vm/fault_handler.h); the `sigaction` interposers (linux_syscall_wrappers.cpp, smash_heap.cpp); `ensureInstalled` / `takeBack` | ✔ `_fixed`, `_bypass_fixed`; Lean `fixed_safe`, `cb_noCycle` (signal(), sigset() and raw rt_sigaction bypass the interposer: breaker only) |

## Ranked gaps, and what covers them now

1. **Split restore by a third party** (lost writes). **Fixed**: #156 (macOS
   alias write), and #167 removed the remaining commit-then-copy fallbacks.
   `SmashRestoreThirdParty`: checked and proven. The `_split_*_buggy` and
   `_alias_fallback_buggy` configs model code that is **no longer shipped**;
   they are kept as historical counterexamples.
2. **Fork-child restore window** (lost child write, or a zero page in the
   child). **Fixed** by the fork gate, #165 (merged as 038f1049). The
   model's "gate" variant follows the merged ordering:
   - The gate closes before any smash lock is taken. On Linux that is
     before `pauseForFork` and the uffd scan; on macOS, `pauseForFork` runs
     first, in the atfork prepare.
   - Blocking enter is used by app-thread restores (fault and prefetch,
     `pinWaitPage`, detach) and by `drainAllForShutdown` (actor D).
   - `handleFault` **skips** the gate when the faulting thread already
     holds that page's lock (actor T's self-fault).
   - Compressor-thread fault restores are exempt and are drained by the
     uncapped tick wait.
   - makeInert and the waiter pin use `tryEnter`.

   Results:
   - **TLC**, fixed configs run WITHOUT `-deadlock`, stuttering allowed only
     after fork:
     - `_gate_{uffd,classic}_linux_fixed` and `_gate_classic_macos_fixed`
       (with D and the self-fault skip), and
       `_gate_classic_exempt_{linux,macos}_fixed`: exhaustive, no error, no
       deadlock.
     - Reachability probes confirm all of these occur: a self-fault while
       the gate is closed, D mid-restore, D waiting at the closed gate
       during the prepare, an exempt compressor restore while the forker
       waits, makeInert/pin bailing (Linux order), fork mid-free, and child
       reuse of a freed block.
   - **Buggy configs**, still violated:
     - `_gateNoSkip_classic_linux_deadlock_buggy`: the self-fault enters the
       gate, giving "Deadlock reached". The skip is **necessary**.
     - `_gateStrictWait_…_deadlock_buggy`: a compressor waits at the gate:
       deadlock.
     - `_gateCapped_…_buggy`: b1ecca3's 50 ms cap.
     - master, `_publishFirst_buggy`, buggyB / buggyScan.
   - **Lean:** `gate_safe` (propext) covers the gated restorer. The tick,
     `tryEnter`, the free path, the drain, the skip and deadlock freedom are
     TLC-only.
   - Nested entries other than the self-fault are argued: the outer section
     is already counted by the drain.
3. **Default deferred lifecycle with data** (unprotected snapshot +
   allocation on SHADOW pages). No bug. `SmashShadowReclaim` proves the
   Phase B compare makes it safe for **any** blob, and shows compare-first /
   tracking-only orderings lose writes.
4. **Non-deferred give-up write-back** (`SMASH_DEFERRED_RECLAIM=0`).
   **Fixed** by #167 (`handBackSnapshotPage`). `SmashNonDeferredFail`
   `_handback167_fixed` encodes the merged code: protect RW only; if the
   mprotect fails the page stays PROT_READ and a store faults and retries.
   Checked, and proven (`handback_safe`).
5. **uffd MOVE-back + COPY double failure.** **Fixed** by #159
   (`restoreScratchLocked`): it never drops the only copy, and aborts
   rather than zero-filling. `SmashUffdMoveBack` "chain159" encodes the
   merged chain exactly: MOVE back; then rounds of (1) `UFFDIO_COPY`,
   (2) `/proc/self/mem` (present pages only), (3) PROT_NONE → ZEROPAGE →
   pwrite → PROT_RW; abort after the last round.

   **Residual (found here):** in step 3 the code makes the page PROT_RW even
   when the ZEROPAGE succeeded and the pwrite failed
   (`if (vm::protectPages(RW)) { if (ok) break; }`, 1039-1042). For the rest
   of that round, unlocked app threads read the **zero page**, and their
   stores are overwritten if a later round succeeds (or the process aborts).
   - `_chain159_buggy`: NoDataLoss violated (13-state trace).
   - `_chain159fix_fixed`, which makes the page RW only once the data is in
     place: exhaustive pass.
   - Lean: `Chain159.fix_safe` and `Chain159.shipped_violates` (no axioms).
   - It needs three failures (MOVE-back, COPY, and the `/proc/self/mem`
     write). **Not fixed.**
6. **#153 macOS lock token in the fork child** (crash/hang). **Fixed** in
   #153 (c2b2f862, record-forker). `SmashLockToken` `_record_forker_fixed`:
   checked and proven.
7. **Not modeled (argued only)**:
   - ARM64 ordering of the unlocked bitmap read in `zeroFreeSlots` (2491)
     against an app store. It can only zero a slot in the blob; deferred
     mode's compare re-reads it one or more ticks later. Non-deferred without
     SYS_membarrier (macOS) has no later compare. Theoretical.
   - The syscall EFAULT retry semantics (agents/syscall-compat.md).
   - #152 routing memo and #154 thrash backoff: audited, they affect policy
     only, never protection, restore or pin ordering.
   - Liveness: at the time of the audit no cfg checked it (see "Liveness" for `SmashLiveness`). The gate configs check
     deadlock freedom (a safety property) only.
   - `makeResidentPageWritable`'s destructive remap fallback: **removed** by
     #167.

## Results (TLC 2026.12.03, `-workers 8`; Lean 4.36; re-run on master 1fe4dbe + this branch)

| cfg | expected | result | distinct states | depth | trace (states) |
|---|---|---|---|---|---|
| `SmashCore` | pass | No error (exhaustive) | 951058914 | 162 | - |
| `SmashCoreSym` | pass | No error (exhaustive) | 24804 | 34 | - |
| `SmashCoreSym_buggy` | violated | **SafetyInv is violated.** | 206 (at stop) | 8 | 6 |
| `SmashCore_buggy` | violated | **SafetyInv is violated.** | 1477074 (at stop) | 23 | 23 |
| `SmashDeferredProtNone_guarded_buggy` | violated | **NoProtNoneRead is violated.** | 6 (at stop) | 4 | 4 |
| `SmashDeferredProtNone_unconditional_fixed` | pass | No error (exhaustive) | 6 | 4 | - |
| `SmashExternalRace_locked_fixed` | pass | No error (exhaustive) | 7 | 5 | - |
| `SmashExternalRace_unlocked_buggy` | violated | **NoUnmappedRead is violated.** | 10 (at stop) | 5 | 5 |
| `SmashForkPause_checkthenset_buggy` | violated | **NoForkDuringTick is violated.** | 20 (at stop) | 8 | 7 |
| `SmashForkPause_setthencheck_fixed` | pass | No error (exhaustive) | 16 | 6 | - |
| `SmashForkRestore_buggyB_nomissing_buggy` | violated | **NoMissingLiveInChild is violated.** | 384 (at stop) | 15 | 13 |
| `SmashForkRestore_buggyScan_nomissing_buggy` | violated | **NoMissingLiveInChild is violated.** | 311 (at stop) | 12 | 10 |
| `SmashForkRestore_gateCapped_classic_exempt_buggy` | violated | **ChildCoherent is violated.** | 5349 (at stop) | 22 | 20 |
| `SmashForkRestore_gateNoSkip_classic_linux_deadlock_buggy` | violated | Error: Deadlock reached. | 461 | 17 | 10 |
| `SmashForkRestore_gateStrictWait_classic_linux_deadlock_buggy` | violated | Error: Deadlock reached. | 1931 | 15 | 12 |
| `SmashForkRestore_gate_classic_exempt_linux_fixed` | pass | No error (exhaustive) | 7285 | 36 | - |
| `SmashForkRestore_gate_classic_exempt_macos_fixed` | pass | No error (exhaustive) | 6793 | 36 | - |
| `SmashForkRestore_gate_classic_linux_fixed` | pass | No error (exhaustive) | 41417 | 42 | - |
| `SmashForkRestore_gate_classic_macos_fixed` | pass | No error (exhaustive) | 36303 | 42 | - |
| `SmashForkRestore_gate_uffd_linux_fixed` | pass | No error (exhaustive) | 45441 | 43 | - |
| `SmashForkRestore_master_classic_coherent_buggy` | violated | **ChildCoherent is violated.** | 487 (at stop) | 17 | 15 |
| `SmashForkRestore_master_coherent_buggy` | violated | **ChildCoherent is violated.** | 693 (at stop) | 19 | 17 |
| `SmashForkRestore_master_nomissing_fixed` | pass | No error (exhaustive) | 1137 | 32 | - |
| `SmashForkRestore_master_nozero_buggy` | violated | **ChildNoZero is violated.** | 963 (at stop) | 25 | 18 |
| `SmashForkRestore_publishFirst_buggy` | violated | **ChildCoherent is violated.** | 851 (at stop) | 19 | 17 |
| `SmashForkRestore_reconcile_fixed` | pass | No error (exhaustive) | 1023 | 31 | - |
| `SmashForkRestore_waitRestores_fixed` | pass | No error (exhaustive) | 845 | 31 | - |
| `SmashFreePoolRace_locked_fixed` | pass | No error (exhaustive) | 5 | 4 | - |
| `SmashFreePoolRace_unlocked_buggy` | violated | **NoCorrupt is violated.** | 7 (at stop) | 4 | 3 |
| `SmashLockToken_linux_fixed` | pass | No error (exhaustive) | 864 | 5 | - |
| `SmashLockToken_macos_NoFalseHeld_buggy` | violated | **NoFalseHeld is violated.** | 1303 (at stop) | 4 | 4 |
| `SmashLockToken_macos_NoStaleOwner_buggy` | violated | **NoStaleOwner is violated.** | 1276 (at stop) | 4 | 4 |
| `SmashLockToken_macos_buggy` | violated | **ForkerKeeps is violated.** | 1207 (at stop) | 4 | 4 |
| `SmashLockToken_record_forker_fixed` | pass | No error (exhaustive) | 2304 | 5 | - |
| `SmashLockToken_release_all_fixed` | pass | No error (exhaustive) | 1176 | 4 | - |
| `SmashNonDeferredFail_fixed` | pass | No error (exhaustive) | 1115 | 17 | - |
| `SmashNonDeferredFail_handback167_fixed` | pass | No error (exhaustive) | 909 | 15 | - |
| `SmashNonDeferredFail_writeback_buggy` | violated | **NoLostWrite is violated.** | 391 (at stop) | 10 | 9 |
| `SmashNonDeferredFail_writeback_stale_buggy` | violated | **AccessibleCoherent is violated.** | 301 (at stop) | 9 | 8 |
| `SmashNonDeferredFail_writeback_zeroslot_buggy` | violated | **NoZeroedNewSlot is violated.** | 430 (at stop) | 11 | 9 |
| `SmashRestoreRace_atomic` | pass | No error (exhaustive) | 684 | 22 | - |
| `SmashRestoreRace_procmem_fixed` | pass | No error (exhaustive) | 828 | 24 | - |
| `SmashRestoreRace_split_buggy` | violated | **NoStaleRead is violated.** | 178 (at stop) | 10 | 7 |
| `SmashRestoreThirdParty_alias_dropped_fixed` | pass | No error (exhaustive) | 720 | 16 | - |
| `SmashRestoreThirdParty_alias_fallback_buggy` | violated | **NoLostWrite is violated.** | 362 (at stop) | 10 | 7 |
| `SmashRestoreThirdParty_alias_kept_fixed` | pass | No error (exhaustive) | 555 | 16 | - |
| `SmashRestoreThirdParty_procmem_dropped_fixed` | pass | No error (exhaustive) | 555 | 16 | - |
| `SmashRestoreThirdParty_procmem_kept_fixed` | pass | No error (exhaustive) | 555 | 16 | - |
| `SmashRestoreThirdParty_split_dropped_buggy` | violated | **AccessibleCoherent is violated.** | 69 (at stop) | 6 | 5 |
| `SmashRestoreThirdParty_split_kept_buggy` | violated | **NoLostWrite is violated.** | 212 (at stop) | 9 | 8 |
| `SmashRestoreThirdParty_split_kept_stale_buggy` | violated | **NoStaleRead is violated.** | 305 (at stop) | 9 | 7 |
| `SmashRestoreThirdParty_swap_dropped_fixed` | pass | No error (exhaustive) | 555 | 16 | - |
| `SmashRestoreThirdParty_swap_kept_fixed` | pass | No error (exhaustive) | 555 | 16 | - |
| `SmashShadowReclaim_classic_cmp_first_buggy` | violated | **CoherenceInv is violated.** | 1290216 (at stop) | 22 | 21 |
| `SmashShadowReclaim_classic_cmp_first_lostread_buggy` | violated | **NoLostWrite is violated.** | 2712076 (at stop) | 28 | 26 |
| `SmashShadowReclaim_classic_softdirty` | pass | No error (exhaustive) | 7050053 | 58 | - |
| `SmashShadowReclaim_classic_wpscan` | pass | No error (exhaustive) | 6428433 | 58 | - |
| `SmashShadowReclaim_track_only_softdirty_buggy` | violated | **CoherenceInv is violated.** | 221530 (at stop) | 18 | 17 |
| `SmashShadowReclaim_track_only_softdirty_lostread_buggy` | violated | **NoLostWrite is violated.** | 610634 (at stop) | 24 | 22 |
| `SmashShadowReclaim_track_only_wpscan_buggy` | violated | **CoherenceInv is violated.** | 235105 (at stop) | 18 | 17 |
| `SmashShadowReclaim_track_only_wpscan_lostread_buggy` | violated | **NoLostWrite is violated.** | 546909 (at stop) | 24 | 22 |
| `SmashShadowReclaim_uffd_cmp_first_buggy` | violated | **CoherenceInv is violated.** | 481513 (at stop) | 23 | 21 |
| `SmashShadowReclaim_uffd_cmp_first_lostread_buggy` | violated | **NoLostWrite is violated.** | 1029608 (at stop) | 27 | 26 |
| `SmashShadowReclaim_uffd_softdirty` | pass | No error (exhaustive) | 5057238 | 57 | - |
| `SmashShadowReclaim_uffd_wpscan` | pass | No error (exhaustive) | 4899645 | 57 | - |
| `SmashThreadCreate` | violated | **SafetyInv is violated.** | 2581 (at stop) | 21 | 20 |
| `SmashThreadCreate_fixed` | pass | No error (exhaustive) | 36306 | 40 | - |
| `SmashUffdMoveBack_chain159_buggy` | violated | **NoDataLoss is violated.** | 381 (at stop) | 20 | 14 |
| `SmashUffdMoveBack_chain159fix_fixed` | pass | No error (exhaustive) | 524 | 25 | - |
| `SmashUffdMoveBack_master_buggy` | violated | **DataExists is violated.** | 93 (at stop) | 15 | 7 |
| `SmashUffdMoveBack_master_read_buggy` | violated | **NoDataLoss is violated.** | 114 (at stop) | 17 | 12 |
| `SmashUffdMoveBack_park_fixed` | pass | No error (exhaustive) | 115 | 15 | - |
| `SmashUffdMoveBack_retry_fixed` | pass | No error (exhaustive) | 111 | 15 | - |
| `SmashRawDiscard_blocksettle_buggy` | violated | Error: Deadlock reached. | 94349 | 18 | 15 |
| `SmashRawDiscard_fixed` | pass | No error (exhaustive) | 3552279 | 50 | - |
| `SmashRawDiscard_libc_fixed` | pass | No error (exhaustive) | 6881419 | 54 | - |
| `SmashRawDiscard_noeagain_fixed` | pass | No error (exhaustive) | 4218440 | 50 | - |
| `SmashRawDiscard_noexit_buggy` | violated | **NoLostWrite is violated.** | 67761 (at stop) | 27 | 26 |
| `SmashRawDiscard_nofix_buggy` | violated | **NoStaleRead is violated.** | 5433 (at stop) | 17 | 14 |
| `SmashRawDiscard_nogate_buggy` | violated | **NoStaleRead is violated.** | 24172 (at stop) | 19 | 17 |
| `SmashRawDiscard_nopostmove_buggy` | violated | **NoStaleRead is violated.** | 19127 (at stop) | 21 | 19 |
| `SmashRawDiscard_nozpend_buggy` | violated | **NoStaleRead is violated.** | 36954 (at stop) | 23 | 21 |
| `SmashRawDiscard_twoapps_fixed` | pass | No error (exhaustive) | 766293 | 43 | - |
| `SmashRawRemap_all_fixed` | pass | No error (exhaustive) | 1152712 | 45 | - |
| `SmashRawRemap_cachedaddr_buggy` | violated | **NoAbort is violated.** | 3817 (at stop) | 15 | 15 |
| `SmashRawRemap_commitcheck_buggy` | violated | **NoAbort is violated.** | 1887 (at stop) | 13 | 13 |
| `SmashRawRemap_dontneed_fixed` | pass | No error (exhaustive) | 353638 | 44 | - |
| `SmashRawRemap_fixed` | pass | No error (exhaustive) | 20802 | 35 | - |
| `SmashRawRemap_foreign_fixed` | pass | No error (exhaustive) | 63724 | 36 | - |
| `SmashRawRemap_memcpy_buggy` | violated | **NoSmashFault is violated.** | 60 (at stop) | 5 | 5 |
| `SmashRawRemap_noregwait_buggy` | violated | **NoStaleRegister is violated.** | 332 (at stop) | 7 | 7 |
| `SmashRawRemap_noremap_buggy` | violated | **NoLostData is violated.** | 506 (at stop) | 11 | 11 |
| `SmashRawRemap_notracklock_buggy` | violated | **NoStaleRegister is violated.** | 1628 (at stop) | 10 | 10 |
| `SmashRawRemap_nounmapev_buggy` | violated | **NoStaleRegister is violated.** | 198 (at stop) | 7 | 7 |
| `SmashRawRemap_scratchmove_buggy` | violated | **NoForeignTheft is violated.** | 991 (at stop) | 9 | 9 |
| `SmashRawRemap_strayungated_buggy` | violated | **NoStrayZero is violated.** | 3839 (at stop) | 15 | 15 |
| `SmashRawRemap_twinabort_buggy` | violated | **NoAbort is violated.** | 494 (at stop) | 9 | 9 |
| `SmashRawRemap_unmap_fixed` | pass | No error (exhaustive) | 33258 | 34 | - |

With 8 TLC workers the violated runs' stop counts and counterexample lengths vary slightly from run to run; the passes are exhaustive and deterministic.

Lean (`lean` 4.36; each file ends with `#print axioms` for its headline theorems):

| file | headline theorems | axioms |
|---|---|---|
| `SmashShadowReclaim.lean` | `uffd_safe`, `classic_safe` (any slot type σ, any values, any blob); `classicCmpFirst_violates`, `uffdCmpFirst_violates` | propext |
| `SmashRestoreThirdParty.lean` | `procmem_safe` (= #156 alias, Linux procmem), `swap_safe`; `split_violates` | propext / none |
| `SmashNonDeferredFail.lean` | `handback_safe` (the merged #167 `handBackSnapshotPage`), `fixed_safe` (any σ); `writeback_violates` | propext / none |
| `SmashForkRestore.lean` | `gate_safe` (the shipped fork gate), `reconcile_safe`, `waitRestores_safe`; `master_violates_stale`, `master_violates_zero`, `publishFirst_violates` (gated restorer only; the free path and the exempt compressor restore are TLC-only) | propext |
| `SmashUffdMoveBack.lean` | `retry_safe`, `park_safe`, `Chain159.fix_safe` (#159's chain with RW only once the data is in place); `master_violates`, `master_m6_no_data`, `Chain159.shipped_violates` (the merged chain exposes the zero page) | propext / none |
| `SmashRawDiscard.lean` | `reachable_safe` (the gated REMOVE-event protocol; any number of stores, sequential discards and compress cycles); `nofix_stale`, `nozpend_stale`, `nopostmove_stale` | propext / none |
| `SmashRawRemap.lean` | `reachable_safe` (the remap / unmap protocol with a mapping appearing at A, raw or through the libc wrapper; any number of stores and compress cycles); `scratchmove_theft`, `noregwait_stale`, `twinabort_abort` | propext / none |
| `SmashLockToken.lean` | `fixed_safe` (record_forker, release_all given its premise, linux; any thread/page type, injective nonzero tokens); `macos_violates` | propext / none |
| existing 8 files | unchanged statements | propext / none (SmashRestoreRace previously also used Classical.choice + Quot.sound via `simp` over `Int` `!=`; now `decide`) |

No `sorry` anywhere. All 14 files check with zero errors.

TLC bounds: SmashShadowReclaim Slots={s1,s2}, Vals={0,1}, 2 app threads, MaxOps=3, MaxComp=3 ticks;
SmashRestoreThirdParty MaxCycles=3, MaxOwnerOps=4, 2 restorers; SmashNonDeferredFail Slots={s1,s2}, Vals={1,2}, MaxOps=4, MaxComp=2;
SmashForkRestore one page, MaxW=2, MaxCW=1, MaxComp=2, MaxFault=2, MaxTick=2, uffd and classic modes, Linux and macOS prepare orderings, with the shutdown drain (D) and the self-fault gate skip in the shipped-gate configs; SmashUffdMoveBack MaxFail=2, MaxW=2, MaxComp=2 (chain159: MaxFail=4, MaxRound=2);
SmashLockToken 3 threads, 2 pages, Tokens {1,2,3,4}, one fork. `*_lostread_buggy` cfgs check only NoLostWrite, so the trace ends at the app's stale read of its own lost write
(the plain `_buggy` cfgs stop earlier, at the CoherenceInv precursor: the blob disagrees with the data).
Violated runs report the distinct states at the point TLC stopped; the trace length is TLC's shortest (BFS) counterexample.

`SmashCore.cfg` (2 pages, 2 app threads, 2 compressors, ColdThreshold=1, MaxReleases=1) is **exhausted**: No error, 951,058,914 distinct states (7.19 G generated), depth 162, 31 min on 40 workers (x86-64 test host, TLC 2026.12.03). `SmashCore_buggy` there: SafetyInv violated, 23-state trace.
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

## Lazy resolution of the Linux wrappers (SmashLazyResolve)

`SMASH_LAZY_RESOLVE` resolves a wrapper's real libc function with dlsym on first use; a recursion guard skips resolution when dlsym re-enters a wrapper on the same thread, and the skipped call fails (ENOSYS). The guard was one process-wide flag, so a second thread's first call to a different wrapper failed while the first thread resolved (the nightly's `test_log_sinks`; `tests/lazy_resolve_race_test.cpp`: 92-95 of 200 processes on 0f48463). It is now thread-local.

- `SmashLazyResolve_global_buggy.cfg`: NoSpuriousFail violated (8 states).
- `SmashLazyResolve_perthread_fixed.cfg`: no error (9 states).
- `SmashLazyResolve.lean`: `reachable_safe` (per-thread guard: no top-level call fails, any interleaving of the two threads) and `buggy_fails` (global guard: a failure is reachable); axioms: propext.

## Turning uffd mode on under running app threads (SmashUffdPublish)

`CompressorThread::uffdInit` registers the arena with smash's userfaultfd, publishes the fd (`vm::g_uffd_fd`), then zero-fills the MISSING pages committed so far: in a registered range a MISSING page fails every kernel-mode access with EFAULT. It runs in libsmash's constructor, and app threads can already be running then (ld.so runs the executable's DT_NEEDED libraries' constructors before an LD_PRELOADed library's; one that starts a thread, as OpenBLAS does, allocates during uffdInit: 50 of 50 runs). Actors: uffdInit (then a tick that registers an external page and zero-fills its holes), a fresh commit (`ensureCommitted`), a drop (`decommitPages` + `uffdZeroFill`), the madvise wrapper on a tracked external page, and the kernel's lazy reclaim of a MADV_FREE'd page. `SB = TRUE` models store buffering (x86-TSO and arm64): a thread's stores to the fd, the bump pointer and a dropped PTE can become visible after its own later loads; a fence, a lock acquire and a lock release drain them. Invariant `NoStrayMissing`: once everything is done, no registered page is MISSING or lazily freed.

| cfg | MadvFix | PubLock | Fences | SB | TLC (`-deadlock`) |
|---|---|---|---|---|---|
| `_master_buggy` | no | no | no | yes | NoStrayMissing violated (19-state trace) |
| `_master_sc_buggy` | no | no | no | no | violated (17-state trace): MADV_FREE before the publication, region registered, page reclaimed |
| `_madvfix_sc_fixed` | yes | no | no | no | no error (1984 states): master's commit and drop paths are correct when the accesses interleave |
| `_madvfix_sb_buggy` | yes | no | no | yes | violated (19-state trace): commit or drop misses under store buffering |
| `_nolock_sb_buggy` | yes | no | yes | yes | violated (20-state trace): fences alone leave the commit's bump store vs its fd load |
| `_nofence_sb_buggy` | yes | yes | no | yes | violated (20-state trace): the lock alone leaves the drop |
| `_fixed` | yes | yes | yes | yes | no error (2008 states, depth 21) |

Every row: `bash model/run_all.sh` (TLC 4 workers, the x86-64 test host). Violated runs stop at the first counterexample; the trace is TLC's shortest.

`SmashUffdPublish.lean` (sequential consistency, which the fences and `commit_lock_` provide for these accesses): any index type of pages, each a commit, a drop or an external page, and any interleaving. `reachable_safe`: with the fix, every reachable state in which all actors are done has every registered page mapped. `master_violates`: the master madvise wrapper reaches a final state with a registered page MISSING. Axioms: propext only.

Regression test: `tests/uffd_publish_race_test.cpp` (`test_uffd_publish_race_madvise{,_large_only}`): 16 of 16 pages EFAULT on master, all pass with the fix.

## The syscall guard's touch of freed pages (SmashGuardEmpty)

Before a syscall the guard (src/sysguard) pins every smash page of the ranges it derives from the call's description and write-touches each page its `settled` hook does not call settled (an atomic OR of 0), so a reclaimed page is restored in user mode before the kernel gets to it. The ranges over-approximate: `write()` has 30 merged variant descriptions and the guard applies them all, so the 28-byte ALSA sequencer event in one of them reads a length (bytes 16..19) and a pointer (20..27) out of ordinary write() data. `settled` was "state = ACTIVE", so freed (EMPTY) pages in such a range were touched, and each touch turned the zero page into a private frame that the allocator believes it released (it decommitted the page) and that the compressor never visits (it skips EMPTY pages). On clangd this was the run-to-run `data_empty` (0.6-2.6 GB). Fix: `settled` = ACTIVE or EMPTY (src/smash_heap.h).

Actors: the guard (pin with settle, check, touch, then the kernel accesses the caller's own page b, then unpin; both page orders), another thread that allocates, writes and frees page f (which the guard's range covers by over-reach), the allocator's decommit of a freed page, and the compressor (any unpinned ACTIVE page). f starts decommitted, freed while compressed (still inaccessible), freed with its frame, or in use; b starts accessible or compressed. Invariants: `KernelSafe` (the kernel never meets an inaccessible page of the caller's buffer), `NoHiddenFrame` (no frame on a page the allocator believes released), `HiddenOnlyAfterSettleFail`.

| cfg | settled | settle may fail | TLC (deadlock checking on, local, 4 workers) |
|---|---|---|---|
| `_master_buggy` | ACTIVE | no | NoHiddenFrame violated (6-state trace: pins, check, touch of decommitted f) |
| `_fixed` | ACTIVE or EMPTY | no | no error (198 distinct states, depth 14) |
| `_settlefail_fixed` | ACTIVE or EMPTY | yes | no error (810 distinct states, depth 16) for KernelSafe and HiddenOnlyAfterSettleFail |
| `_notouch_buggy` | always | yes | KernelSafe violated (10-state trace): a page whose settle failed stays compressed |

What the fix leaves: with settle failures (VMA cap), a page that is COMPRESSED when checked, then freed and decommitted before the touch, still gets a frame (`NoHiddenFrame` fails for `_settlefail_fixed`; 8-state trace: check, free, decommit, touch). One page per occurrence, and it needs a failed settle; closing it would mean touching under the page lock with a re-check of the state, inside src/sysguard.

`SmashGuardEmpty.lean`: any index type of pages, any guard page list, any interleaving of other threads, allocator and compressor steps. `reachable_safe`: with the fix and settles that do not fail, every reachable state has no hidden frame and the kernel never met an inaccessible caller page. `master_hidden_frame`: the master hook reaches a hidden frame (one free decommitted page: pin, check, touch). Axioms: propext only.

Not modeled: a caller page that is ACTIVE but inaccessible (a recycled uffd page never touched since); the touch decision for it is ACTIVE = settled both before and after this fix.

Regression test: `tests/guard_empty_touch_test.cpp` (`test_guard_empty_touch{,_large_only,_classic}`): master makes 16384 of 16384 freed pages resident (+64 MiB RSS) in all three; the fix none.

## Which syscall variants apply to an fd (SmashFdClass)

syzkaller describes `write()` 31 ways; 28 are device-specific (ALSA sequencer, RDMA uverbs, uhid, vhost-net) and read pointers out of the data being written. The guard merged them all and applied them to every fd, so an ordinary `write()` whose data held a pointer-shaped word pinned and restored the range that word named (clangd: 1.4M pages per run). Now each variant applies only to fds whose fstat file type (and, for a socket, SO_DOMAIN) its fd kind can have (tools/sysguard/gen_table.py derives the kind's signature from its constructors). The guard classifies the fd at the call, lazily: only when a conditional variant would pin a smash page nothing else pinned.

Actors: one fd number bound to a file, a device or nothing; the app rebinds it through smash's wrappers (seen) or through calls smash does not interpose (glibc's `__close` / `__open` inside fclose / fopen: unseen); one write() through the guard (start, decide, the kernel's fd lookup and access). Invariants: `NoUnderPin` (the kernel never acts on a device without the device variant), `NoGarbagePin` (a plain file never gets it).

| cfg | Mode | another thread rebinds during the call | TLC (local, 4 workers, deadlock checking on) |
|---|---|---|---|
| `_merged_buggy` | master: every variant on every fd | no | NoGarbagePin violated (4-state trace) |
| `_cache_buggy` | per-fd cache, invalidated by seen close / open | no | NoUnderPin violated (8 states: write to a file caches "file", unseen rebinding to a device, write) |
| `_percall_fixed` | fstat at every call (the fix) | no | no error (12 distinct states) |
| `_percall_race_buggy` | fstat at every call | yes | NoUnderPin violated (5 states: rebinding between the guard's fstat and the kernel's fd lookup) |

The last row is the one way left to under-pin: the program closes and reopens, or dup2s onto, the number another of its threads is writing to at that moment, so that write lands on an object the writer did not name. That is why there is no per-fd cache: glibc's own close and open are not interposed, so no cache invalidation can be complete.

`SmashFdClass.lean`: `percall_safe` (every reachable state of the fix, no rebinding during a call: never under-pins, never applies the device variant to a file; an inductive invariant checked over all 216 states by `decide`), and the three counterexamples `merged_garbage`, `cache_underpin`, `percall_race_underpin` as explicit traces. Axioms: propext only.

## How the guard touches a page whose settle failed (SmashGuardTouch)

Closes the window SmashGuardEmpty left (`_settlefail_fixed`): a pinned page whose settle failed (VMA cap) is checked unsettled, then freed and decommitted, then write-touched, and the zero page becomes a private frame the allocator believes released. The guard now reads the page first (src/sysguard/sysguard.cpp, `Guard::pinPage`): an inaccessible page (PROT_NONE or uffd MISSING) faults and smash's handler restores it (COMPRESSED: plain RW, ACTIVE) or declines it (EMPTY); a decommitted page reads the zero page and gets no frame. It then checks again and write-touches only a page that is still unsettled, which is a PROT_READ page (MONITOR: ACTIVE_MONITORING or COMPRESSED_SHADOW) whose settle failed: a read does not fault on it.

**The residual window, closed.** After the second check, the guard no longer writes a page that is still unsettled. `Hooks::resettle` (`CompressorThread::resettlePinnedPage`) decides and settles in one step under the page lock: it leaves a page that is EMPTY by then (freed meanwhile) alone, and settles any other (mprotect RW / restore); nothing is written. The free path's release hook takes the same lock for every non-ACTIVE page, so the page is either freed or not for the whole step. A settle that fails again is retried with a yield, as the fault handler retried the old write (it re-faulted until mprotect succeeded).

**What the window cost** (before the fix; from the code):
- One private, zero-filled 4 KiB frame per occurrence, on a page that is EMPTY and believed decommitted. It counts in RSS (`data_empty`) until the allocator hands the page out again; the compressor skips EMPTY pages.
- Only where decommit leaves the page writable or zero-paged:
  - VmRegion's decommit (`commitPages`, i.e. PROT_RW, then `MADV_DONTNEED`);
  - a slab span in uffd mode (`MADV_DONTNEED`, then the MISSING fault is zero-paged).
  A slab span in classic mode keeps PROT_READ: the write faults, the handler declines the EMPTY page, and nothing changes.
- Nothing worse:
  - **No EFAULT.** The page is free, so no correct syscall makes the kernel access it; the caller's own buffer cannot be freed during the call.
  - **No lost store.** The touch is an atomic OR of 0. A page handed to another thread meanwhile keeps every store.
  - **No stale data.** The frame is a copy of the zero page, and that page reads zero after decommit anyway.
  - **No stale state.** The page stays EMPTY; the handler declines EMPTY.
- It needs three things together: a settle that failed (`vm.max_map_count`) on a PROT_READ page, that page lying in an over-approximated range, and a free plus decommit between the guard's second check and its write (adjacent steps in `Guard::pinPage`).

The model extends SmashGuardEmpty with the PROT_READ state, separate read / write accessibility, and both decommit paths (VmRegion: PROT_RW and `MADV_DONTNEED`; a slab span: `MADV_DONTNEED` only). `settled` is ACTIVE or EMPTY (#189); the kernel WRITES the caller's page b.

| cfg | Mode | PROT_READ pages | TLC (local, 4 workers, deadlock checking on) |
|---|---|---|---|
| `_checkwrite_buggy` | #189: check, write | no | NoHiddenFrame violated (8 states: settle fails on compressed f, check, free, decommit, write) |
| `_readfirst_fixed` | #190: read, check, write | no | no error (1084 distinct states) for KernelSafe and NoHiddenFrame |
| `_readfirst_monitor_fixed` | #190 | yes | no error (4044 distinct states) for KernelSafe and HiddenOnlyAfterReadOnlySettleFail |
| `_readfirst_monitor_residual_buggy` | #190 | yes | NoHiddenFrame violated (10 states: settle fails on PROT_READ f, read, check, free, decommit, write) |
| `_resettle_fixed` | the fix: read, check, settle under the lock | yes | no error (3996 distinct states) for KernelSafe and NoHiddenFrame |
| `_readonly_buggy` | read only | yes | KernelSafe violated (10 states): a PROT_READ buffer page whose settle failed must be made writable |

`SmashGuardTouch.lean` models one page: the guard's whole protocol in each mode, plus any interleaving of allocation, owner writes (faulting back), free, both decommits, and compression or a PROT_READ arm while the page is unpinned.
- `resettle_safe`: the fix, with PROT_READ pages and settle failures, never leaves a hidden frame. The inductive invariant is checked over all 1408 states by case split and `decide`.
- `readfirst_safe`: #190 without PROT_READ pages, the same.
- `readfirst_monitor_hidden_frame`: #190 with PROT_READ pages reaches a hidden frame (explicit trace).
- `checkwrite_hidden_frame`: #189's order reaches one.
- Axioms: `propext` only. Checked with `~/.elan/bin/lean`, Lean 4.36.

Regression test: `tests/guard_settle_retry_test.cpp`, `test_guard_settle_retry_{window,own_buffer}{,_large_only,_classic}`. The window is made deterministic with libsmash_testhooks:
- `smash_test_arm_readonly` arms the page PROT_READ;
- `smash_test_fail_resident(1)` fails the guard's settle;
- the `guard_window_cb` hook in the `settled` hook frees the 64 MiB block right after the guard's second check and waits until the page is decommitted.

| test | master (a371dab5) + the test hooks only | the fix |
|---|---|---|
| `window` (full, large-only, classic) | FAIL: private frame 1 | PASS: 0 |
| `own_buffer` (the caller's own PROT_READ page, settle failing; `read` from `/dev/zero` into it) | PASS | PASS (no EFAULT) |
| `window_write_touch` (`SMASH_SYSGUARD_RESETTLE=0`, the old write; must find the frame) | n/a | PASS (frame 1) |

## Signal handler masks vs. compressed pages (SmashHandlerMask)

A synchronous fault on a thread that has SIGSEGV/SIGBUS blocked cannot be handled: the kernel forces the default action and kills the process. smash already strips the fault signals from `sigprocmask` / `pthread_sigmask`, but the kernel also adds a handler's `sa_mask` to the thread mask while the handler runs (and the signal itself, unless `SA_NODEFER`). Found with go-ycsb (Go + SQLite through cgo): Go installs every handler through `_cgo_sigaction` -> `sigaction` with `sa_mask` = all signals, and its SIGURG preemption handler reads the M struct in the (externally tracked) Go heap.
- uffd: SIGBUS while blocked, exit 135 (core: SIGBUS BUS_ADRERR at a Go heap address).
- classic (`SMASH_EXT_UFFD=0`): 2 of 3 runs rc=139. The core has SIGURG nested inside smash's own SIGSEGV handler (`restorePageContents` -> `Spinlock::lockSlow`): smash's handler ran with an empty `sa_mask` and `SA_NODEFER`, and Go's handler then touched a PROT_NONE M struct.

The fix has three parts, each a flag of the model:
- `SigactionFix`: the `sigaction` wrapper (Linux, exported through the version script) / `smash_sigaction` (macOS interposer) removes SIGSEGV/SIGBUS from an application's `sa_mask`. `SMASH_SIGACTION_MASK=0` turns it off (negative tests). `signal()`, `sigset()` and `bsd_signal()` need no wrapper: measured, they do not call through an interposed `sigaction` (glibc 2.34; macOS 26), and they install `{sig}` or `{}`.
- `FaultMaskFix`: smash's own handler runs with every asynchronous signal blocked (`handlerMask`: full set minus SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGABRT, SIGSYS and glibc's 32/33). `SMASH_FAULT_MASK=0` restores the empty mask.
- `ChainMask`: before calling a chained application handler, the mask is set to the kernel's (`uc_sigmask | old->sa_mask`) minus SIGSEGV/SIGBUS (`enterChainedMask`), so an application handler that leaves by `longjmp` does not leave every signal blocked.

`SmashHandlerMask.tla`: one application thread (masks are per thread), pages `{p1, p2}`, the compressor reclaims any page whose lock is free, SIGSEGV/SIGBUS are one signal `SEGV`, every asynchronous signal is `URG` (at most `MaxURG` sent). The thread's handler frames are a stack: the app's URG handler, smash's handler for a page (`lock`, then `restore`: lock held, page still PROT_NONE, the gap the test hook widens), smash chaining a foreign fault, the app's SIGSEGV handler (returns or longjmps). Invariants: `Alive` (no fault with SEGV blocked), `NoSelfDeadlock` (smash never waits for a page lock its own thread holds), `NoAsyncInsideRestore` (no URG handler above a smash frame that takes or holds a page lock; what the test's `nested` subtest checks), `ChainedAsKernel`.

| cfg | flags (sigaction / fault mask / chain mask) | TLC (macOS, 4 workers, deadlock checking on) |
|---|---|---|
| `_samask_buggy` | off / on / on | `Alive` violated (73 distinct states at stop, 4-state trace: compress, send URG, deliver with Go's full mask, fault) |
| `_master_buggy` | off / off / off (master 8b7c7371) | `Alive` violated (58 at stop, 4-state trace) |
| `_nested_buggy` | on / off / off | `NoSelfDeadlock` violated (466 at stop, 8-state trace: fault on p1, lock, URG delivered in the restore gap, its handler touches the half-restored p1, smash spins on its own lock) |
| `_nested_inside_buggy` | on / off / off | `NoAsyncInsideRestore` violated (126 at stop, 5-state trace) |
| `_nochain_buggy` | on / on / off | `ChainedAsKernel` violated (74 at stop, 3-state trace: the chained handler runs with URG blocked) |
| `_fixed` | on / on / on, Go's `sa_mask` | no error, 400 distinct states, depth 14 |
| `_nodefer_fixed` | on / on / on, `SA_NODEFER` with `sa_mask` = {SEGV} (handlers nest), app SIGSEGV handler with a full mask, `MaxURG` = 3 | no error, 896 distinct states, depth 18 |

`SmashHandlerMask.lean`: any page type, any number of signals, unbounded handler nesting, and every application choice (`sa_mask` with or without SEGV/URG, `SA_NODEFER` or not, any SIGSEGV handler mask).
- `fixed_safe`: with all three parts of the fix, every reachable state is alive, never self-deadlocked, and satisfies `NoAsyncInsideRestore`. Inductive invariant: smash's frame is only ever the innermost one, URG is blocked while it runs, a held page lock belongs to it, and no saved mask has SEGV.
- `chain_entry_kernel`: a chained handler starts with the kernel's mask minus SEGV.
- Witnesses: `samask_dies`, `master_nested_dies` (URG inside smash's restore, then a fault with SEGV blocked: the classic core), `nested_hangs`, `nested_inside`, `nochain_mask`.
- Axioms: `fixed_safe` and `chain_entry_kernel` use `propext`; the witnesses use none. Checked with `~/.elan/bin/lean` (Lean 4.37.1).

Not modeled: the temporary masks of `sigsuspend` / `ppoll` / `pselect` / `epoll_pwait` (a handler delivered during the call runs with that mask plus its `sa_mask`; a mask with SIGSEGV in it would kill a handler that touches a compressed page; not wrapped, not observed). Raw `rt_sigprocmask` / `rt_sigaction` syscalls (Go's runtime blocks signals with the raw syscall in some paths, e.g. `needm`) bypass every wrapper. Both are hypotheses, not observed failures.

Regression test: `tests/handler_mask_fault_test.cpp` (subtests `samask`: a full-`sa_mask` handler, `SA_NODEFER` with `{SIGSEGV, SIGBUS}`, `signal()` (its mask is checked to have no fault signal); `nested`: the testhooks restore-gap callback raises SIGUSR2 inside smash's restore, whose handler (full `sa_mask`) reads another compressed region). A watchdog fails a hang at 150 s (on macOS a fault with SIGSEGV blocked spins instead of killing).

## Raw discards smash does not see (SmashRawDiscard)

smash compresses cold pages of external mappings (app memory from libc mmap). In uffd mode a reclaim MOVEs the frame out: the page is MISSING and its blob holds the contents; the next access faults and smash restores the blob with UFFDIO_COPY. smash's libc madvise interposer drops the blob before a DONTNEED. A raw madvise(MADV_DONTNEED) syscall, which the Go runtime's scavenger issues, bypasses the interposer. The kernel's zap of a MISSING page is a no-op, so the next access restored the OLD contents where the kernel guarantees zeros. Go 1.26 assumes such memory is zero, and the result was heap corruption. A C test that raw-DONTNEEDs 128 compressed pages reads old data in all 128 on master.

The fix registers external uffd pages on a second userfaultfd with UFFD_FEATURE_EVENT_REMOVE. The kernel then queues a REMOVE event and blocks the madvise until a reader thread read()s it. The madvise is released at the read, before the reader has processed the message; it then zaps and returns. Kernel facts the model uses (Linux 6.12, madvise_dontneed_free / userfaultfd_remove):
- (a) mmap_changing++, the event is queued, the madvise blocks; (b) the reader's read() releases it; (c) it wakes, mmap_changing--; (d) it zaps (a present frame is freed, a none PTE is untouched); (e) it returns.
- While mmap_changing > 0, UFFDIO_COPY / ZEROPAGE / MOVE with an ext-ctx destination return EAGAIN.
- The zap and a MOVE out of the page are atomic with respect to each other (PTE lock).
- Nothing between (c) and (d) is visible to userspace.

The protocol (`fixed`):
- **Gate.** A writer-preferring rwlock. Every smash effect on an ext page runs in a SHARED section together with its flag check and its custody transition (custody: COMPRESSED, SHADOW, or a reclaim MOVEd out but not committed). The effects are a restore's COPY or ZEROPAGE, prefetch, reclaim MOVE-out, the verify-mismatch MOVE-back and the compressor's self-fault zero-fill. On EAGAIN the section leaves the gate and re-checks. Locks are always taken page lock, then gate.
- **Reader.** It takes the gate EXCLUSIVE and read()s. Every tracked page in the range gets zpend_ ("the zap may still come"); a custody page also gets removed_. It releases the gate, then settles flagged custody pages to zero under each page lock, taken with **tryLock** (a busy page is skipped).
- **Restore.** removed_ set: zero instead (ACTIVE, left MISSING) and clear it. Otherwise COPY the blob.
- **Reclaim.** zpend_ set: no MOVE. Post-MOVE, removed_ set: drop the frame (ACTIVE + MISSING) and clear. Otherwise commit COMPRESSED, or MOVE the frame back on a mismatch.
- **zpend_** is cleared only by an observation of the PTE as none, inside one gated section with the clear: a missing fault's zero-fill, the compressor's mincore() == 0 on a page it would snapshot (resident with zpend_ set: skip it), or a libc refill ZEROPAGE that succeeds.
- **Custody exit** without a settle (MOVE refused with ENOENT, shadow discard, libc kPurge detach) clears removed_. If the frame is still present, it sets zpend_ instead.

The model (`SmashRawDiscard.tla`) has one page and these actors: app threads (load / store / fault), one prefetch restorer, the compressor, the reader, raw discards and libc discards (detach, syscall, refill). Each gated section is two steps (check and effect); an EAGAIN retry waits for mmap_changing = 0, so a stuck retry shows up as a TLC deadlock rather than a livelock. Ghost spec: `allowed` is the set of values a load may return. A store sets it to {v}, plus 0 while a discard is in flight. A discard's begin adds 0; its return removes every version stored before it began. A discard linearizes anywhere in [call, return].
- `NoStaleRead`: no load returns a nonzero version stored before a returned discard began.
- `NoLostWrite`: every other load returns an allowed value (a store after a discard returned is never lost).
- Deadlock checking is on; only the final state stutters. This covers the gate (NoGateDeadlock).

Bounds: MaxW = 2, MaxR = 2, MaxComp = 2.

| cfg | variant | actors | result |
|---|---|---|---|
| `_fixed` | the protocol | 1 app, 2 raw discards, prefetch | no error, 3552279 distinct states, depth 50 |
| `_twoapps_fixed` | the protocol | 2 apps, 1 raw, prefetch | no error, 766293 states, depth 43 |
| `_libc_fixed` | the protocol | 1 app, 1 raw + 1 libc, prefetch | no error, 6881419 states, depth 54 |
| `_noeagain_fixed` | no ioctl ever returns EAGAIN | as `_fixed` | no error, 4218440 states, depth 50 |
| `_nofix_buggy` | master: no events | 1 app, 1 raw, prefetch | NoStaleRead violated (14-state trace: store, compress, discard, the zap is a no-op, restore) |
| `_nozpend_buggy` | no zpend_ (W2) | 1 app, 1 raw | NoStaleRead violated (21 states: the reader reads with the page ACTIVE, the compressor snapshots and MOVEs it out between (c) and (d), the zap is a no-op, the blob is restored) |
| `_nogate_buggy` | flag check outside the gate | 1 app, 1 raw, prefetch | NoStaleRead violated (17 states) |
| `_nopostmove_buggy` | post-MOVE ignores removed_ | 1 app, 1 raw | NoStaleRead violated (19 states: a pre-discard frame MOVEd back after the zap) |
| `_noexit_buggy` | custody exits keep removed_ | 1 app, 1 raw | NoLostWrite violated (26 states: the stale flag lands on a later custody, whose settle or post-MOVE drop discards a store made after the madvise returned) |
| `_blocksettle_buggy` | the reader's settle waits for the page lock | 1 app, 2 raw | Deadlock reached (15 states: an app thread holds the page lock and retries a ZEROPAGE that EAGAINs on the second, unread event; the reader blocks on that lock before it can read that event) |

Every row: `TMPDIR=<scratch> ONLY=SmashRawDiscard bash model/run_all.sh <tla2tools.jar> <logdir> 8` (TLC 2026.12.03, 8 workers). Violated runs stop at the first counterexample; the trace is TLC's shortest.

Findings:
- The first protocol checked flags before the effect, with no gate and no zpend_. TLC found three holes in it:
  - a verify-mismatch MOVE-back of the pre-discard frame after the zap;
  - a restore whose load of rm_started_ preceded the reader's increment (prefetch: tryLock, load, then read / zap / return, then check and COPY);
  - a reader stalled between read() and its flag store, so that its late flag zeroed a store made after the madvise returned.

  The gated redesign also closes W2, which those traces did not show.
- The redesign as first proposed had two more holes. `_noexit_buggy`: removed_ outlived custody (MOVE refused, then a re-snapshot and a store after the return, then the settle dropped the frame). `_blocksettle_buggy`: the deadlock described in the table. Both are fixed in `fixed`: the custody-exit handoff and the tryLock settle.
- `_noeagain_fixed` passes, so with the gate, EAGAIN is not needed for these safety properties; the retry only costs time. It is not redundant for liveness reasoning: `_blocksettle_buggy` deadlocks only because of it.

Modeling choices: MOVE-out is issued on the scratch's ctx and does not EAGAIN. "Zero instead" for a flagged COMPRESSED page uses no ioctl. The libc refill ZEROPAGEs the page only if it is ACTIVE and MISSING. The reader's read() takes every queued event. Sequentially consistent memory.

`SmashRawDiscard.lean` abstracts values to their class in the spec: z (zero), c (the current value), o (stored before a discard began, no longer current), n (overwritten after the last begin). Tags are retagged when the spec's current value moves.
- The model has one page and one discard in flight at a time, with any number in sequence. It allows any number of stores, compress cycles (snapshot, mincore-clear snapshot, shadow discard, MOVE, refused MOVE, commit, MOVE back, drop), restores, reader settles and libc detaches, in any interleaving. Gated sections are atomic steps, and no ioctl fails, so the result does not depend on EAGAIN.
- `reachable_safe` is an inductive invariant `Inv` with 15 clauses. It shows that every load returns the current value, or zero while zero is allowed.
- `nofix_stale`, `nozpend_stale` and `nopostmove_stale` are concrete traces to a load of an `o` value.
- Axioms: `reachable_safe` uses propext only; the three witnesses use none. Checked with `~/.elan/bin/lean` (Lean 4.36). Every match is exhaustive, because a wildcard arm elaborates through Classical.choice.
- Overlapping discards, the two-step sections, EAGAIN and the deadlock checks are TLC-only.

## The REMOVE-event reader's lifetime (SmashReaderLifetime)

The reader (`removeReaderLoop`, above) loops: build the pollfd from the object's fields, ppoll, check `rm_stop_`, read the event (this releases the madvise that queued it), handle it. Every step reads the `CompressorThread`. Before the fix it was a detached thread that nothing stopped. The process's heap object is never destroyed, but `test_stop_no_drain` destroys the `CompressorThread` it owns, and the reader went on reading the freed object. CI's TSan job reported it: a read of `ext_uffd_` in `removeReaderLoop` racing `operator delete` in `main`.

The fix:
- The reader also polls an eventfd (`rm_wake_fd_`).
- `~CompressorThread` calls `stopRemoveReader`: set `rm_stop_`, write the eventfd, join the reader, then the object is freed.
- `stop()` (the exit path) leaves the reader running, because a discard madvise of a registered range waits for it while the heap lives.
- `resetForFork` clears `rm_joinable_` and closes the child's copy of the eventfd. A fork child has no reader: Linux copies only the calling thread, and there is no EVENT_FORK registration.

`SmashReaderLifetime.tla` models these actors:
- the app: up to MaxD discards, each waiting for the reader; `stop()` at any point;
- the destructor, after the app is done;
- the reader, whose ppoll returns on an event, the eventfd or spuriously (EINTR);
- a fork child (no reader; its discards do not wait).

`NoUseAfterFree`: the reader never reads the freed object. Deadlock checking is on, and the only stuttering state is the end, so a join that never returns or a discard never answered shows up as a deadlock. `Terminates` (weak fairness on every step but the spurious return): the destructor completes.

| cfg | variant | result |
|---|---|---|
| `_fixed` | the fix; parent and fork child; MaxD = 2 | no error, `Terminates` holds; 142 distinct states, depth 23 |
| `_detached_buggy` | master: detached reader, no stop, no join | `NoUseAfterFree` violated (5-state trace: the app finishes, the destructor frees, the reader builds its pollfd) |
| `_stopkills_buggy` | a wrong fix: `stop()` stops the reader | deadlock (6 states: `stop()`, a discard, the reader exits before reading it; the discard is never answered) |
| `_noforkreset_buggy` | the fix without the `resetForFork` part | deadlock (3 states: a fork child's destructor joins a reader the child does not have) |

TLC 2026.12.03 via `ONLY=SmashReaderLifetime bash model/run_all.sh` (4 workers, macOS). It is not in `TERMINATING`: deadlock checking stays on.

`SmashReaderLifetime.lean` uses the same steps, with the discard count abstracted away, so the app may issue any number of discards, in the parent or a fork child. Everything is decided by `decide +kernel` over the 21504-state space.
- `reachable_safe`: every reachable state satisfies the inductive invariant `Inv` (11 clauses), so `uaf` stays false. The object is freed only once the reader has exited or when there is none, and a fork child never joins.
- `destroy_terminates`: from every reachable state where the destructor has started, every path frees the object within 8 steps. Once the eventfd is written no spurious return is possible, so the join returns.
- `discard_answered`: from every reachable state where a discard waits, every path that leaves out spurious ppoll returns answers it within 10 steps, so `stop()` never strands it.
- Witnesses: `detached_uaf`, `stopkills_hangs` and `noforkreset_hangs` are concrete paths from an initial state.
- Axioms: `reachable_safe`, `destroy_terminates` and `discard_answered` use propext only; the three witnesses use none. Checked with `~/.elan/bin/lean` (Lean 4.37.1, 34 s). Every match is exhaustive.

Regression test: `test_stop_no_drain` destroys the `CompressorThread` and checks that no thread named `smash-rmevents` is left. Before the fix it fails 10 of 10 runs in Release; under TSan it also fails 10 of 10 and reports 2 races. With the fix it passes 10 of 10 in both, with 0 races (the x86-64 test host, 2026-12-19).

## Raw mremap and munmap smash does not see (SmashRawRemap)

A raw mremap moves a VMA without smash's interposers seeing it. Examples are an inline syscall, or a libc `syscall(SYS_mremap)` before the syscall() interposer routed memory-map calls to the libc wrappers. On master no uffd has UFFD_FEATURE_EVENT_REMAP, so the kernel drops the moved VMA's uffd context. A COMPRESSED page is MISSING, and at the new address it becomes a plain none PTE that reads zero, while smash still tracks the old address. The same holds for a raw munmap followed by a new mapping at the old address: smash's stale index can still act there. In classic (non-uffd) mode only the syscall() interposer path is covered. An inline-asm mremap of a PROT_NONE ext page in classic mode is still a SIGSEGV.

The fix adds UFFD_FEATURE_EVENT_REMAP and UFFD_FEATURE_EVENT_UNMAP to ext_uffd_. Kernel facts the model uses (Linux 6.10+, checked on 6.12):
- mremap or munmap of a registered VMA, under mmap_write_lock: mmap_changing++, the VMA moves (its PTEs move with it, and a none PTE stays none) or is unmapped, and the event is queued. mmap_write_lock is then dropped and the call blocks until the reader read()s the event. Then mmap_changing-- and the call returns. Between the unlock and the read, another thread may map at the old address.
- UFFDIO_COPY / ZEROPAGE / MOVE hold ctx->map_changing_lock for read across their mmap_changing check and the operation, while mremap_userfaultfd_prep takes it for write to increment. An ext-ctx ioctl therefore either completes entirely before the step, or fails EAGAIN until the event is read.
- MOVE needs its dst registered with the issuing ctx; its src may be any anonymous VMA. An ioctl at an unmapped address fails ENOENT.

The protocol (`fixed`), on top of SmashRawDiscard's gate:
- **Reader.** It takes the gate exclusive, then the tracking lock, and read()s. While holding both it processes the events:
  - REMAP re-keys every tracked page of the range (index to new address); a page still tracked at the destination loses its address.
  - UNMAP drops tracking for the range.
  - REMOVE flags pages as in SmashRawDiscard.

  After the gate is released it settles the unmapped pages with tryLock (free the blob, EMPTY, recycle the slot).
- **Addresses in the section.** Every ext effect computes the page's address from its index inside its shared section: COPY, ZEROPAGE, the MOVE out, the MOVE back, the mincore observation and the snapshot read. An EAGAIN retry leaves the section and recomputes the address. The key fact: inside a section a stale address implies mmap_changing > 0, because the reader cannot re-key while the section holds the gate. So an ext ioctl at a stale address always fails EAGAIN.
- **Snapshot.** The model reads through process_vm_readv: an unmapped or MISSING address gives EFAULT, so the page is skipped. The code (`snapRead`) does a memcpy under `vm::SnapGuard`: a SIGSEGV in it (an unmapped address) lands back in the reader by siglongjmp, and the page is skipped. That is the same outcome at memcpy cost: process_vm_readv took ~2.8 µs per 4 KiB read on the x86-64 test host, against 76 ns for the memcpy, and doubled the compressor's CPU time on external pages. A MISSING page raises SIGBUS and takes the existing fault path (a gated zero-fill at the address from the index), so the snapshot reads zero. The snapshot is kept across EAGAIN. A stale or foreign snapshot cannot be committed, because the reclaim verify (memcmp of the moved-out frame against the decompressed blob) fails and the frame is MOVEd back.
- **MOVE out into the twin.** An ext page's reclaim MOVEs its frame into the page's twin scratch (`ext_twin_`, registered on ext_uffd_), issued on ext_uffd_, so it fails EAGAIN while mmap_changing > 0. The twin then serves as the scratch: verify, MOVE back, and the drop (madvise, outside any section; the twin is untracked, so the reader ignores that REMOVE). The model has a second hop, twin to the regular scratch on uffd_, which may fail and then leaves the section and takes the gated MOVE back. That was a version of the code (and `_twinabort_buggy` an earlier one). The code has no hop 2: its behaviors are the model's with hop 2 always succeeding, a subset. Process CPU time to compress 65536 external pages (x86-64 test host, 3 interleaved runs each): #200 0.63-0.66 s; process_vm_readv plus hop 2 1.23-1.25 s; process_vm_readv, no hop 2 1.06-1.08 s; the guarded memcpy, no hop 2 (the code) 0.64-0.67 s.
- **No address** (the mapping is gone): post-MOVE drops the frame.
- **syscall().** libc's `syscall()` sends SYS_mmap / munmap / mremap / madvise / mprotect to smash's wrappers, so a raw call through libc settles tracked pages first in both modes; the events above cover inline syscalls under uffd reclaim.
- **Stray fault.** A MISSING fault at an address smash does not track is zero-filled only inside a shared section, after re-checking that the address is still untracked.
- **Wrapper.** `vm::extChangeWait()` spins on UFFDIO_ZEROPAGE against a dedicated ext-registered, always-present probe page. EAGAIN means wait; anything else means proceed. It runs at the start of `ext::registerRange` (the mmap / mremap wrappers) and in `ext::detachRange` (MAP_FIXED, munmap, mprotect, madvise). Together with the reader's tracking lock, it orders any registration or detach after the re-key.

The model (`SmashRawRemap.tla`) has one page at A and these actors:
- one app thread (load / store; a MISSING fault takes the tracked restore or the stray path);
- the compressor (snapshot, shadow discard, the two-hop MOVE out, verify / commit / MOVE back / drop);
- the reader;
- one kernel step: mremap A to B, or munmap of A when `Unmap = TRUE`;
- optionally one raw DONTNEED at B (`NDisc`);
- optionally a mapping at A after the step (`Foreign`), made raw or through the libc wrapper (registerRange).

Each gated section is two steps (enter and take the address, then the ioctl), so the kernel step can fall between them. An EAGAIN retry waits for mmap_changing = 0. Properties:
- `NoLostData`: a load returns an allowed value (the SmashRawDiscard spec).
- `NoStrayZero`: the stray path never zero-fills a page in custody.
- `NoAbort`: no MOVE back fails (restoreScratchLocked would abort()).
- `NoSmashFault`: the compressor never reads an unmapped address.
- `NoForeignTheft`: no MOVE out takes the frame of another mapping.
- `NoStaleRegister`: registerRange never reuses a stale index of a page in custody. Doing so would set the page ACTIVE without its lock, and the next fault would zero-fill it; `noregwait` and `notracklock` reach NoLostData violations that way when this invariant is off.
- Deadlock checking is on; only the final state stutters.

Bounds: MaxW = 2, MaxR = 2, MaxComp = 2.

| cfg | variant | actors | result |
|---|---|---|---|
| `_fixed` | the protocol | mremap | no error, 20802 distinct states, depth 35 |
| `_dontneed_fixed` | the protocol | mremap, raw DONTNEED at B | no error, 353638 states, depth 44 |
| `_foreign_fixed` | the protocol | mremap, a mapping at A | no error, 63724 states, depth 36 |
| `_all_fixed` | the protocol | mremap, DONTNEED at B, a mapping at A | no error, 1152712 states, depth 45 |
| `_unmap_fixed` | the protocol | munmap of A, a mapping at A | no error, 33258 states, depth 34 |
| `_noremap_buggy` | master: no REMAP event | mremap | NoLostData violated (11 states: the moved MISSING page reads zero) |
| `_cachedaddr_buggy` | post-MOVE uses the address from before the MOVE out | mremap | NoAbort violated (15 states) |
| `_strayungated_buggy` | the stray zero-fill decides outside the gate | mremap | NoStrayZero violated (15 states) |
| `_memcpy_buggy` | the snapshot is a memcpy | mremap | NoSmashFault violated (5 states: the move lands between the address lookup and the memcpy) |
| `_commitcheck_buggy` | MOVE out on the scratch ctx, plus a commit-time check pageAddress == snapshot address | mremap | NoAbort violated (13 states: snapshot at A, mremap, re-key, a legitimate MOVE out at B, the check aborts) |
| `_scratchmove_buggy` | MOVE out on the scratch ctx, no check | mremap, a mapping at A | NoForeignTheft violated (9 states: the MOVE out at the stale A takes the new mapping's frame; with that invariant off, the frame is later MOVEd back into our page at B and loaded) |
| `_twinabort_buggy` | hop-2 failure: the twin-back in the same section abort()s on EAGAIN (as first implemented) | mremap | NoAbort violated (9 states: hop 1, mremap, hop 2 fails, the twin-back gets EAGAIN) |
| `_noregwait_buggy` | registerRange does not wait for mmap_changing = 0 | mremap, a mapping at A | NoStaleRegister violated (7 states: another thread's mmap lands at A before the reader runs and reuses the stale index) |
| `_notracklock_buggy` | the reader does not hold the tracking lock from read() to the re-key | mremap, a mapping at A | NoStaleRegister violated (10 states: the registration lands between read() and the re-key) |
| `_nounmapev_buggy` | no UFFD_FEATURE_EVENT_UNMAP | munmap of A, a mapping at A | NoStaleRegister violated (7 states); with it off, NoForeignTheft (the ext MOVE out at A takes the new mapping's frame: mmap_changing never rose) |

TLC 2026.12.03, deadlock checking on. Fixed rows: 8 workers (as `ONLY=SmashRawRemap bash model/run_all.sh <tla2tools.jar> <logdir> 8`). Buggy rows: `-workers 1`, so their counts are reproducible; with 8 workers the count at stop varies from run to run. Violated runs stop at the first counterexample.

Findings:
- A memcpy snapshot faults (SIGSEGV) when the move lands between the address lookup and the read. process_vm_readv turns that into EFAULT; the code gets the same with a guarded memcpy (`vm::SnapGuard`).
- A commit-time address check cannot tell whether the move happened before or after the ioctl, so it aborts legitimate reclaims. Without any check, a MOVE out on the scratch ctx at the stale address steals a frame from whatever is mapped there now. Issuing hop 1 on ext_uffd_ closes both: a stale address in a section means the ioctl EAGAINs.
- The first two-hop implementation moved the frame back from the twin in the same section and abort()ed on failure. It assumed that holding the gate excludes a remap. It does not: the gate only stops the reader from reading the event, so mmap_changing stays up for the rest of the section and the twin-back EAGAINs.
- registerRange's trackExternalPage returns an existing index for an address it already tracks and sets that page ACTIVE. mremap and munmap drop mmap_write_lock before they wait for the reader, so another thread's mmap(NULL) can get the old address before the re-key. Both the wait for mmap_changing = 0 and the reader's tracking lock are needed (`_noregwait_buggy`, `_notracklock_buggy`).

Modeling choices:
- One page and one kernel step; mremap and munmap are not combined.
- The reader's read() takes every queued event.
- The REMOVE the twin's madvise generates is not modeled (the twin is untracked).
- The UNMAP settle (free the blob, EMPTY, recycle) is not modeled: the page is unreachable once unmapped.
- A re-key's stale destination pages are not modeled (one page).
- MAP_FIXED's detachRange is not modeled separately; it does the same wait as registerRange.
- A foreign mapping's own contents are only read (snapshot) or taken (MOVE).
- Sequentially consistent memory.

`SmashRawRemap.lean` covers the protocol without DONTNEED; the DONTNEED part is SmashRawDiscard's proof, and the combination is TLC-only (`_dontneed_fixed`, `_all_fixed`).
- The model has one page at A and one kernel step (mremap to B, or munmap). A mapping may appear at A afterwards, raw or through the libc wrapper. The model allows any number of stores and compress cycles in any interleaving: snapshot (ours, foreign, or skipped), shadow discard, the MOVE out (EAGAIN, success, refused), hop 2 (success, or failure leaving the frame in the twin), post-MOVE drop / commit / MOVE back with EAGAIN retry. It also has the tracked COPY restore, the tracked and stray zero-fills, the reader's read and processing, and the wrapper's registration.
- Each gated section is two steps (enter, effect), so the kernel step can fall between them. The ioctl's EAGAIN check is atomic with it.
- Values are tags: c (current), o (overwritten), f (the foreign mapping's), z (a zero-fill).
- `reachable_safe` is an inductive invariant `Inv`, with one clause per location in place of `∀ x` (simp under a binder goes through funext). It shows that no MOVE takes a foreign frame, no MOVE back aborts, and registerRange never reuses a stale index of a page in custody. While the page is mapped, it holds the current value when present; when MISSING it is COMPRESSED with the current value in the blob, or being reclaimed with it in the scratch.
- `scratchmove_theft`, `noregwait_stale` and `twinabort_abort` are concrete traces.
- Axioms: `reachable_safe` uses propext only; the three witnesses use none. Checked with `~/.elan/bin/lean` (Lean 4.37.1), about 65 s. Every match is exhaustive, because a wildcard arm elaborates through Classical.choice.
- Deadlock freedom, the memcpy snapshot and the commit-time check are TLC-only.

## Fresh malloc blocks the kernel writes (SmashAllocSettle)

The JVM's "pthread_getattr_np failed with error = 14" (EFAULT). glibc's `pthread_getattr_np` calls `realloc(NULL, 32)` for a cpuset buffer and fills it with an internal `sched_getaffinity`: the block's first write comes from the kernel, not from user mode, so the fault handler never sees it. malloc could return a block on a page that was not plain RW:
- **Thread cache.** The lean malloc (`SmashFastRedirect::malloc`, smash_heap.cpp) pops a cached slot with no check. A slot that sat in the cache while its page cooled and compressed comes back on a PROT_NONE / uffd-MISSING page.
- **Refill fallback.** `Slab::allocateBatch` (core/slab.h) takes `Span::consumeFallback` slots (core/span.h) on a COOLING or COMPRESSED page when the span has no warm slot. TAP's sparse-page exception does this on purpose.

Both paths are reachable from every small-object entry point (malloc, realloc, calloc's malloc, posix_memalign, aligned_alloc, memalign, operator new). Large blocks are not affected: a cached large block is EMPTY and recommitted on reuse (measured: 0 of 6).

**The fix** has two halves. Neither adds an instruction to the lean malloc or free.
- **Refill settle.** Once the compressor has ticked, `ThreadCache::refill` calls `settleRefillBatch` (smash_heap.cpp), which calls `settleAllocPage` (compressor_thread.h) for each page of the batch:
  1. Store the page's alloc hold (`kAllocHoldTicks` = 3).
  2. Write-touch one byte of the block in user mode: an atomic OR of 0, seq_cst, which is also the fence. A fault restores the page.
  3. Load the page state:
     - not ACTIVE: settle the page under its lock (`settlePinnedLocked`), then loop;
     - ACTIVE, but the hold was used more than once meanwhile: loop;
     - otherwise: return.
- **Stale lanes.** Every tick, after Phase 1 and the futex-waiter scan, the coordinator walks every thread cache (`ThreadCache::markCachedLanes`, over a registry of the caches).
  - A non-empty lane without the stale bit gets the bit (`kStaleBit`, an atomic OR into the lane count). Its slots' pages are held for this tick and restored if they are not ACTIVE (`holdCachedRange`; tryLock; a busy page waits a tick).
  - A lane still stale a tick later is left alone, so its pages can be compressed.
  - The bit makes the count ≥ the lane depth, so the owner's next lean malloc or free on that lane fails its usual compare. The slow path (`refill` / `drain`) then settles every slot of the lane (`settleStaleLane`), clears the bit, and goes on.
  - An idle thread's cache therefore does not keep its pages resident: they go cold, and the thread settles them when it comes back.
  - A first version held cached slots' pages every tick, so they never compressed. Two macOS tests that wait for a malloc'd object to go cold failed with it: `test_sysguard_spawn_file_actions`, `test_kernel_write_mach_rcv_aux`.

A held page is skipped by every transition that makes an ACTIVE page inaccessible:
- `compressPage`, and with it the shadow and Phase B;
- `armReadCheck`;
- `escalateToDeepMonitoring`;
- the Phase 3 PROT_READ arm.

`compressPage`, `armReadCheck` and `flushPhase3Run` re-check the hold after their CAS, behind a seq_cst fence, and back off (Dekker). Phase 1 uses up one tick of the hold and restarts the cold streak. `SMASH_ALLOC_SETTLE=0` turns both halves off (negative control).

`SmashAllocSettle.tla` models one page, one application thread and the compressor's tick.
- Compressor: Phase 1, the scan (marks the lane stale; holds for `ScanHold` ticks), Phase 2 (CAS, re-check, protect), and Phase 3 (claim, re-check, protect).
- Application: the refill settle loop; a lean free into the cache, only while the TAP tag is warm; the lean pop, as a load and a later store of the lane count, which drops a bit set in between (`Straddle` bounds the Phase 1 passes in between); the stale pop (settle loop first); and the kernel write.
- `Window` bounds when the kernel write may come: 0 means before the next Phase 1 pass (pthread_getattr_np: microseconds), 1 means up to a full tick later.

TLC (run with `-deadlock`, bounded by `MaxTicks` = 5; local, 8 workers):

| cfg | Config | NoKernelEfault |
|---|---|---|
| `_master_buggy` | no settle, no hold, no scan | violated (3 states: a refill on a compressed page, then the kernel write) |
| `_touchonly_buggy` | user-mode touch only, floor 1 | violated (9 states: touched, recompressed, written) |
| `_nodekker_buggy` | no re-check after the CAS | violated (11 states: Phase 2 picks the page, the settle returns, the CAS lands) |
| `_noscan_buggy` | refill settle only | violated (20 states: a cached slot's page compresses, then the pop) |
| `_hold2_phase3_buggy` | 2-tick hold, Phase 3 | violated (16 states: one Phase 1 pass between the store and the return, a second before the write, then the Phase 3 arm) |
| `_fixed` | the fix, floor 4 / close 2, window 1 | holds (9307 distinct states) |
| `_floor2_window0_fixed` | the fix, floor 2 / close 1, window 0 | holds (8648) |
| `_phase3_refill_fixed` | the fix, Phase 3, refill path, window 1 | holds (4141) |
| `_noscanhold_fixed` | the fix without the scan's one-tick hold | holds (9548) |
| `_floor2_window1_buggy` | residual: floor 2, window 1 | violated (15 states) |
| `_floor1_window0_buggy` | residual: floor 1 (`SMASH_COLD_TIMEOUT_SEC=1`), window 0 | violated (10 states) |
| `_phase3_residual_buggy` | residual: Phase 3 with the cache path | violated (10 states) |
| `_straddle_residual_buggy` | residual: a pop preempted between its load and store of the count | violated (35 states) |

`_noscanhold_fixed` holds because TAP admits a slot into a cache only on a warm page. The lane is therefore marked before that page can reach the floor. The scan's hold and its page restore cover a slot whose page cooled while it sat in the lane. Non-TAP age orders had no such rule before the age-order fix (SmashAllocScan `_notap_buggy`, below); they have TAP's free rule now.

**Residual windows** (cached-slot half only):
- A slot freed into a lane after the scan and popped before the next scan is not settled. It can be compressed before the kernel write only:
  - at floor ≤ close + 1 with a write a tick late (`SMASH_COLD_TIMEOUT_SEC=2`);
  - at floor 1 even with an immediate write (`SMASH_COLD_TIMEOUT_SEC=1`);
  - on a Phase 3 config (macOS; Linux without soft-dirty), where Phase 3 arms regardless of coldness.

  With the default floor 10 / close 5 the pass count alone keeps the page uncompressed for the window.
- A lean pop or free preempted between its load and its store of the lane count, for longer than the page takes to compress (seconds), drops the stale bit and can return a slot on a compressed page.
- Not modeled:
  - `SMASH_COOLING_CLOSE_TICKS` above the floor;
  - eager fill and the cgroup early floor;
  - kernel writes more than a tick after malloc returns.
- Modeled in SmashAllocScan (below): the scan step by step against the owner's loads and stores, including a slot store not yet visible to the scan (safe), non-TAP age orders (`SMASH_AGE_ORDER` ≠ 3: violated before the age-order fix, `_notap_buggy`; fixed, `_notap_fixed`), and the slow free's re-check short cut (`_latch_buggy`).

`SmashAllocSettle.lean` proves the refill half with a compressor more permissive than the TLA+ one: Phase 2 may claim any unheld ACTIVE page, so the result holds for every cold floor.
- `fixed_no_kernel_efault`: in every reachable state of the fixed refill path (3-tick hold, Dekker re-checks), with Phase 3 on or off, no kernel write before the second Phase 1 pass after malloc returns gets EFAULT. The invariant is a Bool checked by kernel evaluation over all 2 × 7680 × 16 (Phase 3, state, action) cases.
- `master_violates`, `nodekker_violates`, `hold2_phase3_violates`: concrete traces.
- `hold3_same_schedule_blocked`: the `hold2` schedule is not possible with the 3-tick hold.
- Axioms: none. With a 2-tick hold, the evaluation fails.

**Cost** (same host, 3 interleaved runs × 4 rounds each, load 1.7–2.6):
- **Lean malloc/free pair.** 7.0 ns on master, 7.1 ns with the fix. Unchanged: the lane compare is still one compare.
- **Refill-heavy loop.** 1M `malloc(48)` then 1M `free`, so a refill every 16 mallocs and blocks never touched: 20.0 ns per pair on master, 24.2 ns with the fix, 21.2 ns with `SMASH_ALLOC_SETTLE=0`.
  - Hypothesis, not measured: most of the difference is the settle's write-touch of a block the loop never writes. An application pays that miss on its own first write anyway.
- **RSS after 20 s idle.** 1.6M small blocks, half freed, `SMASH_COLD_TIMEOUT_SEC=2`: 28.60 / 28.65 MB (uffd, master / fix) and 28.70 / 28.73 MB (classic).
- **Pages that stay resident.** Pages under the slots of a lane its owner uses every tick are held every tick, so they are not compressed. Idle lanes are not held.

Regression test: `tests/malloc_kernel_write_test.cpp` (Linux x86-64 / aarch64). It writes each fresh block first by an inline-asm `getrandom` syscall:
- `cache`: the main thread's cached slots after the heap went cold;
- `refill`: a fresh thread per allocation API at the same call site;
- `getattr`: 64 fresh threads call `pthread_getattr_np`;
- `large`.

Registered tests: `test_malloc_kernel_write{,_nouffd}`, plus `test_malloc_kernel_write_{cache,refill}{,_nouffd}_nofix_fails` (`SMASH_ALLOC_SETTLE=0`, `WILL_FAIL`).

Measured on the x86-64 test host (AMD EPYC 9R14, Amazon Linux 2023, Linux 6.12), `SMASH_COLD_TIMEOUT_SEC=1`. Each cell is "uffd / classic":

| case | master (8b7c7371) | `SMASH_ALLOC_SETTLE=0` | the fix (5 runs) |
|---|---|---|---|
| cache (lean malloc) | 128/128 / 128/128 EFAULT | 128/128 / 128/128 | 0/128 / 0/128 |
| refill, 6 APIs | 48/576 / 48/576 (all aligned_alloc) | 48/576 / 24-48/576 | 0/576 / 0/576 |
| pthread_getattr_np | 3/64 / 5/64 failed | 2/64 / 4-5/64 | 0/64 / 0/64 |
| large | 0/6 / 0/6 | 0/6 / 0/6 | 0/6 / 0/6 |

On master the `getattr` case first deadlocked inside `pthread_getattr_np`: its realloc was the thread's first arena lookup, which queries the stack base with `pthread_getattr_np` again (a separate bug, fixed on another branch). The test therefore does one malloc in each thread first.

### The scan against the owner, step by step (SmashAllocScan)

CI's ThreadSanitizer job (stress, both Linux ISAs) reported a data race on this PR: `ThreadCache::markCachedLanes` (the compressor's scan) loaded a lane's slots while the owner thread stored them with plain stores in `ThreadCache::deallocate`. The same test binary, run five times, also showed the count store in `ThreadCache::refill` racing the scan's count load. The question was whether a stale or torn read lets the scan treat a cached slot as not cached and so let its page be compressed. A later lean pop would then return the block with no settle, and the kernel's first write would get EFAULT.

`SmashAllocSettle` makes the scan one atomic step on a one-slot lane. `SmashAllocScan.tla` runs it as the code does, against the owner's individual loads and stores:
- **Scan.** Load the count (skip the lane if it is 0 or stale). OR the stale bit into the count as it is then. Load slot 0 .. n-1 and hold each slot's page.
- **Owner.** A lean pop loads the count, then stores count - 1. A lean free loads the count, stores the slot, then stores count + 1. Refill and drain also load and later store the count. A store after the OR drops the bit.
- **Lane.** One lane of depth 2 holds the slots of 2 blocks, each on its own page.
- **Slot reads.** `Read` selects what a slot load returns:
  - `"sc"`: the current value;
  - `"weak"`: the value the scan's core sees. A slot store may stay invisible until a flush or the next Phase 1 pass, so the count can be seen first (arm64, relaxed stores);
  - `"torn"`: as `"weak"`, or a value no store wrote.

**What can happen with untorn reads (a design property, not a bug):** the scan can miss a cached slot in a tick.
- It loads the count before a free completes, so the new slot is past n.
- On arm64 it sees the count but not yet the slot store.
- An owner operation that loaded the count before the OR drops the bit.

All three involve a slot freed into the lane during this tick. TAP admits such a slot only while its page tag is warm (cold < close at this tick's Phase 1), and nothing else enters a lane between two scans. So the missed page is at most close - 1 cold, and the next scan sees the slot and holds it, or the owner pops it first. Phase 2 needs cold ≥ floor, so neither this tick's Phase 2 nor the next tick's can compress it.

**What a torn read adds:** a slot that has been in the lane since an earlier tick, and is therefore colder, can be missed. One torn read plus one owner operation straddling the OR lose the hold for two ticks running. A lean pop then returns the block without a settle, and Phase 2 compresses it inside the kernel-write window (`_tornread_buggy`, 31 states; `torn_violates` in Lean).

The plain stores made such a read possible in the C++ memory model. No torn read was observed on x86-64 in 5 Release runs (about 23M slot reads each), and none was ever reported.

**The fix: every access to a lane is atomic.**
- `ThreadCache::putSlot` / `putCount` are relaxed atomic stores, used by the lean free, refill, `drainAll` and `reset`.
  - `refill` builds its batch in a local buffer and publishes it slot by slot.
  - `reset` stores the counts one by one instead of a `memset`.
- `laneCount` is an atomic load.
- The `no_sanitize("thread")` attribute on `markCachedLanes` is gone.

A relaxed load then returns a value some store wrote, so `"torn"` is excluded and `"weak"` covers every allowed outcome. On x86-64 and arm64 the stores are the same `mov` / `str` as before.

**Results:**

| cfg | Read | Straddle / WarmTag / Latch | NoKernelEfault |
|---|---|---|---|
| `_weak_fixed` | weak | 0 / yes / no | holds (22692973 distinct states, depth 89, MaxTicks 7) |
| `_sc_fixed` | sc | 0 / yes / no | holds (4728691, depth 75, MaxTicks 7) |
| `_tornread_buggy` | torn | 0 / yes / no | violated (31 states) |
| `_straddle_residual_buggy` | weak | 1 / yes / no | violated (22 states): the documented residual (an operation preempted across a Phase 1 pass) |
| `_notap_buggy` | weak | 0 / no / no | violated (10 states): `SMASH_AGE_ORDER` ≠ 3 before the age-order fix, see below |
| `_notap_fixed` | weak | 0 / yes / no | holds (13919221, depth 81, MaxTicks 5): the same constants with the fix |
| `_latch_buggy` | weak | 0 / yes / yes | violated (10 states): the default order in classic mode before the age-order fix, see below |

`WarmTag` (was `Tap`): a free caches a block only while its page is warm, by the page tag (lean free) or by `SmashHeap::free`'s re-check of the page (ACTIVE, cold < close now). The re-check is new in the model with the age-order fix; it raised `_weak_fixed` from 19335751 to 22692973 states. `Latch`: the re-check calls every page warm until some page has been compressed; Phase 2 may then make a page inaccessible by a read-check arm instead of a compression (the variable `anyc`). TLC times on the x86-64 test host (32 workers), 2026-12-22: 1–36 s per cfg.

All runs use floor 4 / close 2, hold 3, scan hold 1, window 1. The default is floor 10 / close 5.

The table's runs use NB = 2 blocks. One larger run, `_weak_fixed` with NB = 3 and MaxTicks 5, on the x86-64 test host (TLC, 1 h 42 min), also holds: 3441188766 distinct states, depth 84. Its cfg is not checked in, because it would exceed `run_all.sh`'s 30-minute default timeout. To reproduce it, copy `_weak_fixed.cfg` and set `NB = 3`, `MaxTicks = 5`.

**`SmashAllocScan.lean`** proves the fixed configuration (untorn reads, TAP, no operation across a Phase 1 pass, floor 4 / close 2, window 1) for unbounded ticks.
- **Abstraction.** One tracked block, which can be any block. Every other block's operation appears only through the stale bit it may drop.
- **Scan reads.**
  - At the count load, if the block is in the lane with its slot store visible, the scan will read its slot this tick unless the block leaves the lane first.
  - The scan may also hold the block's page at any time during the slot loads (an over-approximation).
- **Settles** leave the page ACTIVE with a 2- or 3-tick hold, as `SmashAllocSettle.lean` proves.
- **Results.**
  - `fixed_no_kernel_efault`: an inductive invariant, checked by kernel evaluation over all 215040 × 38 (state, action) pairs.
  - `torn_violates`: the 26-step torn trace.
  - `fixed_same_schedule_blocked`: the same schedule is impossible with untorn reads.
  - `notap_violates` / `notap_fixed_same_schedule_blocked`, `latch_violates` / `latch_fixed_same_schedule_blocked` (added with the age-order fix): the two traces below, and that the fixed configuration rules each out. `Cfg.warmTag` and `Cfg.latch` select them; the fixed free now also admits s by the slow path's re-check (ACTIVE, cold < close now). `latch` has no "some page was compressed" bit here, so it lets the re-check pass at any time; the trace is real because its only Phase 2 step is a read-check arm.
  - Axioms: none, for all seven. The check runs in 42 parts and takes 442 s with Lean 4.37.1 (macOS, 2026-12-22).

**Found here, fixed later (the age-order fix).** Two ways a free put a block whose page was inaccessible into a cache lane, so that the next malloc of that size returned it with no settle. Neither needs a race with the scan.
- **`SMASH_AGE_ORDER` ≠ 3** (experimental, user-settable). The compressor published the page tag only under TAP, and `SmashHeap::free` re-checked the page only under TAP. So any free cached the block whatever its page state (`_notap_buggy`; Lean `notap_violates`).
- **The default order in classic mode.** The lean free saw a cold tag and took the slow path, but the re-check (`Span::classifySlotPage`) called every page warm until some page had been COMPRESSED (the `g_any_page_compressed` short cut). In classic mode with soft-dirty, Phase 2's read check arms a cold page PROT_NONE (`armReadCheck`, ACTIVE_MONITORING) a tick or more before any page is compressed, so a block on an armed page passed the re-check (`_latch_buggy`; Lean `latch_violates`). Diagnostic build: every such free saw state ACTIVE_MONITORING, cold 1 ≥ close 1, `g_any_page_compressed` 0. uffd mode does not arm (`readCheckOff`).

**The fix.**
- `Slab::coldFreeEnabled()` (TAP, and every order unless `SMASH_ALLOC_SETTLE=0`): the compressor publishes the temperature tag (`g_tag_temperature`; with order 4 ORed with the density tag), and `SmashHeap::free` (and `freeSlow`'s full-mode tail, used with free diagnostics) re-checks the page and frees a non-warm block straight to the span (`deallocateDirect`). Orders 1 and 2 have no lean paths; the re-check applies on their slow free.
- `Span::slotPageWarmForCache`: the re-check uses the tag's rule (not COMPRESSED / COMPRESSING / COMPRESSED_SHADOW, cold < close) with no short cut. `SMASH_ALLOC_SETTLE=0` restores the old re-check and, outside TAP, the old free path (the negative controls).
- The lean entry points are unchanged: `xxmalloc`, `xxfree`, `xxcalloc`, `xxrealloc` disassemble to the same instructions (75, 41, 98, 160) on master and the fix (x86-64 Release, addresses normalized).

**Cost** (x86-64 test host, 2026-12-22, 1-minute load 5.5–7.6, from another job on other CPUs):
- Orders 0, 3 and 4: the lean malloc/free pair is unchanged, at 7.1–7.6 ns on both builds.
- Order 2, which has no lean paths, pays the re-check on every free: 14.9 → 18.6 ns per pair.
- Order 0: a free of a block on a cold page now goes to the span, 10.6 → 12.8 ns (uffd).
- Compressor CPU time and RSS over 20 s idle are unchanged within the spread.

**Regression test:** the `coldfree` case of `tests/malloc_kernel_write_test.cpp`. The setup leaves 1/16 of each of four small classes live, so every page stays sparse and live; after the heap goes cold it frees each kept block and at once mallocs the same size from the same call site, and writes the new block first with a `getrandom` syscall. Tests: `test_malloc_kernel_write_coldfree_ageorder{0,2,4}{,_nouffd}`, `test_malloc_kernel_write_coldfree_ageorder3_nouffd` (the default order on its own: in `all` the earlier cases have compressed a page first, which hides the short cut), and the `WILL_FAIL` controls `test_malloc_kernel_write_coldfree_ageorder0{,_nouffd}_nofix_fails` and `test_malloc_kernel_write_coldfree_nouffd_nofix_fails`, run with `SMASH_COLD_FREE=0` (this fix off, the refill settle still on). Order 1 has no lean paths and sends frees in aged spans to the span; it passed on master (0/1500, no block on an inaccessible page) and is not registered.

Results on the x86-64 test host, `SMASH_COLD_TIMEOUT_SEC=1`, 2026-12-22 (EFAULT / blocks, 5 runs each):

| order | master uffd | master classic | fix uffd | fix classic | fix, `SMASH_COLD_FREE=0` uffd / classic |
|---|---|---|---|---|---|
| 0 | 1466/1500 ×5 | 1466/1500 ×5 | 0 ×5 | 0 ×5 | 1466/1500 ×5 / 1466/1500 ×5 |
| 2 | 1466/1500 ×5 | 1466/1500 ×5 | 0 ×5 | 0 ×5 | 1466/1500 ×5 / 1466/1500 ×5 |
| 4 | 1465/1500 ×5 | 1465/1500 ×5 | 0 ×5 | 0 ×5 | 1465/1500 ×5 / 1465/1500 ×5 |
| 3 (default) | 0 ×5 | 1466–1474/1500 ×5 | 0 ×5 | 0 ×5 | skip (77) ×5 / 1466/1500 ×5 |
| 1 | 0 ×5 | 0 ×5 | 0 ×5 | 0 ×5 | skip (77) ×5 / ×5 |

`SMASH_COLD_FREE=0` reproduces master in every cell ("skip": no block came from an inaccessible page, as on master). ctest `-R malloc_kernel_write` (16 tests): the fix passes all 16 in 10/10 rounds (the three `coldfree` controls fail as required, no skips); master (with the new test file) 3/3 rounds fail exactly the 7 new positive tests.

**Still residual** (unchanged): a block freed after a Phase 3 arm (PROT_READ regardless of coldness, macOS and Linux without soft-dirty) within the same tick; floor ≤ close + 1; `SMASH_COOLING_CLOSE_TICKS` above the floor; eager fill and the cgroup early floor (they compress below the warm-tag threshold); kernel writes more than a tick after malloc. Each needs a settle on the lean pop (new instructions on the default fast path) or a tag that changes within a tick; not done.

**Regression test:** `tests/test_cache_scan_race.cpp` (`test_cache_scan_race`, added to CI's ThreadSanitizer job).
- 6 worker threads × 3 rounds churn small blocks: lean pops and pushes, refills, drains, stale-lane settles, and reuse of pooled caches.
- 2 threads run `markCachedLanes` in a loop next to the compressor's own scan.
- Each fresh block is written first by a `getrandom` syscall.
- It checks that every slot value read is a block address, and that no first write gets EFAULT.

On the x86-64 test host under ThreadSanitizer:
- **#201 as pushed:** 5 of 5 runs fail with a data race (the first report each time: `ThreadCache::refill`'s count store against `markCachedLanes`' count load). `test_contention` passed 5 of 5 there; its race only showed in CI.
- **With the fix:** 5 of 5 pass, with 4.6M to 5.1M slot reads and 1.8M kernel first writes each. `test_contention` also passes 5 of 5.

Release builds pass 5 of 5 both before and after the fix: 0 bad slot values and 0 EFAULT.

**Cost** (same host, 3 interleaved runs × 4 rounds, load 3.7 → 2.6, `mbench` as above):
- Lean malloc/free pair: 6.8–7.6 ns both before and after.
- Refill-heavy loop, steady rounds: 23.2–23.5 ns per pair both before and after.

## Chaining to an application's SIGSEGV/SIGBUS handler (SmashSigChain)

smash's fault handler chains every fault it does not own to the application's handler. HotSpot (signals_posix.cpp) installs its SIGSEGV/SIGBUS handlers after smash, saves the old handler sigaction reports as its chained handler (UseSignalChaining), calls it for a fault the VM does not recognize, and treats a return as "handled"; SIG_DFL there means "unexpected": the VM's crash reporter runs (hs_err). On master the old handler is smash's, and smash's compressor tick then takes SIGSEGV back (`FaultHandler::ensureInstalled`), recording HotSpot's handler as the one it chains to. A genuine JVM crash then goes smash -> HotSpot -> smash -> HotSpot ... (measured on the x86-64 test host, OpenJDK 25, with the Java fixes of #196/#197/#200 merged: 2.1 M chain lines in 60 s, no hs_err, killed; measured on macOS, Temurin 26: 1948 nested chains, then SIGILL, no hs_err). A crash before the take-back goes HotSpot -> smash -> SIG_DFL: SIGSEGV, no hs_err.

The fix (src/vm/fault_handler.h `AppDisposition`, `appSigaction`, `ChainScope`; the sigaction interposers in src/linux_syscall_wrappers.cpp and src/smash_heap.cpp):
- While smash's handler runs, sigaction for SIGSEGV/SIGBUS is served from a virtual disposition: the application's handler is recorded as the one smash chains to, not installed, and the old disposition reported is the one the application would have had without smash (SIG_DFL, or the handler before smash), never smash's. The kernel keeps running smash first.
- Chain-cycle breaker, for handlers installed behind the interposer (raw rt_sigaction as Go does without cgo, signal()): smash's handler entered again from inside its own chained call with the same siginfo takes the default action instead of chaining again.

`SmashSigChain.tla`: the application installs once (through sigaction, or behind the interposer with `Bypass`), the take-back can happen at any time, and one fault (smash's, the application's own, or neither's) is handled as a stack of handler frames with re-execution on return. Linux's dieOfFault (block the signal and return) and macOS's (terminate) are both modeled, and a HotSpot-like application (returns after a chained call) as well as one that goes to its fatal path after it (`Fallthrough`). Invariants: `Faithful` (every fault ends as without smash: smash and application faults served, an unowned fault reaches the application's fatal path if it installed a handler, else the process dies of the signal), `NoCycle` (no more than MaxDepth = 6 nested handler calls or MaxRefault = 2 re-executions), `TypeOK`.

| cfg | Virtual | CycleBreak | Bypass | TLC (`-deadlock`, 4 workers) |
|---|---|---|---|---|
| `_master_buggy` | no | no | no | Faithful violated (8-state trace: install, crash before the take-back, app -> smash -> SIG_DFL, the process dies of SIGSEGV) |
| `_master_cycle_buggy` | no | no | no | NoCycle violated (10-state trace: take-back, smash -> app -> smash ...) |
| `_fixed` (Linux), `_macos_fixed`, `_fallthrough_fixed` | yes | yes | no | no error (15 / 14 / 15 distinct states) |
| `_virtualonly_fixed` | yes | no | no | no error (15 distinct states): the virtual disposition alone suffices for sigaction |
| `_breakonly_buggy` | no | yes | no | Faithful violated (8-state trace): the breaker alone ends the cycle but the process dies without its crash report |
| `_breakonly_nocycle_fixed` | no | yes | no | NoCycle holds (42 distinct states) |
| `_bypass_nobreak_buggy` | yes | no | yes | NoCycle violated (10-state trace) |
| `_bypass_fixed`, `_bypass_macos_fixed` | yes | yes | yes | NoCycle holds (42 / 34 distinct states); Faithful cannot hold for a HotSpot-like handler installed behind the interposer (the process dies of the fault, without a crash report) |

`SmashSigChain.lean` (same state machine; any MaxDepth / MaxRefault within the stated bounds, any interleaving of the take-back):
- `fixed_safe`: with the virtual disposition and an application that installs through sigaction, for either platform, either application flavour, with or without the breaker, and MaxDepth >= 2, every reachable state is Faithful and NoCycle.
- `cb_noCycle`: with the breaker and MaxDepth >= 4, no reachable state cycles, for any install path and platform.
- `master_violates_faithful`, `master_cycles`: the two master traces.
- Axioms: `propext` only (the master traces: none). Checked with `~/.elan/bin/lean`, Lean 4.37.1.

Not modeled: several threads faulting at once (each fault's frames are on its own thread; the breaker's records are keyed by siginfo address), SA_RESETHAND (emulated in the handler), and the ring of published dispositions (a reader's copy is torn only after 16 publications during the copy).

Regression tests: `tests/signal_chain_cycle_test.cpp` (`test_signal_chain_cycle_{late,late_hotspot,early_hotspot,late_bus}` on both platforms, plus `raw_late{,_hotspot}` on Linux; `_nouffd` variants on Linux; `_nofix_fails` controls with `SMASH_SIGCHAIN_FIX=0`), and `tests/java_crash_report_test.cmake` (`test_java_crash_report_delay{0,5}{,_nofix_fails}`, when a JDK is installed).

## fork() behind another malloc (SmashForkForeign)

`SmashForkForeign.tla`: application threads that take the other allocator's lock and then smash's (its `mmap` under its own lock), a compressor tick that may take the allocator's lock (it creates threads), and the forking thread running prepare handlers in a given order. Checked: `ForkCompletes` (every fork that starts finishes) and `Snapshot` (both locks held by the forking thread, no tick running).

| cfg | prepare order | result |
|---|---|---|
| `_smashfirst_buggy` | smash, allocator (before) | `ForkCompletes` violated: the hang in Valkey's startup fork |
| `_nowait_buggy` | allocator, smash | violated: smash waits for a tick that waits for the allocator |
| `_fixed` | wait for the tick, allocator, smash (`src/linux_foreign_malloc.cpp`) | holds |

## The fork gate's bounded slot table (SmashForkGate)

`ForkGate` (src/util/fork_gate.h) has 128 slots. A thread inside a gated section can enter again: `pinWaitPage` holds the gate and calls `pinWaitIndex`, whose `tryEnter` nests; a fault taken inside a section enters from the handler. On master every entry claimed a free slot, and `claim()` waited (sched_yield) while there was none, `tryEnter` included. With 128 threads inside, each about to nest, none could claim and none left. Renaissance akka-uct on HotSpot in classic reclaim (`SMASH_UFFD=0 SMASH_TRACK_EXTERNAL=1`, the x86-64 test host): gdb found exactly 128 threads spinning in the nested claim under `pthread_cond_wait` / `pthread_mutex_lock` pins (`waitpin::GuardN::add`), 309 more in `ForkGate::enter` (pins and faults), and the coordinator spinning in `pinWaitIndex`'s `tryEnter`. The JVM used 195 CPUs, 83% of it system time, with no progress, until the harness killed it.

The fix: on a full table, an entry by a thread that already holds a slot (nested), or by an exempt (compressor) thread, goes in without a slot (`kNoSlot`, ignored by `leave`); a non-nested `tryEnter` returns -1 (the caller retries on a later tick); any other entry waits for a slot, holding nothing. A nested entry is safe without a slot because its outer slot keeps `close()` waiting; a compressor section is covered by `pauseForFork`'s wait for the tick (`SmashForkPause`). The full-table check costs nothing on the common path: `heldElsewhere` runs only after a full pass found no free slot.

`SmashForkGate.tla`: application threads (enter, closed check, nested entry, leave, leave), one compressor thread whose tick runs either a `tryEnter` section or a blocking exempt enter, and the forker (close, drain, wait for the tick, fork, open). Drain is one atomic check that every slot is free (close publishes `closed` before its scan and every entry checks it after claiming). Waiting is a disabled action. Invariants: `ForkSafe`, `InsideHolds`, `NestedNeverWaits`, `TryNeverWaits`, `TypeOK`; deadlock checking on.

| cfg | Fix | threads, K | TLC (4 workers) |
|---|---|---|---|
| `_master_buggy` | no | 2, 2 | NestedNeverWaits violated (7-state trace: both threads take a slot and nest) |
| `_master_try_buggy` | no | 2, 2 | TryNeverWaits violated (6-state trace) |
| `_master_deadlock_buggy` | no | 2, 2 | Deadlock reached (10-state trace: both threads at the nested entry holding both slots, the forker in Drain) |
| `_fixed` | yes | 3, 2 | no error (10,109 distinct states) |
| `_k1_fixed` | yes | 2, 1 | no error (533 distinct states) |

`SmashForkGate.lean` (application threads and the forker; any number of threads, any K):
- `reachable_forkSafe`: no thread is inside a section in a reachable state where fork() runs (inductive invariant `Inv`).
- `fixed_nested_enabled`: with the fix, a nested entry can always step, whether a slot is free or not.
- `master_nested_stuck`: on master, a thread at a nested entry on a full table stays there through every step.
- `master_all_stuck`: on master, if every slot is held by a thread at a nested entry, every slot is still held by the same thread at its nested entry after any step: the table never drains.
- Axioms: `propext` only (`fixed_nested_enabled`: none). Checked with `~/.elan/bin/lean`, Lean 4.37.1.

Not modeled: page locks (a holder waiting on a page lock that a thread outside the gate holds; every gated section takes its page lock after entering), and the slot-by-slot drain scan.

Regression tests: `tests/test_fork_gate_slots.cpp` (header-only; `nested`, `threads`, `outsider`, `close`). On master all four spin until `alarm()` kills them (SIGALRM, macOS and the x86-64 test host); with the fix all pass.

## EAGAIN on an external page's ioctl (SmashGateRetry)

While an event on ext_uffd_ is unread, the kernel fails every UFFDIO_COPY / ZEROPAGE / MOVE on it with EAGAIN (`ctx->mmap_changing`; `userfaultfd_copy` writes `copy = -EAGAIN`). The events are REMOVE (a discard of a registered range, including smash's own `MADV_DONTNEED` of its twin scratch `ext_twin_`), REMAP and UNMAP; the arena's uffd_ has no event features, so it never sees this. `SmashRawDiscard` assumes the protocol's answer: leave the shared section and retry; give up only if the thread was already in a section before the effect began (the reader needs the gate exclusively to read the event, so a retry inside an outer section never ends).

On master the "already in a section?" test was `gateNested()` asked inside the effect's own section (`uffdCopy`, `uffdMove`, `zeroFillObservedLocked`), where it is always true: every EAGAIN gave up at once. Measured on the x86-64 test host (Corretto 21, master plus logging, 8 G1 / JFR / Renaissance akka-uct runs that printed the message): all 151 failures logged (at most 40 per run) were on an external page, on the gated path, entered at gate depth 0. In the 54 logged with a twin counter, smash's own twin-scratch drop was in flight every time, and every REMOVE event read before them came from the twin (none named a tracked page). What a give-up costs:
- fault-path restore COPY: the page stays COMPRESSED with its blob, unlocked; the access re-faults and retries (benign, one "[smash] UFFDIO_COPY failed (errno 11, ...)" line, `uffd_copy_fail_`);
- prefetch / drain / pin settle: the page stays COMPRESSED (the whole-VMA fallback's /proc/self/mem write cannot fill a MISSING uffd page);
- reclaim MOVE out: the shadow is discarded (`noteMoveRefused`), wasted work;
- verify-mismatch MOVE back: `restoreScratchLocked`'s ~50 ms of COPY rounds hit the same EAGAIN, then abort() ("FATAL: uffd reclaim could not put page back"), if the reader is slower than that.

The fix asks `gateNested()` before entering the section.

`SmashGateRetry.tla`: NDisc discards, the reader (want exclusive, read every queued event, release), an app fault's restore COPY, the compressor's MOVE back with its fallback (MaxRound COPY rounds, then abort), and a thread whose effect is nested in an outer section of its own. A retry waits for mmc = 0. Deadlock checking on.

| cfg | Variant | result |
|---|---|---|
| `_master_buggy` | test inside the section | NoAbort violated (10-state trace: discard queued, MOVE back EAGAIN gives up, three fallback rounds before the reader reads), 1342 distinct states |
| `_masterapp_fixed` | master, AppData only | no error, 2892 distinct states (the fault-path give-up is benign) |
| `_fixed` | test before the section | no error, 1444 distinct states, depth 14 |
| `_nonest_buggy` | never give up | Deadlock reached (6-state trace: the nested thread waits for the reader inside its outer section) |

NDisc = 2, MaxRound = 3, Nested = TRUE. `TMPDIR=<scratch> ONLY=SmashGateRetry bash model/run_all.sh <tla2tools.jar> <logdir> 4`.

`SmashGateRetry.lean` (one discard; gate holders counted from the actors' program counters):
- `fixed_safe`: the MOVE back never aborts, and a restored page holds the blob (inductive invariant `Inv`).
- `fixed_no_stuck`: every reachable state is final or has a successor.
- `master_app_safe`: on master too a restored page holds the blob.
- `master_aborts`, `nonest_stuck`: the two traces.
- Axioms: `propext` only (`master_aborts`: none). Checked with `~/.elan/bin/lean`, Lean 4.37.1.

Not modeled: the page lock (each actor holds its own page's), several pages, the twin drop as a separate actor (it is a discard).

Regression tests: `tests/ext_eagain_test.cpp` (`test_ext_eagain_copy`, `test_ext_eagain_moveback`; hooks `rm_delay_us`, `ext_mismatch`, `ext_moved_cb`). On master `copy` prints "UFFDIO_COPY failed (errno 11, copy -11 ...)" and `moveback` aborts; with the fix both pass.

## Freeing the twin scratch's frames without an event (SmashTwinDrop)

An external page's reclaim MOVEs its frame into the twin scratch `ext_twin_`, which is registered on ext_uffd_ so that the MOVE fails EAGAIN while a raw mremap is in flight (`SmashRawRemap`). After the verify, smash freed the twin's frames with `madvise(MADV_DONTNEED)` of the registered range. Each such madvise queued a REMOVE event: it blocked the compressor until the reader had read it, and every COPY / ZEROPAGE / MOVE on ext_uffd_ (an app's restore of a compressed external page, another reclaim) failed EAGAIN meanwhile (#207: on HotSpot every REMOVE event read before an EAGAIN came from the twin).

`dropTwin` (compressor_thread.h) now unregisters the dropped range, madvises it (an unregistered range queues no event), and registers it again. Only the range's owner MOVEs into it (a fault slot's twin page, or the batch twin under `rbatch_busy_`), and it drops synchronously, so no MOVE into the range runs while it is unregistered. A failed REGISTER leaves the range unregistered: the next MOVE into it gets EINVAL, registers that page and retries once (`uffdMove`); if that fails too the shadow is discarded and the page stays live. The MOVE never falls back to the event-less uffd_. `SMASH_TWIN_UNREG=0` restores the old drop (A/B and the negative test).

Other ways considered (measured with a standalone microbenchmark on the x86-64 test host, a 64-page batch, 1000 batches, 3 interleaved runs each):
- `MADV_FREE`: still queues a REMOVE event (`madvise_dontneed_free` calls `userfaultfd_remove`), and leaves the frames mapped, so the next MOVE into the twin would fail EEXIST. Rejected.
- MOVE the frames back to a pool on uffd_ (per page, or one ranged MOVE), then madvise the pool: no event, but one TLB flush per page: 358 µs (per page) or 191 µs (ranged) per batch against 28 µs for the DONTNEED with its event (690-860 µs vs 39 µs with 16 busy threads). Rejected.
- Unregister / madvise / register: 25 µs per batch (34 µs with 16 busy threads), no event, no EAGAIN seen by a probe thread (against 1.3-4.3% of the probe's ioctls with the event). Chosen.
- Larger batches: fewer events, but each still blocks and opens the EAGAIN window, and the frames stay resident longer.
- The reader recognising the twin's events and reading them without the gate: unsafe, see `_readerskip_buggy`.

Measured on the x86-64 test host (3 interleaved runs per config; master vs this change; details in the PR): the twin's REMOVE events go to 0 (JLat ~10.9k per run, G1 ~3k, JFR ~4.2k, Redis 6.2 with bundled jemalloc ~24.6k), and EAGAINs on ext_uffd_ ioctls go to 0 (Redis: 13-14k to 16-101). Uncontended, latency, throughput and compressor CPU do not change measurably. With the JVM confined to 8 CPUs next to 8 busy loops, JLat's p99.9 goes from 9.7-14.7 ms to 68 µs, and its maximum from 124-769 ms to 13-17 ms. The reader thread waited for a CPU, and every app restore waited for it.

`SmashTwinDrop.tla`: one external page; the compressor (snapshot, gated MOVE out into the twin, verify, commit or gated MOVE back, unlock, free the twin's frame), the reader (gate exclusive across read() and the processing: re-key, removed_), the app (loads, stores, a gated restore on a fault), one raw DONTNEED of the compressed page, one raw mremap A -> B with a foreign mapping appearing at A. The zpend_ window is `SmashRawDiscard`'s, unchanged, and not repeated here (the discard starts while the page is compressed). Deadlock checking on (only the final state stutters).

| cfg | Variant | result |
|---|---|---|
| `_fixed` | unreg; the re-register may fail (RegFail); MaxW = MaxComp = 3 | no error, 128453 distinct states, depth 49 |
| `_noregfail_fixed` | unreg, every re-register succeeds | no error, 21977 distinct states, depth 37 |
| `_masterapp_fixed` | event (master), MaxW = MaxComp = 3 | no error, 214685 distinct states: master is safe, only slower |
| `_master_buggy` | event, NoSelfStall | NoSelfStall violated: an app restore meets EAGAIN while the only unread event is smash's own twin drop (9-state trace) |
| `_scratch_buggy` | a MOVE that finds the twin unregistered goes to the plain scratch on uffd_ | NoForeignTheft violated (16-state trace: a re-register fails, a raw mremap, the MOVE at the stale address) |
| `_async_buggy` | the twin's frames freed out of line (a batched / recycling dropper thread) | NoLostData violated (10-state trace: the frame the verify must MOVE back is freed first) |
| `_readerskip_buggy` | the reader reads without the gate while a twin drop is in flight | NoLostData violated (19-state trace: an app discard read in the same read() is flagged after a restore copied the pre-discard blob) |

`TMPDIR=<scratch> ONLY=SmashTwinDrop bash model/run_all.sh <tla2tools.jar> <logdir> 8` (TLC 2026.12.03).

`SmashTwinDrop.lean` (coarser: "some event unread" instead of the count; the read also wakes the issuer):
- `unreg_safe`: unreg with failing re-registers, every reachable state: no foreign theft, no lost write, no stale restore, no restore stalled by a twin drop (inductive invariant `Inv`, any number of reclaims, remaps and discards).
- `event_stall`, `scratch_theft`, `async_lost`, `readerskip_stale`: the four traces.
- Axioms: `propext` only (the traces: none). Checked with `~/.elan/bin/lean`, Lean 4.37.1.

Not modeled: several pages and batches (each batch range has one owner), the probe page of `vm::extChangeWait` (never in a dropped range), the VMA split and merge of the unregister / register.

Tests: `tests/ext_eagain_test.cpp` `twin_noevent` (three rounds of reclaim and restore, no app discard; the ctest fails on `remove_events on events=[1-9]` in the exit stats), `twin_noevent_nofix_fails` (`SMASH_TWIN_UNREG=0`, WILL_FAIL), `twin_regfail` (hook `twin_reg_fail`: the first 4 re-registers fail; data intact, the failures consumed).
