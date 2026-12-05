---------------------------- MODULE SmashForkRestore ----------------------------
(*
 * SmashForkRestore -- fork() vs an in-flight decompress-on-fault restore,
 * one page P. Companion: SmashForkRestore.lean.
 *
 * The race (found 2026-12-04, audit model/2026-12-audit), master c4cf368:
 *   1. app thread T faults on COMPRESSED P after uffdPrepareFork's scan
 *      (compressor_thread.h:824-858) has passed P (classic mode: there is no
 *      scan at all);
 *   2. handleFault restores the bytes (restorePageContents: UFFDIO_COPY /
 *      pwrite /proc/self/mem) and P is now present and RW;
 *   3. T then blocks in releaseBlob on a CompressStore shard lock that the
 *      forking thread's atfork prepare holds (SmashHeap::lock ->
 *      compress_store_.lockForFork), BEFORE compressed_[P] = {} / ACTIVE;
 *   4. fork(): the child inherits P RW + correct bytes, but state COMPRESSED
 *      and the blob (or an EMPTY entry if T got past compressed_ = {});
 *   5. the child writes P (no fault: it is RW);
 *   6. a later child restore of P that does not come from a fault on P --
 *      prefetch from a neighbour fault, pinWaitPage -> settlePinnedLocked ->
 *      restoreCompressedLocked, makeInert -- installs the STALE blob over the
 *      child's write, or decompresses the empty entry as a zero page.
 *
 * Variant:
 *   "master"       -- c4cf368 ordering.                                BUGGY
 *   "buggyB"       -- Phase B reads forkPending() BEFORE the page lock. BUGGY
 *   "buggyScan"    -- prepare skips SHADOW pages without the lock.     BUGGY
 *   "publishFirst" -- publish compressed_ = {} + ACTIVE (+ unlock) BEFORE
 *                     releaseBlob. NOT a fix: fork can land between
 *                     UFFDIO_COPY making P present+RW and the publish.
 *   "reconcile"    -- option: resetForFork reconciles foreign-locked
 *                     COMPRESSED pages whose restore's bytes are in place.
 *   "waitRestores" -- option: prepare waits for in-flight restores before
 *                     the store locks; no restore starts under them.
 *   "gate"         -- THE MERGED FIX (#165, merge 038f1049; branch head 00814fb,
 *                     src/util/fork_gate.h). The fork gate closes before any
 *                     smash lock is taken; it drains in-flight gated sections
 *                     and stays closed until unlock() (parent) / resetInChild
 *                     (child). Gated (app threads WAIT at a closed gate):
 *                     handleFault incl. prefetch, pinWaitPage, external detach,
 *                     drainAllForShutdown -- actor T. pauseForFork waits for
 *                     the compressor tick WITHOUT a cap (PWait). Compressor
 *                     threads never wait on the gate:
 *                       - a compressor-thread fault restore (libc reading heap
 *                         memory) is exempt and drained by that wait (K/R);
 *                       - makeInert and the waiter-scan pin settle use
 *                         tryEnter and bail while the gate is closed (K/S).
 *                     Exempt: nested entries (argued: the outer section is
 *                     already counted by the drain) and the forking thread's
 *                     own protectForFork -> restoreCompressedLocked (PLocked).
 *                     Not gated by design: the large-block free path
 *                     (releaseCompressedPages from large_alloc deallocate) -- F.
 *   "gateCapped"   -- an earlier #165 revision (b1ecca3, never merged): the same gate, but the tick wait capped at
 *                     50 ms (modeled as no wait) and makeInert/pin entering
 *                     with a waiting enter(). BUGGY (an exempt compressor
 *                     restore is split by fork in classic mode).
 *   "gateStrictWait" -- uncapped tick wait AND a compressor section that
 *                     waits at the closed gate: DEADLOCK (Linux order).
 *   "gateNoSkip"   -- as "gate" but a fault taken while the thread already
 *                     holds the page's lock (TSelf) enters the gate instead of
 *                     skipping it: the drain waits for T, T waits at the gate:
 *                     DEADLOCK. Shows the merged skip (handleFault:
 *                     heldByThisThread -> no gate) is necessary.
 * Drain (actor D): drainAllForShutdown takes the BLOCKING gate (merged #165).
 *
 * Order: "linux" -- SmashHeap::lock(): close gate, drain, pauseForFork (tick
 *                   wait), uffd scan, store locks, fork.
 *        "macos" -- pauseForFork (atfork prepare) first, then lock(): gate.
 *
 * Mode: "uffd"    -- uffdPrepareFork scans P under the page lock (serializes
 *                    any restore already holding it) and protects COMPRESSED
 *                    pages PROT_NONE; Phase B reclaims by MOVE, checking
 *                    forkPending() under the lock; the child has no uffd (a
 *                    MISSING page reads as zeros).
 *       "classic" -- no scan; a COMPRESSED page is PROT_NONE (+ decommitted);
 *                    Phase B = PROT_READ, compare, PROT_NONE + decommit.
 *
 * Invariants (all restricted to LIVE data: a block freed in the parent and
 * leaked or reallocated in the child is checked only once the child owns it):
 *   NoMissingLiveInChild, ChildNoZero, ChildCoherent, ParentCoherent.
 *)
