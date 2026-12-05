------------------------ MODULE SmashShadowReclaim ------------------------
(*
 * SmashShadowReclaim -- the DEFAULT deferred-reclaim lifecycle WITH DATA.
 *
 * Deferred reclaim (SMASH_DEFERRED_RECLAIM, default ON everywhere) splits
 * compression in two:
 *
 *   Phase 2 (compressPage, deferred branch, compressor_thread.h ~3088-3348,
 *   3690-3704): tryLock; CAS ACTIVE|ACTIVE_MONITORING -> COMPRESSING; make the
 *   page PROT_RW; memcpy snapshot of the LIVE, WRITABLE page; FixAv re-read
 *   verify; zeroFreeSlots (reads the span bitmap with NO slab lock, AFTER the
 *   memcpy); store blob; accessed_ := false; state COMPRESSED_SHADOW; unlock.
 *   The page is never write-protected while it is snapshotted.
 *
 *   Phase B (reclaimShadowRange / uffdReclaim / reclaimBatch, ~4470-4952):
 *   tryLock a SHADOW page, then
 *     uffd:    UFFDIO_MOVE the frame out to a scratch page (the arena page is
 *              MISSING: any app access faults and waits for the page lock),
 *              decompress, shadowMatches(scratch) -- memcpy then zeroFreeSlots
 *              (re-reads the bitmap) then memcmp -- match: drop scratch,
 *              COMPRESSED; mismatch: MOVE the frame back, drop blob, ACTIVE.
 *     classic: mprotect(PROT_READ), re-check state, decompress,
 *              shadowMatches(page), match: PROT_NONE, COMPRESSED, decommit;
 *              mismatch: PROT_RW, drop blob, ACTIVE.
 *   With uffd-wp the "written since snapshot" bit only short-cuts to DISCARD.
 *
 * The allocator does NOT exclude compression states any more
 * (span.h:282-312 classifySlotPage: page state is only a placement
 * preference; "the bitmap under the slab lock is the sole allocation truth"),
 * so a slot can be allocated / freed / written on a COMPRESSING or SHADOW page.
 *
 * The question this model answers: is the Phase B content compare what makes
 * the unprotected snapshot safe, and is any WRITE-TRACKING signal alone
 * (uffd-wp scan or soft-dirty) a sound basis for reclaim?
 *
 * Abstractions:
 *   - One page, slots Slots, values Vals (0 = zero). Per-page independence:
 *     every transition here holds this page's lock or is an app access to it.
 *   - Restore on fault is ATOMIC populate-then-accessible (procmem /
 *     UFFDIO_COPY); the split (macOS) restore is SmashRestoreRace's subject.
 *   - Memory is sequentially consistent (see README: ARM64 bitmap ordering
 *     is argued informally, not modeled).
 *   - The compressor is one process that runs ticks: Scan (tick-start write
 *     scan), then Phase B, then Phase 2, then TickEnd (soft-dirty clear).
 *
 * Variants (constants):
 *   PhaseB  \in {"uffd", "classic", "uffd_cmp_first", "classic_cmp_first",
 *                "track_only"}
 *            uffd / classic       = the shipped orderings
 *            *_cmp_first          = plausible buggy orderings: compare the
 *                                   live page BEFORE it is made unwritable
 *            track_only           = plausible buggy optimisation: reclaim iff
 *                                   the write-tracking bit says "not written",
 *                                   with NO content compare
 *   Tracking \in {"wpscan", "softdirty"}
 *            wpscan    = PAGEMAP_SCAN reports-and-re-protects atomically at
 *                        tick start (scanWrittenPages, x86 uffd-wp)
 *            softdirty = readSoftDirty at tick start, clear_refs at tick END
 *                        (tick() lines 7430-7517), e.g. arm64 without WP_ASYNC
 *
 * Invariant NoLostWrite: an app read of an allocated slot whose value the app
 * defined always returns the app's last write.
 *)
EXTENDS Integers, FiniteSets, TLC

CONSTANTS Slots, Vals, Threads, MaxOps, MaxComp, PhaseB, Tracking

U    == -9           \* allocated, never written since allocation
NONE == [s \in Slots |-> -1]  \* no blob (never equal to a page: values are >= 0)

