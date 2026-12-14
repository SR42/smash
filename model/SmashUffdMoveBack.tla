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
 *   "chain159" -- #159 as merged (36e52015), restoreScratchLocked: MOVE back;
 *               then up to MaxRound rounds of
 *                 1. UFFDIO_COPY;
 *                 2. pwrite(/proc/self/mem) (only works if the page is present);
 *                 3. mprotect(NONE); UFFDIO_ZEROPAGE; pwrite; mprotect(RW)
 *                    -- the RW is applied even when the ZEROPAGE succeeded
 *                    and the pwrite failed ("if (protect RW) { if (ok) break; }"),
 *                    exposing the ZERO page to unlocked app threads until a
 *                    later round overwrites it; if that mprotect(RW) fails
 *                    the page stays PROT_NONE (prot_none_ = 1);
 *               and abort() after the last round.
 *   "chain169" -- PR #169 (fix/uffd-failsafe-step3 d00da021): once step 3
 *               has made the page PROT_NONE it stays PROT_NONE (sticky
 *               `none`, prot_none_ = 1); every later step works on it
 *               (UFFDIO_COPY needs no access, /proc/self/mem uses FOLL_FORCE);
 *               with `none` set, step 3 is just ZEROPAGE + pwrite; mprotect(RW)
 *               runs ONCE after the loop, and if it fails the page stays
 *               PROT_NONE and the fault path unprotects it on the next access.
 *   "chain159fix" -- as chain159, but step 3 makes the page RW only once
 *               the data is in place (otherwise it stays PROT_NONE).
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

CONSTANTS Variant, MaxFail, MaxW, MaxComp, MaxRound

NONE == -1

VARIABLES st,        \* "ACTIVE" | "SHADOW" | "COMPRESSED" | "PARKED"
          present,   \* arena page has a frame (else MISSING)
          arena,     \* value in the arena frame (meaningful if present)
          scratch,   \* value in the scratch frame, NONE = no frame
          blob,      \* blob value, NONE = released
          lock,      \* "free" | "comp" | "app"
          logical,   \* app's last store
          lost,      \* ghost
          fails, writes, comps, cpc, apc,
          prot,      \* arena page protection: "RW" | "NONE"
          ok,        \* chain159 step 3: data written into the zero page
          round,     \* chain159 round counter
          none       \* chain169: step 3 made the page PROT_NONE (sticky)

vars == <<st, present, arena, scratch, blob, lock, logical, lost, fails, writes,
          comps, cpc, apc, prot, ok, round, none>>

Init == /\ st = "ACTIVE" /\ present = TRUE /\ arena = 0 /\ scratch = NONE
        /\ blob = NONE /\ lock = "free" /\ logical = 0 /\ lost = FALSE
        /\ fails = 0 /\ writes = 0 /\ comps = 0 /\ cpc = "idle" /\ apc = "idle"
        /\ prot = "RW" /\ ok = FALSE /\ round = 0 /\ none = FALSE

\* A syscall that may fail (bounded).
CanFail == fails < MaxFail

\* ------------------------------------------------------------------ app ---
AppWrite == /\ apc = "idle" /\ cpc /= "aborted" /\ present /\ prot = "RW" /\ writes < MaxW
            /\ arena' = logical + 1 /\ logical' = logical + 1
            /\ writes' = writes + 1
            /\ UNCHANGED <<st, present, scratch, blob, lock, lost, fails, comps, cpc, apc, prot, ok, round, none>>
AppRead == /\ apc = "idle" /\ cpc /= "aborted" /\ present /\ prot = "RW"
           /\ lost' = (lost \/ arena /= logical)
           /\ UNCHANGED <<st, present, arena, scratch, blob, lock, logical, fails,
                          writes, comps, cpc, apc, prot, ok, round, none>>