EXTENDS Integers, TLC

CONSTANTS Variant, Mode, Order, MaxW, MaxCW, MaxComp, MaxFault, MaxTick, ExemptComp, Strict, Free,
          Drain, SelfFault

NONE == -1
IsGate == Variant \in {"gate", "gateCapped", "gateStrictWait", "gateNoSkip"}
\* pauseForFork waits for the in-flight compressor tick: uncapped since #165;
\* capped at 50 ms before (modeled as no wait).
TickWaitUncapped == Variant \in {"gate", "gateStrictWait", "gateNoSkip"}
\* restore step sequence shared by T (gated app restorer) and R (exempt compressor)

VARIABLES
  st, prot, present, bval, blob, data, lock,
  paused, storeLocked, scanned, gate,
  pcP, pcB, pcT, pcR, pcF, scratch, nW, nComp, nFault, live, inTick, nTick, pcD, tself,
  forked, cst, cprot, cpresent, cbval, cblob, cdata, clock, nCW, clive

vars == << st, prot, present, bval, blob, data, lock, paused, storeLocked,
           scanned, gate, pcP, pcB, pcT, pcR, pcF, scratch, nW, nComp, nFault, live,
           inTick, nTick, pcD, tself, forked, cst, cprot, cpresent, cbval, cblob, cdata, clock, nCW, clive >>
parentVars == << st, prot, present, bval, blob, data, lock, paused,
                 storeLocked, scanned, gate, pcP, pcB, pcT, pcR, pcF, scratch,
                 nW, nComp, nFault, live, inTick, nTick, pcD, tself >>
childVars == << forked, cst, cprot, cpresent, cbval, cblob, cdata, clock, nCW, clive >>

Init ==
  /\ st = "ACTIVE" /\ prot = "RW" /\ present = TRUE
  /\ bval = 1 /\ blob = NONE /\ data = 1 /\ lock = "free"
  /\ paused = FALSE /\ storeLocked = FALSE /\ scanned = FALSE /\ gate = "open"
  /\ pcP = IF IsGate /\ Order = "linux" THEN "PGate" ELSE "P0"
  /\ pcB = "B0" /\ pcT = "T0" /\ pcR = "K0" /\ pcF = "F0" /\ scratch = NONE
  /\ inTick = FALSE /\ nTick = 0 /\ pcD = "D0" /\ tself = FALSE
  /\ nW = 0 /\ nComp = 0 /\ nFault = 0 /\ live = "live"
  /\ forked = FALSE /\ cst = "none" /\ cprot = "NONE" /\ cpresent = FALSE
  /\ cbval = NONE /\ cblob = NONE /\ cdata = NONE /\ clock = "free" /\ nCW = 0
  /\ clive = "none"

U(vs) == UNCHANGED vs

\* ---------------- parent (all disabled once forked) ----------------
W == /\ ~forked /\ live = "live" /\ nW < MaxW /\ present /\ prot = "RW"
     /\ data' = data + 1 /\ bval' = data + 1 /\ nW' = nW + 1
     /\ U(<< st, prot, present, blob, lock, paused, storeLocked, scanned, gate,
             pcP, pcB, pcT, pcR, pcF, scratch, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)

Comp == /\ ~forked /\ nComp < MaxComp /\ st = "ACTIVE" /\ lock = "free"
        /\ present /\ prot = "RW"
        /\ st' = "SHADOW" /\ blob' = bval /\ nComp' = nComp + 1
        /\ U(<< prot, present, bval, data, lock, paused, storeLocked, scanned, gate,
                pcP, pcB, pcT, pcR, pcF, scratch, nW, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)