VARIABLES
    st,        \* ACTIVE | MON | COMPRESSING | SHADOW | COMPRESSED
    acc,       \* RW | RO | NONE | MISSING   (kernel view of the arena page)
    mem,       \* physical bytes of the arena page (0 when dropped)
    blob,      \* compressed copy, or NONE
    snap,      \* compressor's scratch snapshot (page_buf)
    live,      \* Phase B's copy being compared (shadowMatches 'live' buffer)
    scratch,   \* uffd MOVE target frame
    free,      \* span bitmap: TRUE = free
    logical,   \* the app's view: last value written to an allocated slot
    lock,      \* "free" or the holder
    sd,        \* write-tracking bit (soft-dirty / !uffd-wp)
    accessed,  \* accessed_[page] as Phase B sees it
    lost,      \* ghost: an app read returned a value /= logical
    pc, tgt, wv, ops, comps, cs

vars == <<st, acc, mem, blob, snap, live, scratch, free, logical, lock, sd,
          accessed, lost, pc, tgt, wv, ops, comps, cs>>

Procs == Threads \cup {"comp"}
SlotSeq == CHOOSE f \in [1..Cardinality(Slots) -> Slots] :
              \A i, j \in 1..Cardinality(Slots) : i /= j => f[i] /= f[j]
NS == Cardinality(Slots)
Zero == [s \in Slots |-> 0]
Def(s) == ~free[s] /\ logical[s] /= U
Masked(page) == [s \in Slots |-> IF free[s] THEN 0 ELSE page[s]]

Init ==
    /\ st = "ACTIVE" /\ acc = "RW"
    /\ mem = Zero /\ blob = NONE /\ snap = Zero /\ live = Zero /\ scratch = Zero
    /\ free = [s \in Slots |-> TRUE]
    /\ logical = [s \in Slots |-> U]
    /\ lock = "free" /\ sd = FALSE /\ accessed = FALSE /\ lost = FALSE
    /\ pc = [p \in Procs |-> IF p = "comp" THEN "TStart" ELSE "Op"]
    /\ tgt = [p \in Threads |-> CHOOSE s \in Slots : TRUE]
    /\ wv = [p \in Threads |-> 0]
    /\ ops = [p \in Threads |-> 0]
    /\ comps = 0 /\ cs = 1

\* ---------------------------------------------------------------- app ----
\* Alloc / Free are under the slab lock, which is unrelated to the page lock:
\* they are atomic and ignore page state (classifySlotPage is a preference).
Alloc(t) == /\ pc[t] = "Op" /\ ops[t] < MaxOps
            /\ \E s \in Slots :
                 /\ free[s]
                 /\ free' = [free EXCEPT ![s] = FALSE]
                 /\ logical' = [logical EXCEPT ![s] = U]
            /\ ops' = [ops EXCEPT ![t] = @ + 1]
            /\ UNCHANGED <<st, acc, mem, blob, snap, live, scratch, lock, sd,
                           accessed, lost, pc, tgt, wv, comps, cs>>

Free(t) == /\ pc[t] = "Op" /\ ops[t] < MaxOps
           /\ \E s \in Slots : ~free[s] /\ free' = [free EXCEPT ![s] = TRUE]
           /\ ops' = [ops EXCEPT ![t] = @ + 1]
           /\ UNCHANGED <<st, acc, mem, blob, snap, live, scratch, logical, lock,
                          sd, accessed, lost, pc, tgt, wv, comps, cs>>

\* Choose a write or read on an allocated slot; it executes (or faults) next.
Pick(t) == /\ pc[t] = "Op" /\ ops[t] < MaxOps
           /\ \E s \in Slots, v \in Vals \cup {-1} :
                /\ ~free[s]
                /\ (v = -1 => logical[s] /= U)       \* -1 = read
                /\ tgt' = [tgt EXCEPT ![t] = s]
                /\ wv' = [wv EXCEPT ![t] = v]
           /\ ops' = [ops EXCEPT ![t] = @ + 1]
           /\ pc' = [pc EXCEPT ![t] = "Access"]
           /\ UNCHANGED <<st, acc, mem, blob, snap, live, scratch, free, logical,
                          lock, sd, accessed, lost, comps, cs>>

