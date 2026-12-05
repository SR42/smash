------------------------- MODULE SmashUffdMoveBack -------------------------
(*
 * SmashUffdMoveBack -- the uffd Phase B verify-MISMATCH error path.
 *
 * uffdReclaim (compressor_thread.h ~4470-4522) and reclaimBatch (~4527-4604),
 * master 84f0bb9, page lock held throughout:
 *
 *   moved = uffdMove(scratch, page)       arena page MISSING, frame in scratch
 *   decompress blob; shadowMatches(scratch)
 *   match:    drop scratch, state COMPRESSED
 *   mismatch: if (!uffdMove(page, scratch)) {          // MOVE back
 *                 uffdCopy(page, scratch);             // result IGNORED
 *                 uffdDrop(scratch); }                 // reclaimBatch: the
 *                                                      // batch MADV_DONTNEED
 *                                                      // of the scratch run
 *             releaseBlob; state ACTIVE; unlock
 *
 * If both the MOVE back and the COPY fail, the only copy of the live data
 * (the scratch frame) is discarded and the arena page is left MISSING in
 * state ACTIVE; the next access takes handleFault's ACTIVE case, which
 * uffdResolve()s it with the ZERO page. Neither syscall is expected to fail
 * for a MISSING destination, but nothing excludes it (ENOMEM, a raced
 * populate -> EEXIST, EAGAIN exhaustion in uffdCopy's 64 tries).
 *
 * Syscall failures are nondeterministic (at most MaxFail of them).
 *
 * Variant:
 *   "master" -- the code above (BUGGY).
 *   "retry"  -- FIXED: never drop the scratch frame before the arena page is
 *               present: on double failure keep the lock and retry MOVE/COPY.
 *   "park"   -- FIXED (non-blocking): on double failure release the blob,
 *               keep the scratch frame, mark the page PARKED and unlock; the
 *               fault handler (and the next Phase B) install the page from
 *               the kept scratch frame (UFFDIO_COPY, retried).
 *
 * NoDataLoss: every app load returns the app's last store.
 * DataExists (ghost, inductive core): the logical value always lives in the
 *   present arena page, in the kept scratch frame, or in a COMPRESSED blob.
 *)
EXTENDS Integers, TLC

CONSTANTS Variant, MaxFail, MaxW, MaxComp

NONE == -1

VARIABLES st,        \* "ACTIVE" | "SHADOW" | "COMPRESSED" | "PARKED"
          present,   \* arena page has a frame (else MISSING)
          arena,     \* value in the arena frame (meaningful if present)
          scratch,   \* value in the scratch frame, NONE = no frame
          blob,      \* blob value, NONE = released
          lock,      \* "free" | "comp" | "app"
          logical,   \* app's last store
          lost,      \* ghost
          fails, writes, comps, cpc, apc

vars == <<st, present, arena, scratch, blob, lock, logical, lost, fails, writes,
          comps, cpc, apc>>

Init == /\ st = "ACTIVE" /\ present = TRUE /\ arena = 0 /\ scratch = NONE
        /\ blob = NONE /\ lock = "free" /\ logical = 0 /\ lost = FALSE
        /\ fails = 0 /\ writes = 0 /\ comps = 0 /\ cpc = "idle" /\ apc = "idle"

\* A syscall that may fail (bounded).
CanFail == fails < MaxFail

\* ------------------------------------------------------------------ app ---
AppWrite == /\ apc = "idle" /\ present /\ writes < MaxW
            /\ arena' = logical + 1 /\ logical' = logical + 1
            /\ writes' = writes + 1
            /\ UNCHANGED <<st, present, scratch, blob, lock, lost, fails, comps, cpc, apc>>
AppRead == /\ apc = "idle" /\ present
           /\ lost' = (lost \/ arena /= logical)
           /\ UNCHANGED <<st, present, arena, scratch, blob, lock, logical, fails,
                          writes, comps, cpc, apc>>
\* Access to a MISSING page: SIGBUS -> handleFault, blocking page lock.
AppFault == /\ apc = "idle" /\ ~present /\ lock = "free"
            /\ lock' = "app" /\ apc' = "handle"
            /\ UNCHANGED <<st, present, arena, scratch, blob, logical, lost, fails,
                           writes, comps, cpc>>
AppHandle ==
    /\ apc = "handle"
    /\ CASE st = "COMPRESSED" ->               \* restorePageContents: UFFDIO_COPY
              /\ present' = TRUE /\ arena' = blob /\ blob' = NONE /\ st' = "ACTIVE"
              /\ UNCHANGED scratch
         [] st = "PARKED" ->                   \* fix "park": install kept frame
              /\ present' = TRUE /\ arena' = scratch /\ scratch' = NONE
              /\ st' = "ACTIVE" /\ UNCHANGED blob
         [] OTHER ->                           \* ACTIVE: uffdResolve -> ZERO page
              /\ present' = TRUE /\ arena' = 0 /\ UNCHANGED <<st, blob, scratch>>
    /\ lock' = "free" /\ apc' = "idle"
    /\ UNCHANGED <<logical, lost, fails, writes, comps, cpc>>

\* ----------------------------------------------------------- compressor ---
\* Phase 2 (deferred): snapshot -> SHADOW (data correctness of this step is
\* SmashShadowReclaim's subject; here the blob is the value at snapshot).
Compress == /\ cpc = "idle" /\ comps < MaxComp /\ st = "ACTIVE" /\ present
            /\ lock = "free"
            /\ blob' = arena /\ st' = "SHADOW" /\ comps' = comps + 1
            /\ UNCHANGED <<present, arena, scratch, lock, logical, lost, fails,
                           writes, cpc, apc>>
\* Phase B: tryLock a SHADOW page and MOVE it out (MOVE out assumed to succeed;
\* a refused MOVE leaves the page untouched: noteMoveRefused).
BMove == /\ cpc = "idle" /\ st = "SHADOW" /\ lock = "free"
         /\ lock' = "comp" /\ scratch' = arena /\ present' = FALSE
         /\ cpc' = "compare"
         /\ UNCHANGED <<st, arena, blob, logical, lost, fails, writes, comps, apc>>
BCompare == /\ cpc = "compare"
            /\ IF scratch = blob
                 THEN /\ scratch' = NONE /\ st' = "COMPRESSED" /\ lock' = "free"
                      /\ cpc' = "idle"
                 ELSE /\ UNCHANGED <<scratch, st, lock>> /\ cpc' = "moveback"
            /\ UNCHANGED <<present, arena, blob, logical, lost, fails, writes, comps, apc>>
\* MOVE back: success, or (bounded) failure -> COPY.
BMoveBack == /\ cpc = "moveback"
             /\ \/ /\ present' = TRUE /\ arena' = scratch /\ scratch' = NONE
                   /\ cpc' = "finish" /\ fails' = fails
                \/ /\ CanFail /\ fails' = fails + 1 /\ cpc' = "copy"
                   /\ UNCHANGED <<present, arena, scratch>>
             /\ UNCHANGED <<st, blob, lock, logical, lost, writes, comps, apc>>
\* COPY: success, or failure. master drops the scratch frame either way.
BCopy == /\ cpc = "copy"
         /\ \/ /\ present' = TRUE /\ arena' = scratch /\ scratch' = NONE
               /\ cpc' = "finish" /\ fails' = fails
            \/ /\ CanFail /\ fails' = fails + 1
               /\ CASE Variant = "master" ->
                         /\ scratch' = NONE /\ cpc' = "finish"   \* uffdDrop(scratch)
                    [] Variant = "retry" ->
                         /\ scratch' = scratch /\ cpc' = "moveback"
                    [] Variant = "park" ->
                         /\ scratch' = scratch /\ cpc' = "park"
               /\ UNCHANGED <<present, arena>>
         /\ UNCHANGED <<st, blob, lock, logical, lost, writes, comps, apc>>
\* releaseBlob; state ACTIVE; unlock.
BFinish == /\ cpc = "finish"
           /\ blob' = NONE /\ st' = "ACTIVE" /\ lock' = "free" /\ cpc' = "idle"
           /\ UNCHANGED <<present, arena, scratch, logical, lost, fails, writes, comps, apc>>
\* fix "park": blob released, scratch kept, page PARKED, unlock.
BPark == /\ cpc = "park"
         /\ blob' = NONE /\ st' = "PARKED" /\ lock' = "free" /\ cpc' = "idle"
         /\ UNCHANGED <<present, arena, scratch, logical, lost, fails, writes, comps, apc>>
\* fix "park": a later Phase B installs the kept frame (UFFDIO_COPY, retried).
BUnpark == /\ cpc = "idle" /\ st = "PARKED" /\ lock = "free"
           /\ present' = TRUE /\ arena' = scratch /\ scratch' = NONE /\ st' = "ACTIVE"
           /\ UNCHANGED <<blob, lock, logical, lost, fails, writes, comps, cpc, apc>>

Done == /\ cpc = "idle" /\ apc = "idle" /\ UNCHANGED vars

Next == AppWrite \/ AppRead \/ AppFault \/ AppHandle \/ Compress \/ BMove
        \/ BCompare \/ BMoveBack \/ BCopy \/ BFinish \/ BPark \/ BUnpark \/ Done
Spec == Init /\ [][Next]_vars

NoDataLoss == ~lost
DataExists == \/ present /\ arena = logical
              \/ scratch = logical
              \/ st = "COMPRESSED" /\ blob = logical
=============================================================================