\* Phase B. uffd: MOVE out after a forkPending() check under the lock.
\* classic: PROT_READ, compare, PROT_NONE + decommit (no forkPending check:
\* it creates no MISSING page; the child inherits the PROT_NONE).
B0 == /\ ~forked /\ pcB = "B0" /\ st = "SHADOW"
      /\ (Variant = "buggyB" => ~paused)      \* buggyB: check before the lock
      /\ pcB' = "Block"
      /\ U(<< st, prot, present, bval, blob, data, lock, paused, storeLocked, scanned,
              gate, pcP, pcT, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
Block == /\ ~forked /\ pcB = "Block" /\ lock = "free"
         /\ IF st /= "SHADOW"
              THEN /\ pcB' = "B0" /\ UNCHANGED lock
              ELSE /\ lock' = "B" /\ pcB' = IF Mode = "uffd" THEN "BCheck" ELSE "BRO"
         /\ U(<< st, prot, present, bval, blob, data, paused, storeLocked, scanned, gate,
                 pcP, pcT, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
BCheck == /\ ~forked /\ pcB = "BCheck"
          /\ IF Variant /= "buggyB" /\ paused             \* forkPending() under lock
               THEN /\ lock' = "free" /\ pcB' = "B0"
                    /\ UNCHANGED << present, scratch >>
               ELSE /\ present' = FALSE /\ scratch' = bval /\ pcB' = "BCmp"  \* MOVE out
                    /\ UNCHANGED lock
          /\ U(<< st, prot, bval, blob, data, paused, storeLocked, scanned, gate,
                  pcP, pcT, pcR, pcF, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
BCmp == /\ ~forked /\ pcB = "BCmp"
        /\ IF scratch = blob
             THEN /\ st' = "COMPRESSED" /\ UNCHANGED << present, bval, blob >>
             ELSE /\ st' = "ACTIVE" /\ present' = TRUE /\ bval' = scratch
                  /\ blob' = NONE
        /\ lock' = "free" /\ pcB' = "B0" /\ scratch' = NONE
        /\ U(<< prot, data, paused, storeLocked, scanned, gate, pcP, pcT, pcR, pcF,
                nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
BRO == /\ ~forked /\ pcB = "BRO"
       /\ prot' = "RO" /\ pcB' = "BCmpC"
       /\ U(<< st, present, bval, blob, data, lock, paused, storeLocked, scanned, gate,
               pcP, pcT, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
BCmpC == /\ ~forked /\ pcB = "BCmpC"
         /\ IF bval = blob
              THEN /\ st' = "COMPRESSED" /\ prot' = "NONE" /\ present' = FALSE
                   /\ UNCHANGED << bval, blob >>
              ELSE /\ st' = "ACTIVE" /\ prot' = "RW" /\ blob' = NONE
                   /\ UNCHANGED << present, bval >>
         /\ lock' = "free" /\ pcB' = "B0"
         /\ U(<< data, paused, storeLocked, scanned, gate, pcP, pcT, pcR, pcF, scratch,
                 nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)

\* ---- restore steps, shared by T (gated) and R (exempt compressor) ----
\* x = "T" | "R"; pcx is the actor's pc variable value; mk sets it.
RestoreStart(x, pcv, guard) ==
  /\ st = "COMPRESSED" /\ (prot = "NONE" \/ ~present) /\ lock = "free" /\ guard
  /\ lock' = x
RestoreCopy == present' = TRUE /\ bval' = blob   \* UFFDIO_COPY / pwrite: data in place

\* App fault restore (handleFault COMPRESSED case), gated in "gate".
T0 == /\ ~forked /\ pcT = "T0" /\ nFault < MaxFault /\ live = "live"
      /\ RestoreStart("T", pcT, (Variant = "waitRestores" => ~storeLocked) /\
                               (IsGate => gate = "open"))
      /\ pcT' = "T1" /\ nFault' = nFault + 1
      /\ U(<< st, prot, present, bval, blob, data, paused, storeLocked, scanned, gate,
              pcP, pcB, pcR, pcF, scratch, nW, nComp, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
T1 == /\ ~forked /\ pcT = "T1" /\ RestoreCopy /\ pcT' = "T2"
      /\ U(<< st, prot, blob, data, lock, paused, storeLocked, scanned, gate,
              pcP, pcB, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
T2 == /\ ~forked /\ pcT = "T2" /\ ~tself   \* mprotect RW (no-op if already RW)
      /\ prot' = "RW"
      /\ pcT' = IF Variant = "publishFirst" THEN "TPub" ELSE "T3"
      /\ U(<< st, present, bval, blob, data, lock, paused, storeLocked, scanned, gate,
              pcP, pcB, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
\* releaseBlob (shard lock) -> compressed_ = {} -> ACTIVE, unlock, leave gate
T3 == /\ ~forked /\ pcT = "T3" /\ ~storeLocked
      /\ pcT' = "T3b"
      /\ U(<< st, prot, present, bval, blob, data, lock, paused, storeLocked, scanned,
              gate, pcP, pcB, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
T3b == /\ ~forked /\ pcT = "T3b"
       /\ blob' = NONE /\ pcT' = "T4"
       /\ U(<< st, prot, present, bval, data, lock, paused, storeLocked, scanned, gate,
               pcP, pcB, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
T4 == /\ ~forked /\ pcT = "T4"
      /\ st' = "ACTIVE" /\ lock' = "free" /\ pcT' = "T0"
      /\ U(<< prot, present, bval, blob, data, paused, storeLocked, scanned, gate,
              pcP, pcB, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
TPub == /\ ~forked /\ pcT = "TPub"
        /\ blob' = NONE /\ st' = "ACTIVE" /\ lock' = "free" /\ pcT' = "TRel"
        /\ U(<< prot, present, bval, data, paused, storeLocked, scanned, gate,
                pcP, pcB, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
TRel == /\ ~forked /\ pcT = "TRel" /\ ~storeLocked
        /\ pcT' = "T0"
        /\ U(<< st, prot, present, bval, blob, data, lock, paused, storeLocked, scanned,
                gate, pcP, pcB, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)


\* T faults on P itself while holding P's lock (smash's own access to a page
\* it is restoring). handleFault sees heldByThisThread and returns WITHOUT
\* entering the fork gate (it never restores in that case: a COMPRESSED page
\* -> decline; a MISSING non-COMPRESSED page -> zero-fill a page no one else
\* can reach while the lock is held). "gateNoSkip": the nested handler waits
\* at a closed gate instead.
TSelfEnter == /\ SelfFault /\ ~forked /\ pcT = "T2" /\ ~tself
              /\ tself' = TRUE
              /\ U(<< st, prot, present, bval, blob, data, lock, paused, storeLocked, scanned,
                      gate, pcP, pcB, pcT, pcR, pcF, scratch, nW, nComp, nFault, live >>)
              /\ U(childVars) /\ U(<< inTick, nTick, pcD >>)
TSelfLeave == /\ ~forked /\ tself
              /\ (Variant = "gateNoSkip" => gate = "open")
              /\ tself' = FALSE
              /\ U(<< st, prot, present, bval, blob, data, lock, paused, storeLocked, scanned,
                      gate, pcP, pcB, pcT, pcR, pcF, scratch, nW, nComp, nFault, live >>)
              /\ U(childVars) /\ U(<< inTick, nTick, pcD >>)

\* drainAllForShutdown (exiting thread): takes the BLOCKING gate, then the
\* page lock, restores (populate, RW, releaseBlob, ACTIVE). Once (Drain).
DU == << data, paused, storeLocked, scanned, gate, pcP, pcB, pcT, pcR, pcF, scratch,
         nW, nComp, nFault, live >>
D0 == /\ Drain /\ ~forked /\ pcD = "D0" /\ live = "live"
      /\ (IsGate => gate = "open")
      /\ st = "COMPRESSED" /\ lock = "free"
      /\ lock' = "D" /\ pcD' = "D1"
      /\ U(<< st, prot, present, bval, blob >>) /\ U(DU) /\ U(childVars) /\ U(<< inTick, nTick, tself >>)
D1 == /\ ~forked /\ pcD = "D1" /\ RestoreCopy /\ pcD' = "D2"
      /\ U(<< st, prot, blob, lock >>) /\ U(DU) /\ U(childVars) /\ U(<< inTick, nTick, tself >>)
D2 == /\ ~forked /\ pcD = "D2" /\ prot' = "RW" /\ pcD' = "D3"
      /\ U(<< st, present, bval, blob, lock >>) /\ U(DU) /\ U(childVars) /\ U(<< inTick, nTick, tself >>)
D3 == /\ ~forked /\ pcD = "D3" /\ ~storeLocked /\ blob' = NONE /\ pcD' = "D4"
      /\ U(<< st, prot, present, bval, lock >>) /\ U(DU) /\ U(childVars) /\ U(<< inTick, nTick, tself >>)
D4 == /\ ~forked /\ pcD = "D4" /\ st' = "ACTIVE" /\ lock' = "free" /\ pcD' = "Ddone"
      /\ U(<< prot, present, bval, blob >>) /\ U(DU) /\ U(childVars) /\ U(<< inTick, nTick, tself >>)
DSection == {"D1", "D2", "D3", "D4"}

\* ---- compressor tick K (coordEntry / tick(), #165) ----
\* Publishes in_tick_ THEN checks paused_ (Dekker, SmashForkPause), then
\* during the tick either
\*   R: a compressor thread FAULTS on P (libc reading heap memory: tz state,
\*      a setenv'd string) -> handleFault's restore, EXEMPT from the gate
\*      (ExemptComp), drained by pauseForFork's in_tick_ wait; or
\*   S: makeInert / the futex-waiter scan's pin settle (Strict): tryEnter
\*      the gate (#165: bail if closed, retry a later tick);
\*      gateCapped/gateStrictWait: enter() waits while closed (b1ecca3).
KU == << st, prot, present, bval, blob, data, lock, paused, storeLocked, scanned,
         gate, pcP, pcB, pcT, pcF, scratch, nW, nComp, nFault, live, pcD, tself >>
SSection == {"SLock", "S1", "S2", "S3", "S4", "SLeave"}
K0 == /\ ~forked /\ pcR = "K0" /\ nTick < MaxTick /\ (ExemptComp \/ Strict)
      /\ inTick' = TRUE /\ nTick' = nTick + 1 /\ pcR' = "KChk"
      /\ U(KU) /\ U(childVars)
KChk == /\ ~forked /\ pcR = "KChk"
        /\ IF paused THEN /\ inTick' = FALSE /\ pcR' = "K0"
                     ELSE /\ pcR' = "KAct" /\ UNCHANGED inTick
        /\ U(KU) /\ U(childVars) /\ U(nTick)
KAct == /\ ~forked /\ pcR = "KAct"
        /\ \/ /\ ExemptComp /\ live = "live" /\ st = "COMPRESSED" /\ (prot = "NONE" \/ ~present)
              /\ pcR' = "RLock"
           \/ /\ Strict /\ st = "COMPRESSED" /\ pcR' = "SEnter"
           \/ pcR' = "KEnd"
        /\ U(KU) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
KEnd == /\ ~forked /\ pcR = "KEnd" /\ inTick' = FALSE /\ pcR' = "K0"
        /\ U(KU) /\ U(childVars) /\ U(nTick)
\* R: handleFault on a compressor thread (no gate wait).
RLock == /\ ~forked /\ pcR = "RLock" /\ lock = "free"
         /\ IF st = "COMPRESSED" THEN /\ lock' = "R" /\ pcR' = "R1"
                                  ELSE /\ pcR' = "KEnd" /\ UNCHANGED lock
         /\ U(<< st, prot, present, bval, blob, data, paused, storeLocked, scanned, gate,
                 pcP, pcB, pcT, pcF, scratch, nW, nComp, nFault, live >>)
         /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
R1 == /\ ~forked /\ pcR = "R1" /\ RestoreCopy /\ pcR' = "R2"
      /\ U(<< st, prot, blob, data, lock, paused, storeLocked, scanned, gate,
              pcP, pcB, pcT, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
R2 == /\ ~forked /\ pcR = "R2" /\ prot' = "RW" /\ pcR' = "R3"
      /\ U(<< st, present, bval, blob, data, lock, paused, storeLocked, scanned, gate,
              pcP, pcB, pcT, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
R3 == /\ ~forked /\ pcR = "R3" /\ ~storeLocked /\ blob' = NONE /\ pcR' = "R4"
      /\ U(<< st, prot, present, bval, data, lock, paused, storeLocked, scanned, gate,
              pcP, pcB, pcT, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
R4 == /\ ~forked /\ pcR = "R4" /\ st' = "ACTIVE" /\ lock' = "free" /\ pcR' = "KEnd"
      /\ U(<< prot, present, bval, blob, data, paused, storeLocked, scanned, gate,
              pcP, pcB, pcT, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
\* S: makeInert / waiter-scan pin settle through the gate.
SEnter == /\ ~forked /\ pcR = "SEnter"
          /\ (gate = "open" \/ Variant = "gate")      \* enter() waits; tryEnter() never does
          /\ pcR' = IF gate = "open" THEN "SLock" ELSE "KEnd"   \* closed: bail, retry later
          /\ U(KU) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
SLock == /\ ~forked /\ pcR = "SLock" /\ lock = "free"
         /\ IF st = "COMPRESSED" THEN /\ lock' = "S" /\ pcR' = "S1"
                                  ELSE /\ pcR' = "SLeave" /\ UNCHANGED lock
         /\ U(<< st, prot, present, bval, blob, data, paused, storeLocked, scanned, gate,
                 pcP, pcB, pcT, pcF, scratch, nW, nComp, nFault, live >>)
         /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
S1 == /\ ~forked /\ pcR = "S1" /\ RestoreCopy /\ pcR' = "S2"
      /\ U(<< st, prot, blob, data, lock, paused, storeLocked, scanned, gate,
              pcP, pcB, pcT, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
S2 == /\ ~forked /\ pcR = "S2" /\ prot' = "RW" /\ pcR' = "S3"
      /\ U(<< st, present, bval, blob, data, lock, paused, storeLocked, scanned, gate,
              pcP, pcB, pcT, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
S3 == /\ ~forked /\ pcR = "S3" /\ ~storeLocked /\ blob' = NONE /\ pcR' = "S4"
      /\ U(<< st, prot, present, bval, data, lock, paused, storeLocked, scanned, gate,
              pcP, pcB, pcT, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
S4 == /\ ~forked /\ pcR = "S4" /\ st' = "ACTIVE" /\ lock' = "free" /\ pcR' = "SLeave"
      /\ U(<< prot, present, bval, blob, data, paused, storeLocked, scanned, gate,
              pcP, pcB, pcT, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
SLeave == /\ ~forked /\ pcR = "SLeave" /\ pcR' = "KEnd"
          /\ U(KU) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)

\* Large-block free (only if Free): large_alloc.h deallocate clears the
\* page_map entry (block unreachable), then releaseCompressedPages: page lock,
\* releaseBlob (shard lock), compressed_ = {}, EMPTY, unlock; then the block
\* goes to the cache / free list (commitPages + zero-fill): reusable.
F0 == /\ Free /\ ~forked /\ pcF = "F0" /\ live = "live" /\ pcT = "T0"
      /\ live' = "freeing" /\ pcF' = "F1"
      /\ U(<< st, prot, present, bval, blob, data, lock, paused, storeLocked, scanned,
              gate, pcP, pcB, pcT, pcR, scratch, nW, nComp, nFault >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
F1 == /\ ~forked /\ pcF = "F1" /\ lock = "free" /\ lock' = "F" /\ pcF' = "F2"
      /\ U(<< st, prot, present, bval, blob, data, paused, storeLocked, scanned, gate,
              pcP, pcB, pcT, pcR, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
F2 == /\ ~forked /\ pcF = "F2" /\ ~storeLocked /\ blob' = NONE /\ pcF' = "F3"
      /\ U(<< st, prot, present, bval, data, lock, paused, storeLocked, scanned, gate,
              pcP, pcB, pcT, pcR, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
F3 == /\ ~forked /\ pcF = "F3" /\ st' = "EMPTY" /\ lock' = "free" /\ pcF' = "F4"
      /\ U(<< prot, present, bval, blob, data, paused, storeLocked, scanned, gate,
              pcP, pcB, pcT, pcR, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
F4 == /\ ~forked /\ pcF = "F4"
      /\ prot' = "RW" /\ present' = TRUE /\ bval' = 0 /\ live' = "free" /\ pcF' = "F5"
      /\ U(<< st, blob, data, lock, paused, storeLocked, scanned, gate,
              pcP, pcB, pcT, pcR, scratch, nW, nComp, nFault >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)

\* ---------------- forking thread ----------------
\* gate: close the gate, then wait for every gated section in flight.
PGate == /\ pcP = "PGate" /\ gate' = "closed" /\ pcP' = "PDrain"
         /\ U(<< st, prot, present, bval, blob, data, lock, paused, storeLocked, scanned,
                 pcB, pcT, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
PDrain == /\ pcP = "PDrain" /\ pcT = "T0" /\ pcR \notin SSection /\ pcD \notin DSection
          /\ pcP' = IF Order = "macos" THEN "PStore" ELSE "P0"
          /\ U(<< st, prot, present, bval, blob, data, lock, paused, storeLocked, scanned,
                  gate, pcB, pcT, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
\* pauseForFork: paused_ := TRUE (its in_tick_ wait is capped: modeled as none)
P0 == /\ pcP = "P0" /\ paused' = TRUE /\ pcP' = "PWait"
      /\ U(<< st, prot, present, bval, blob, data, lock, storeLocked, scanned, gate,
              pcB, pcT, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
\* pauseForFork: wait for the in-flight tick (uncapped since #165).
PWait == /\ pcP = "PWait" /\ (TickWaitUncapped => ~inTick)
         /\ pcP' = IF IsGate /\ Order = "macos" THEN "PGate"
                   ELSE IF Mode = "uffd" THEN "PScan" ELSE "PStore"
         /\ U(<< st, prot, present, bval, blob, data, lock, paused, storeLocked, scanned, gate,
                 pcB, pcT, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
PScan == /\ pcP = "PScan"
         /\ IF Variant = "buggyScan"
              THEN IF st = "COMPRESSED"
                     THEN /\ lock = "free" /\ lock' = "prep" /\ pcP' = "PLocked"
                          /\ UNCHANGED scanned
                     ELSE /\ scanned' = TRUE /\ pcP' = "PStore" /\ UNCHANGED lock
              ELSE IF st \in {"COMPRESSED", "SHADOW"}
                     THEN /\ lock = "free" /\ lock' = "prep" /\ pcP' = "PLocked"
                          /\ UNCHANGED scanned
                     ELSE /\ scanned' = TRUE /\ pcP' = "PStore" /\ UNCHANGED lock
         /\ U(<< st, prot, present, bval, blob, data, paused, storeLocked, gate,
                 pcB, pcT, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
\* protectForFork: PROT_NONE; if that fails (VMA cap) the FORKING thread
\* restores the page itself (restoreCompressedLocked, exempt from the gate).
PLocked == /\ pcP = "PLocked"
           /\ \/ /\ prot' = IF st = "COMPRESSED" THEN "NONE" ELSE prot
                 /\ UNCHANGED << st, present, bval, blob >>
              \/ /\ st = "COMPRESSED"
                 /\ present' = TRUE /\ bval' = blob /\ prot' = "RW"
                 /\ blob' = NONE /\ st' = "ACTIVE"
           /\ lock' = "free" /\ scanned' = TRUE /\ pcP' = "PStore"
           /\ U(<< data, paused, storeLocked, gate, pcB, pcT, pcR, pcF, scratch,
                   nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)
PStore == /\ pcP = "PStore"
          /\ (Variant = "waitRestores" => pcT = "T0")   \* wait for in-flight restores
          /\ storeLocked' = TRUE /\ pcP' = "PFork"
          /\ U(<< st, prot, present, bval, blob, data, lock, paused, scanned, gate,
                  pcB, pcT, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars) /\ U(<< inTick, nTick, pcD, tself >>)

\* fork() + resetForFork (releaseForeignForFork [+ reconcile]; gate reset).
Reconciled(s, b, p, pr) ==
  IF Variant = "reconcile" /\ lock /= "free" /\ s = "COMPRESSED"
     /\ (b = NONE \/ (p = "RW" /\ pr))
    THEN [st |-> "ACTIVE", blob |-> NONE]
    ELSE [st |-> s, blob |-> b]
PForkOK == /\ pcP = "PFork" /\ pcP' = "Done" /\ forked' = TRUE
           /\ LET r == Reconciled(st, blob, prot, present) IN
                /\ cst' = r.st /\ cblob' = r.blob
           /\ cprot' = prot /\ cpresent' = present
           /\ cbval' = IF present THEN bval ELSE 0     \* child: no uffd / decommitted
           /\ cdata' = data /\ clock' = "free" /\ nCW' = 0
           /\ clive' = live                             \* "freeing" = leaked in the child
           /\ U(<< st, prot, present, bval, blob, data, lock, paused, storeLocked,
                   scanned, gate, pcB, pcT, pcR, pcF, scratch, nW, nComp, nFault, live,
                   inTick, nTick, pcD, tself >>)

\* ---------------- child ----------------
\* The child may reuse a block the parent had fully freed (on its free list).
CAlloc == /\ forked /\ clive = "free"
          /\ clive' = "relive"
          /\ cdata' = IF cpresent THEN cbval ELSE 0    \* fresh memory: whatever is there
          /\ U(<< cst, cprot, cpresent, cbval, cblob, clock, nCW, forked >>) /\ U(parentVars)
CW == /\ forked /\ clive \in {"live", "relive"} /\ nCW < MaxCW /\ cprot = "RW"
      /\ cdata' = cdata + 1 /\ cbval' = cdata + 1 /\ cpresent' = TRUE /\ nCW' = nCW + 1
      /\ U(<< cst, cprot, cblob, clock, forked, clive >>) /\ U(parentVars)

CRestore(newbval) ==   \* restorePageContents (/proc/self/mem) + bookkeeping
  /\ cbval' = newbval /\ cpresent' = TRUE /\ cprot' = "RW"
  /\ cst' = "ACTIVE" /\ cblob' = NONE

CFault == /\ forked /\ cprot /= "RW" /\ clock = "free"
          /\ IF cst = "COMPRESSED"
               THEN CRestore(IF cblob = NONE THEN 0 ELSE cblob)
               ELSE /\ cprot' = "RW" /\ cst' = IF cst = "EMPTY" THEN cst ELSE "ACTIVE"
                    /\ cblob' = NONE
                    /\ UNCHANGED << cbval, cpresent >>
          /\ U(<< cdata, clock, nCW, forked, clive >>) /\ U(parentVars)
CPf == /\ forked /\ clock = "free" /\ cst = "COMPRESSED" /\ cblob /= NONE
       /\ CRestore(cblob)
       /\ U(<< cdata, clock, nCW, forked, clive >>) /\ U(parentVars)
CSettle == /\ forked /\ clock = "free" /\ cst = "COMPRESSED"
           /\ CRestore(IF cblob = NONE THEN 0 ELSE cblob)
           /\ U(<< cdata, clock, nCW, forked, clive >>) /\ U(parentVars)

\* After fork() the parent and the bounded child actors run out of steps: allow
\* stuttering there ONLY, so TLC run without -deadlock reports any state before
\* the fork in which nothing (in particular the forking thread) can move.
Done == pcP = "Done" /\ UNCHANGED vars

Next == \/ W \/ Comp \/ B0 \/ Block \/ BCheck \/ BCmp \/ BRO \/ BCmpC
        \/ T0 \/ T1 \/ T2 \/ T3 \/ T3b \/ T4 \/ TPub \/ TRel
        \/ K0 \/ KChk \/ KAct \/ KEnd \/ RLock \/ R1 \/ R2 \/ R3 \/ R4
        \/ SEnter \/ SLock \/ S1 \/ S2 \/ S3 \/ S4 \/ SLeave \/ PWait \/ Done
        \/ TSelfEnter \/ TSelfLeave \/ D0 \/ D1 \/ D2 \/ D3 \/ D4
        \/ F0 \/ F1 \/ F2 \/ F3 \/ F4
        \/ PGate \/ PDrain \/ P0 \/ PScan \/ PLocked \/ PStore \/ PForkOK
        \/ CAlloc \/ CW \/ CFault \/ CPf \/ CSettle

Spec == Init /\ [][Next]_vars

\* inherited live data (the parent's block, live at fork)
ChildInherited == forked /\ clive = "live" /\ cprot = "RW"
\* any live data the child owns (inherited, or a block it reallocated)
ChildLive == forked /\ clive \in {"live", "relive"} /\ cprot = "RW"
NoMissingLiveInChild == ChildInherited => cpresent
ChildNoZero    == ChildInherited => cbval /= 0
ChildCoherent  == ChildLive => cbval = cdata
ParentCoherent == (~forked /\ live = "live" /\ present /\ prot = "RW" /\ st /= "COMPRESSED")
                    => bval = data
=============================================================================