\* Access to a MISSING page (SIGBUS) or a PROT_NONE page (SIGSEGV) ->
\* handleFault, blocking page lock.
AppFault == /\ apc = "idle" /\ cpc /= "aborted" /\ (~present \/ prot = "NONE") /\ lock = "free"
            /\ lock' = "app" /\ apc' = "handle"
            /\ UNCHANGED <<st, present, arena, scratch, blob, logical, lost, fails,
                           writes, comps, cpc, prot, ok, round, none>>
AppHandle ==
    /\ apc = "handle"
    /\ CASE st = "COMPRESSED" ->               \* restorePageContents: UFFDIO_COPY
              /\ present' = TRUE /\ arena' = blob /\ blob' = NONE /\ st' = "ACTIVE"
              /\ prot' = "RW" /\ UNCHANGED scratch
         [] st = "PARKED" ->                   \* fix "park": install kept frame
              /\ present' = TRUE /\ arena' = scratch /\ scratch' = NONE
              /\ st' = "ACTIVE" /\ prot' = "RW" /\ UNCHANGED blob
         [] ~present ->                        \* ACTIVE + MISSING: uffdResolve -> ZERO page
              /\ present' = TRUE /\ arena' = 0 /\ prot' = "RW"
              /\ UNCHANGED <<st, blob, scratch>>
         [] OTHER ->                           \* ACTIVE + PROT_NONE (prot_none_): unprotect
              /\ prot' = "RW" /\ UNCHANGED <<st, blob, scratch, present, arena>>
    /\ lock' = "free" /\ apc' = "idle"
    /\ UNCHANGED <<logical, lost, fails, writes, comps, cpc, ok, round, none>>