\* The hardware access. A write needs RW; a read needs RW or RO; anything
\* else faults into the handler (which retries the access afterwards). An
\* access to a slot freed meanwhile by another thread is a no-op (app UB).
Access(t) ==
    /\ pc[t] = "Access"
    /\ LET s == tgt[t]  v == wv[t] IN
       IF free[s] THEN
            /\ pc' = [pc EXCEPT ![t] = "Op"]
            /\ UNCHANGED <<st, acc, mem, blob, snap, live, scratch, free,
                           logical, lock, sd, accessed, lost, tgt, wv, ops, comps, cs>>
       ELSE IF v = -1 /\ acc \in {"RW", "RO"} THEN
            /\ lost' = (lost \/ (logical[s] /= U /\ mem[s] /= logical[s]))
            /\ pc' = [pc EXCEPT ![t] = "Op"]
            /\ UNCHANGED <<st, acc, mem, blob, snap, live, scratch, free,
                           logical, lock, sd, accessed, tgt, wv, ops, comps, cs>>
       ELSE IF v /= -1 /\ acc = "RW" THEN
            /\ mem' = [mem EXCEPT ![s] = v]
            /\ logical' = [logical EXCEPT ![s] = v]
            /\ sd' = TRUE                       \* PTE dirty / uffd-wp cleared
            /\ pc' = [pc EXCEPT ![t] = "Op"]
            /\ UNCHANGED <<st, acc, blob, snap, live, scratch, free, lock,
                           accessed, lost, tgt, wv, ops, comps, cs>>
       ELSE
            /\ pc' = [pc EXCEPT ![t] = "FLock"]
            /\ UNCHANGED <<st, acc, mem, blob, snap, live, scratch, free,
                           logical, lock, sd, accessed, lost, tgt, wv, ops, comps, cs>>

\* handleFaultImpl: blocking lock, then per-state handling (atomic restore).
FLock(t) == /\ pc[t] = "FLock" /\ lock = "free"
            /\ lock' = t /\ pc' = [pc EXCEPT ![t] = "FHandle"]
            /\ UNCHANGED <<st, acc, mem, blob, snap, live, scratch, free, logical,
                           sd, accessed, lost, tgt, wv, ops, comps, cs>>

FHandle(t) ==
    /\ pc[t] = "FHandle"
    /\ CASE st = "COMPRESSED" ->
              \* restorePageContents: bytes in place before accessible.
              /\ mem' = blob /\ acc' = "RW" /\ blob' = NONE /\ st' = "ACTIVE"
         [] st = "SHADOW" ->        \* discard the shadow, keep the live page
              /\ acc' = "RW" /\ blob' = NONE /\ st' = "ACTIVE" /\ mem' = mem
         [] st = "MON" ->
              /\ acc' = "RW" /\ st' = "ACTIVE" /\ UNCHANGED <<mem, blob>>
         [] OTHER ->                \* ACTIVE (Phase 3 race) / COMPRESSING (defensive)
              /\ acc' = "RW" /\ UNCHANGED <<st, mem, blob>>
    /\ lock' = "free"
    /\ pc' = [pc EXCEPT ![t] = "Access"]          \* retry the access
    /\ UNCHANGED <<snap, live, scratch, free, logical, sd, accessed, lost,
                   tgt, wv, ops, comps, cs>>

App(t) == Alloc(t) \/ Free(t) \/ Pick(t) \/ Access(t) \/ FLock(t) \/ FHandle(t)

\* ---------------------------------------------------------- compressor ----
CompUnch == <<free, logical, lost, tgt, wv, ops>>

\* Tick start: write scan into accessed_. wpscan: report-and-re-protect
\* atomically. softdirty: read now, clear at TickEnd.
TStart == /\ pc["comp"] = "TStart" /\ comps < MaxComp
          /\ accessed' = (accessed \/ sd)
          /\ sd' = IF Tracking = "wpscan" THEN FALSE ELSE sd
          /\ pc' = [pc EXCEPT !["comp"] = "BLock"]
          /\ UNCHANGED <<st, acc, mem, blob, snap, live, scratch, lock, comps, cs, CompUnch>>

\* Phase 3 (classic only, ACTIVE -> PROT_READ monitoring) is folded in as an
\* environment step of the compressor between ticks.
P3 == /\ pc["comp"] = "TStart" /\ PhaseB \in {"classic", "classic_cmp_first"}
      /\ st = "ACTIVE" /\ lock = "free"
      /\ st' = "MON" /\ acc' = "RO"
      /\ UNCHANGED <<mem, blob, snap, live, scratch, lock, sd, accessed, pc, comps, cs, CompUnch>>

\* ---- Phase B ----
BLock == /\ pc["comp"] = "BLock"
         /\ IF st = "SHADOW" /\ lock = "free"
              THEN /\ lock' = "comp"
                   /\ pc' = [pc EXCEPT !["comp"] =
                         CASE PhaseB = "track_only"        -> "BTrack"
                           [] PhaseB = "uffd"              -> "BMove"
                           [] PhaseB = "classic"           -> "BProt"
                           [] PhaseB = "uffd_cmp_first"    -> "BCopy"
                           [] PhaseB = "classic_cmp_first" -> "BCopy"]
              ELSE /\ pc' = [pc EXCEPT !["comp"] = "PLock"] /\ lock' = lock
         /\ cs' = 1
         /\ UNCHANGED <<st, acc, mem, blob, snap, live, scratch, sd, accessed, comps, CompUnch>>

\* uffd: MOVE the frame out; the arena page is MISSING.
BMove == /\ pc["comp"] = "BMove"
         /\ scratch' = mem /\ mem' = Zero /\ acc' = "MISSING"
         /\ pc' = [pc EXCEPT !["comp"] =
                     IF PhaseB = "uffd" THEN "BCopy" ELSE "BDecide"]
         /\ UNCHANGED <<st, blob, snap, live, lock, sd, accessed, comps, cs, CompUnch>>

\* classic: mprotect(PROT_READ) -- writes fault and wait for the lock.
BProt == /\ pc["comp"] = "BProt"
         /\ acc' = "RO"
         /\ pc' = [pc EXCEPT !["comp"] =
                     IF PhaseB = "classic" THEN "BCopy" ELSE "BDecide"]
         /\ UNCHANGED <<st, mem, blob, snap, live, scratch, lock, sd, accessed, comps, cs, CompUnch>>

\* shadowMatches part 1: memcpy(live, page). Reads scratch after a MOVE, the
\* arena page otherwise.
BCopy == /\ pc["comp"] = "BCopy"
         /\ live' = IF PhaseB = "uffd" THEN scratch ELSE mem
         /\ cs' = 1
         /\ pc' = [pc EXCEPT !["comp"] = "BMask"]
         /\ UNCHANGED <<st, acc, mem, blob, snap, scratch, lock, sd, accessed, comps, CompUnch>>

\* shadowMatches part 2: zeroFreeSlots(live) -- one bitmap read per slot,
\* no slab lock, so allocs/frees interleave.
BMask == /\ pc["comp"] = "BMask"
         /\ LET s == SlotSeq[cs] IN
              live' = IF free[s] THEN [live EXCEPT ![s] = 0] ELSE live
         /\ IF cs < NS
              THEN /\ cs' = cs + 1 /\ pc' = pc
              ELSE /\ cs' = cs
                   /\ pc' = [pc EXCEPT !["comp"] =
                         CASE PhaseB = "uffd"              -> "BDecide"
                           [] PhaseB = "classic"           -> "BDecide"
                           [] PhaseB = "uffd_cmp_first"    -> "BMove"
                           [] PhaseB = "classic_cmp_first" -> "BProt"]
         /\ UNCHANGED <<st, acc, mem, blob, snap, scratch, lock, sd, accessed, comps, CompUnch>>

\* Match: reclaim. Mismatch: keep the live page, drop the blob.
BDecide == /\ pc["comp"] = "BDecide"
           /\ IF live = blob
                THEN /\ st' = "COMPRESSED"
                     /\ IF PhaseB \in {"uffd", "uffd_cmp_first"}
                          THEN /\ acc' = "MISSING" /\ mem' = mem   \* drop scratch
                          ELSE /\ acc' = "NONE" /\ mem' = Zero     \* PROT_NONE, decommit
                     /\ blob' = blob
                ELSE /\ st' = "ACTIVE" /\ acc' = "RW" /\ blob' = NONE
                     /\ mem' = IF PhaseB \in {"uffd", "uffd_cmp_first"} THEN scratch ELSE mem
           /\ lock' = "free"
           /\ pc' = [pc EXCEPT !["comp"] = "PLock"]
           /\ UNCHANGED <<snap, live, scratch, sd, accessed, comps, cs, CompUnch>>

\* Buggy optimisation: trust the tracking bit, no compare.
BTrack == /\ pc["comp"] = "BTrack"
          /\ IF ~accessed
               THEN /\ st' = "COMPRESSED" /\ acc' = "MISSING" /\ mem' = Zero /\ blob' = blob
               ELSE /\ st' = "ACTIVE" /\ acc' = "RW" /\ blob' = NONE /\ mem' = mem
          /\ lock' = "free"
          /\ pc' = [pc EXCEPT !["comp"] = "PLock"]
          /\ UNCHANGED <<snap, live, scratch, sd, accessed, comps, cs, CompUnch>>

\* ---- Phase 2 (deferred compressPage) ----
PLock == /\ pc["comp"] = "PLock"
         /\ IF st \in {"ACTIVE", "MON"} /\ lock = "free"
              THEN /\ lock' = "comp" /\ st' = "COMPRESSING"
                   /\ acc' = "RW"                 \* unconditional PROT_RW (PR #55)
                   /\ cs' = 1
                   /\ pc' = [pc EXCEPT !["comp"] = "PSnap"]
              ELSE /\ UNCHANGED <<lock, st, acc, cs>>
                   /\ pc' = [pc EXCEPT !["comp"] = "TEnd"]
         /\ UNCHANGED <<mem, blob, snap, live, scratch, sd, accessed, comps, CompUnch>>