\* ----------------------------------------------------------- compressor ---
\* Phase 2 (deferred): snapshot -> SHADOW (data correctness of this step is
\* SmashShadowReclaim's subject; here the blob is the value at snapshot).
Compress == /\ cpc = "idle" /\ comps < MaxComp /\ st = "ACTIVE" /\ present
            /\ lock = "free"
            /\ blob' = arena /\ st' = "SHADOW" /\ comps' = comps + 1
            /\ UNCHANGED <<present, arena, scratch, lock, logical, lost, fails,
                           writes, cpc, apc, prot, ok, round, none>>
\* Phase B: tryLock a SHADOW page and MOVE it out (MOVE out assumed to succeed;
\* a refused MOVE leaves the page untouched: noteMoveRefused).
BMove == /\ cpc = "idle" /\ st = "SHADOW" /\ lock = "free"
         /\ lock' = "comp" /\ scratch' = arena /\ present' = FALSE
         /\ cpc' = "compare"
         /\ UNCHANGED <<st, arena, blob, logical, lost, fails, writes, comps, apc, prot, ok, round, none>>
BCompare == /\ cpc = "compare"
            /\ IF scratch = blob
                 THEN /\ scratch' = NONE /\ st' = "COMPRESSED" /\ lock' = "free"
                      /\ cpc' = "idle"
                 ELSE /\ UNCHANGED <<scratch, st, lock>> /\ cpc' = "moveback"
            /\ UNCHANGED <<present, arena, blob, logical, lost, fails, writes, comps, apc, prot, ok, round, none>>
\* MOVE back: success, or (bounded) failure -> COPY.
BMoveBack == /\ cpc = "moveback"
             /\ \/ /\ present' = TRUE /\ arena' = scratch /\ scratch' = NONE
                   /\ cpc' = "finish" /\ fails' = fails
                \/ /\ CanFail /\ fails' = fails + 1
                   /\ cpc' = IF Variant \in {"chain159", "chain159fix", "chain169"} THEN "r_copy" ELSE "copy"
                   /\ UNCHANGED <<present, arena, scratch>>
             /\ UNCHANGED <<st, blob, lock, logical, lost, writes, comps, apc, prot, ok, round, none>>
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
         /\ UNCHANGED <<st, blob, lock, logical, lost, writes, comps, apc, prot, ok, round, none>>

\* ---- #159 restoreScratchLocked (36e52015), page lock held throughout ----
CU == <<st, blob, lock, logical, lost, writes, comps, apc>>
\* 1. UFFDIO_COPY: fills a MISSING page; EEXIST if present.
RCopy == /\ cpc = "r_copy"
         /\ IF ~present
              THEN \/ /\ present' = TRUE /\ arena' = scratch /\ scratch' = NONE
                      /\ cpc' = (IF Variant = "chain169" THEN "r_final" ELSE "finish") /\ UNCHANGED fails
                   \/ /\ CanFail /\ fails' = fails + 1 /\ cpc' = "r_self"
                      /\ UNCHANGED <<present, arena, scratch>>
              ELSE /\ cpc' = "r_self" /\ UNCHANGED <<present, arena, scratch, fails>>
         /\ UNCHANGED <<prot, ok, round, none>> /\ UNCHANGED CU
\* 2. pwrite(/proc/self/mem): overwrites a PRESENT page (FOLL_FORCE, any prot);
\*    a MISSING page makes it fail (EFAULT).
RSelf == /\ cpc = "r_self"
         /\ IF present
              THEN \/ /\ arena' = scratch /\ cpc' = (IF Variant = "chain169" THEN "r_final" ELSE "finish")
                      /\ UNCHANGED fails
                   \/ /\ CanFail /\ fails' = fails + 1 /\ cpc' = "r_p3" /\ UNCHANGED arena
              ELSE /\ cpc' = "r_p3" /\ UNCHANGED <<arena, fails>>
         /\ UNCHANGED <<present, scratch, prot, ok, round, none>> /\ UNCHANGED CU
\* 3a. mprotect(NONE) (may fail: VMA cap) -> else next round.
RP3Prot == /\ cpc = "r_p3"
           /\ IF Variant = "chain169" /\ none
                THEN /\ cpc' = "r_p3res" /\ UNCHANGED <<prot, fails, none>>  \* already PROT_NONE
                ELSE \/ /\ prot' = "NONE" /\ cpc' = "r_p3res" /\ UNCHANGED fails
                        /\ none' = (Variant = "chain169")
                     \/ /\ CanFail /\ fails' = fails + 1 /\ cpc' = "r_next"
                        /\ UNCHANGED <<prot, none>>
           /\ UNCHANGED <<present, arena, scratch, ok, round>> /\ UNCHANGED CU
\* 3b. uffdResolve: ZEROPAGE a MISSING page (EEXIST = already present = ok).
RP3Res == /\ cpc = "r_p3res"
          /\ IF ~present
               THEN \/ /\ present' = TRUE /\ arena' = 0 /\ cpc' = "r_p3self" /\ UNCHANGED <<fails, ok>>
                    \/ /\ CanFail /\ fails' = fails + 1 /\ ok' = FALSE /\ cpc' = "r_p3unprot"
                       /\ UNCHANGED <<present, arena>>
               ELSE /\ cpc' = "r_p3self" /\ UNCHANGED <<present, arena, fails, ok>>
          /\ UNCHANGED <<scratch, prot, round, none>> /\ UNCHANGED CU
\* 3c. pwrite(/proc/self/mem) into the (now present) page.
RP3Self == /\ cpc = "r_p3self"
           /\ \/ /\ arena' = scratch /\ ok' = TRUE /\ UNCHANGED fails
              \/ /\ CanFail /\ fails' = fails + 1 /\ ok' = FALSE /\ UNCHANGED arena
           /\ cpc' = "r_p3unprot"
           /\ UNCHANGED <<present, scratch, prot, round, none>> /\ UNCHANGED CU
\* 3d. mprotect(RW). chain159 does it even if !ok; chain159fix only if ok.
RP3Unprot == /\ cpc = "r_p3unprot" /\ Variant /= "chain169"
             /\ \/ /\ (ok \/ Variant = "chain159")
                   /\ prot' = "RW" /\ UNCHANGED fails
                \/ /\ ~ok /\ Variant = "chain159fix" /\ UNCHANGED <<prot, fails>>
                \/ /\ CanFail /\ fails' = fails + 1 /\ UNCHANGED prot  \* stays NONE (prot_none_ = 1)
             /\ cpc' = IF ok THEN "finish_copied" ELSE "r_next"
             /\ UNCHANGED <<present, arena, scratch, ok, round, none>> /\ UNCHANGED CU
\* chain169: no mprotect inside the loop: done if the data is in place.
RP3Done169 == /\ cpc = "r_p3unprot" /\ Variant = "chain169"
              /\ cpc' = IF ok THEN "finish_copied" ELSE "r_next"
              /\ UNCHANGED <<present, arena, scratch, prot, ok, round, fails, none>> /\ UNCHANGED CU
\* chain169: after the loop, mprotect(RW) once if step 3 protected the page;
\* if it FAILS (VMA cap) the page stays PROT_NONE (prot_none_ set) and the
\* next access faults and is unprotected by the fault path (AppHandle OTHER).
RFinal == /\ cpc = "r_final"
          /\ \/ /\ none /\ prot' = "RW" /\ UNCHANGED fails
             \/ /\ none /\ CanFail /\ fails' = fails + 1 /\ UNCHANGED prot
             \/ /\ ~none /\ UNCHANGED <<prot, fails>>
          /\ cpc' = "finish"
          /\ UNCHANGED <<present, arena, scratch, ok, round, none>> /\ UNCHANGED CU
\* The data is in the page by copy: the caller drops the scratch frame.
RCopied == /\ cpc = "finish_copied" /\ scratch' = NONE
           /\ cpc' = (IF Variant = "chain169" THEN "r_final" ELSE "finish")
           /\ UNCHANGED <<present, arena, prot, ok, round, fails, none>> /\ UNCHANGED CU
RNext == /\ cpc = "r_next"
         /\ IF round + 1 < MaxRound
              THEN /\ round' = round + 1 /\ cpc' = "r_copy"
              ELSE /\ cpc' = "aborted" /\ UNCHANGED round      \* abort(): no silent loss
         /\ UNCHANGED <<present, arena, scratch, prot, ok, fails, none>> /\ UNCHANGED CU

\* releaseBlob; state ACTIVE; unlock.
BFinish == /\ cpc = "finish"
           /\ blob' = NONE /\ st' = "ACTIVE" /\ lock' = "free" /\ cpc' = "idle" /\ none' = FALSE
           /\ UNCHANGED <<present, arena, scratch, logical, lost, fails, writes, comps, apc, prot, ok, round>>
\* fix "park": blob released, scratch kept, page PARKED, unlock.
BPark == /\ cpc = "park"
         /\ blob' = NONE /\ st' = "PARKED" /\ lock' = "free" /\ cpc' = "idle"
         /\ UNCHANGED <<present, arena, scratch, logical, lost, fails, writes, comps, apc, prot, ok, round, none>>
\* fix "park": a later Phase B installs the kept frame (UFFDIO_COPY, retried).
BUnpark == /\ cpc = "idle" /\ st = "PARKED" /\ lock = "free"
           /\ present' = TRUE /\ arena' = scratch /\ scratch' = NONE /\ st' = "ACTIVE"
           /\ UNCHANGED <<blob, lock, logical, lost, fails, writes, comps, cpc, apc, prot, ok, round, none>>

Done == /\ ((cpc = "idle" /\ apc = "idle") \/ cpc = "aborted") /\ UNCHANGED vars

Next == AppWrite \/ AppRead \/ AppFault \/ AppHandle \/ Compress \/ BMove
        \/ BCompare \/ BMoveBack \/ BCopy \/ BFinish \/ BPark \/ BUnpark \/ Done
        \/ RCopy \/ RSelf \/ RP3Prot \/ RP3Res \/ RP3Self \/ RP3Unprot \/ RCopied \/ RNext
        \/ RP3Done169 \/ RFinal
Spec == Init /\ [][Next]_vars

NoDataLoss == ~lost
DataExists == \/ cpc = "aborted"
              \/ present /\ arena = logical
              \/ scratch = logical
              \/ st = "COMPRESSED" /\ blob = logical
=============================================================================