\* memcpy(page_buf, page) one slot at a time; the page stays writable.
PSnap == /\ pc["comp"] = "PSnap"
         /\ LET s == SlotSeq[cs] IN snap' = [snap EXCEPT ![s] = mem[s]]
         /\ IF cs < NS THEN /\ cs' = cs + 1 /\ pc' = pc
                       ELSE /\ cs' = 1 /\ pc' = [pc EXCEPT !["comp"] = "PVerify"]
         /\ UNCHANGED <<st, acc, mem, blob, live, scratch, lock, sd, accessed, comps, CompUnch>>

\* FixAv re-read: abort if the page changed during the memcpy.
PVerify == /\ pc["comp"] = "PVerify"
           /\ IF mem /= snap
                THEN /\ st' = "ACTIVE" /\ lock' = "free"
                     /\ pc' = [pc EXCEPT !["comp"] = "TEnd"]
                ELSE /\ UNCHANGED <<st, lock>>
                     /\ pc' = [pc EXCEPT !["comp"] = "PZero"]
           /\ UNCHANGED <<acc, mem, blob, snap, live, scratch, sd, accessed, comps, cs, CompUnch>>

\* zeroFreeSlots(page_buf): bitmap read per slot, after the memcpy.
PZero == /\ pc["comp"] = "PZero"
         /\ LET s == SlotSeq[cs] IN
              snap' = IF free[s] THEN [snap EXCEPT ![s] = 0] ELSE snap
         /\ IF cs < NS THEN /\ cs' = cs + 1 /\ pc' = pc
                       ELSE /\ cs' = cs /\ pc' = [pc EXCEPT !["comp"] = "PStore"]
         /\ UNCHANGED <<st, acc, mem, blob, live, scratch, lock, sd, accessed, comps, CompUnch>>

\* Store the blob (or fail the ratio gate). accessed_ := false (line 3703).
PStore == /\ pc["comp"] = "PStore"
          /\ \/ /\ blob' = snap /\ st' = "SHADOW" /\ accessed' = FALSE
             \/ /\ blob' = blob /\ st' = "ACTIVE" /\ accessed' = accessed
          /\ lock' = "free"
          /\ pc' = [pc EXCEPT !["comp"] = "TEnd"]
          /\ UNCHANGED <<acc, mem, snap, live, scratch, sd, comps, cs, CompUnch>>

\* Tick end: clear_refs in soft-dirty mode (after Phase 2).
TEnd == /\ pc["comp"] = "TEnd"
        /\ sd' = IF Tracking = "softdirty" THEN FALSE ELSE sd
        /\ comps' = comps + 1
        /\ pc' = [pc EXCEPT !["comp"] = "TStart"]
        /\ UNCHANGED <<st, acc, mem, blob, snap, live, scratch, lock, accessed, cs, CompUnch>>

Comp == TStart \/ P3 \/ BLock \/ BMove \/ BProt \/ BCopy \/ BMask \/ BDecide
        \/ BTrack \/ PLock \/ PSnap \/ PVerify \/ PZero \/ PStore \/ TEnd

\* Finished: everyone idle with no work left -> stutter (no deadlock report).
Done == /\ \A t \in Threads : pc[t] = "Op" /\ ops[t] >= MaxOps
        /\ pc["comp"] = "TStart" /\ comps >= MaxComp
        /\ UNCHANGED vars

Next == (\E t \in Threads : App(t)) \/ Comp \/ Done
Spec == Init /\ [][Next]_vars

\* ---------------------------------------------------------- properties ----
NoLostWrite == ~lost

\* The inductive core (proved for all slots/values in SmashShadowReclaim.lean):
\*  - an accessible page holds every defined slot's logical value;
\*  - a COMPRESSED page's blob does;
\*  - a MOVEd-out SHADOW page's scratch frame does.
CoherenceInv ==
    /\ acc \in {"RW", "RO"} => \A s \in Slots : Def(s) => mem[s] = logical[s]
    /\ st = "COMPRESSED"    => \A s \in Slots : Def(s) => blob[s] = logical[s]
    /\ (st = "SHADOW" /\ acc = "MISSING") =>
           \A s \in Slots : Def(s) => scratch[s] = logical[s]

TypeOK == /\ st \in {"ACTIVE", "MON", "COMPRESSING", "SHADOW", "COMPRESSED"}
          /\ acc \in {"RW", "RO", "NONE", "MISSING"}
          /\ lock \in Procs \cup {"free"}
=============================================================================
