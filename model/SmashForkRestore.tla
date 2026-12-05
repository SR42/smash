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
 *   "gate"         -- THE SHIPPED FIX (fix/fork-restore-window b1ecca3,
 *                     src/util/fork_gate.h): SmashHeap::lock() first CLOSES
 *                     the fork gate (before pauseForFork / the uffd scan /
 *                     any smash lock) and waits for every gated section in
 *                     flight to leave; new entries wait outside holding
 *                     nothing; the gate stays closed until unlock() (parent)
 *                     / resetInChild (child). Gated: handleFault (incl. the
 *                     prefetch it drives), pinWaitIndex (interposer pin and
 *                     the coordinator's futex-waiter scan: Strict), external
 *                     detach, drainAllForShutdown, makeInert (Strict) -- all
 *                     modeled by T (one gated restorer; they share the
 *                     enter-before-page-lock / leave-after-unlock shape).
 *                     Exempt: nested entries (argued: the outer section is
 *                     already counted, so the drain covers it), the forking
 *                     thread (its protectForFork -> restoreCompressedLocked:
 *                     modeled in PLocked), and compressor threads other than
 *                     makeInert / the waiter pin: modeled by R (ExemptComp),
 *                     which checks forkPending() under the page lock and is
 *                     otherwise drained only by pauseForFork's in_tick_ wait,
 *                     which is CAPPED at 50 ms (modeled as no wait).
 *                     Not gated by design: releaseCompressedPages on the large
 *                     free path (large_alloc.h deallocate takes no lock the
 *                     prepare takes before the store locks): actor F (Free).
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

CONSTANTS Variant, Mode, MaxW, MaxCW, MaxComp, MaxFault, ExemptComp, Free

NONE == -1
IsGate == Variant = "gate"
\* restore step sequence shared by T (gated app restorer) and R (exempt compressor)

VARIABLES
  st, prot, present, bval, blob, data, lock,
  paused, storeLocked, scanned, gate,
  pcP, pcB, pcT, pcR, pcF, scratch, nW, nComp, nFault, live,
  forked, cst, cprot, cpresent, cbval, cblob, cdata, clock, nCW, clive

vars == << st, prot, present, bval, blob, data, lock, paused, storeLocked,
           scanned, gate, pcP, pcB, pcT, pcR, pcF, scratch, nW, nComp, nFault, live,
           forked, cst, cprot, cpresent, cbval, cblob, cdata, clock, nCW, clive >>
parentVars == << st, prot, present, bval, blob, data, lock, paused,
                 storeLocked, scanned, gate, pcP, pcB, pcT, pcR, pcF, scratch,
                 nW, nComp, nFault, live >>
childVars == << forked, cst, cprot, cpresent, cbval, cblob, cdata, clock, nCW, clive >>

Init ==
  /\ st = "ACTIVE" /\ prot = "RW" /\ present = TRUE
  /\ bval = 1 /\ blob = NONE /\ data = 1 /\ lock = "free"
  /\ paused = FALSE /\ storeLocked = FALSE /\ scanned = FALSE /\ gate = "open"
  /\ pcP = IF IsGate THEN "PGate" ELSE "P0"
  /\ pcB = "B0" /\ pcT = "T0" /\ pcR = "R0" /\ pcF = "F0" /\ scratch = NONE
  /\ nW = 0 /\ nComp = 0 /\ nFault = 0 /\ live = "live"
  /\ forked = FALSE /\ cst = "none" /\ cprot = "NONE" /\ cpresent = FALSE
  /\ cbval = NONE /\ cblob = NONE /\ cdata = NONE /\ clock = "free" /\ nCW = 0
  /\ clive = "none"

U(vs) == UNCHANGED vs

\* ---------------- parent (all disabled once forked) ----------------
W == /\ ~forked /\ live = "live" /\ nW < MaxW /\ present /\ prot = "RW"
     /\ data' = data + 1 /\ bval' = data + 1 /\ nW' = nW + 1
     /\ U(<< st, prot, present, blob, lock, paused, storeLocked, scanned, gate,
             pcP, pcB, pcT, pcR, pcF, scratch, nComp, nFault, live >>) /\ U(childVars)

Comp == /\ ~forked /\ nComp < MaxComp /\ st = "ACTIVE" /\ lock = "free"
        /\ present /\ prot = "RW"
        /\ st' = "SHADOW" /\ blob' = bval /\ nComp' = nComp + 1
        /\ U(<< prot, present, bval, data, lock, paused, storeLocked, scanned, gate,
                pcP, pcB, pcT, pcR, pcF, scratch, nW, nFault, live >>) /\ U(childVars)

\* Phase B. uffd: MOVE out after a forkPending() check under the lock.
\* classic: PROT_READ, compare, PROT_NONE + decommit (no forkPending check:
\* it creates no MISSING page; the child inherits the PROT_NONE).
B0 == /\ ~forked /\ pcB = "B0" /\ st = "SHADOW"
      /\ (Variant = "buggyB" => ~paused)      \* buggyB: check before the lock
      /\ pcB' = "Block"
      /\ U(<< st, prot, present, bval, blob, data, lock, paused, storeLocked, scanned,
              gate, pcP, pcT, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars)
Block == /\ ~forked /\ pcB = "Block" /\ lock = "free"
         /\ IF st /= "SHADOW"
              THEN /\ pcB' = "B0" /\ UNCHANGED lock
              ELSE /\ lock' = "B" /\ pcB' = IF Mode = "uffd" THEN "BCheck" ELSE "BRO"
         /\ U(<< st, prot, present, bval, blob, data, paused, storeLocked, scanned, gate,
                 pcP, pcT, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars)
BCheck == /\ ~forked /\ pcB = "BCheck"
          /\ IF Variant /= "buggyB" /\ paused             \* forkPending() under lock
               THEN /\ lock' = "free" /\ pcB' = "B0"
                    /\ UNCHANGED << present, scratch >>
               ELSE /\ present' = FALSE /\ scratch' = bval /\ pcB' = "BCmp"  \* MOVE out
                    /\ UNCHANGED lock
          /\ U(<< st, prot, bval, blob, data, paused, storeLocked, scanned, gate,
                  pcP, pcT, pcR, pcF, nW, nComp, nFault, live >>) /\ U(childVars)
BCmp == /\ ~forked /\ pcB = "BCmp"
        /\ IF scratch = blob
             THEN /\ st' = "COMPRESSED" /\ UNCHANGED << present, bval, blob >>
             ELSE /\ st' = "ACTIVE" /\ present' = TRUE /\ bval' = scratch
                  /\ blob' = NONE
        /\ lock' = "free" /\ pcB' = "B0" /\ scratch' = NONE
        /\ U(<< prot, data, paused, storeLocked, scanned, gate, pcP, pcT, pcR, pcF,
                nW, nComp, nFault, live >>) /\ U(childVars)
BRO == /\ ~forked /\ pcB = "BRO"
       /\ prot' = "RO" /\ pcB' = "BCmpC"
       /\ U(<< st, present, bval, blob, data, lock, paused, storeLocked, scanned, gate,
               pcP, pcT, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars)
BCmpC == /\ ~forked /\ pcB = "BCmpC"
         /\ IF bval = blob
              THEN /\ st' = "COMPRESSED" /\ prot' = "NONE" /\ present' = FALSE
                   /\ UNCHANGED << bval, blob >>
              ELSE /\ st' = "ACTIVE" /\ prot' = "RW" /\ blob' = NONE
                   /\ UNCHANGED << present, bval >>
         /\ lock' = "free" /\ pcB' = "B0"
         /\ U(<< data, paused, storeLocked, scanned, gate, pcP, pcT, pcR, pcF, scratch,
                 nW, nComp, nFault, live >>) /\ U(childVars)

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
              pcP, pcB, pcR, pcF, scratch, nW, nComp, live >>) /\ U(childVars)
T1 == /\ ~forked /\ pcT = "T1" /\ RestoreCopy /\ pcT' = "T2"
      /\ U(<< st, prot, blob, data, lock, paused, storeLocked, scanned, gate,
              pcP, pcB, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars)
T2 == /\ ~forked /\ pcT = "T2"   \* mprotect RW (no-op if already RW)
      /\ prot' = "RW"
      /\ pcT' = IF Variant = "publishFirst" THEN "TPub" ELSE "T3"
      /\ U(<< st, present, bval, blob, data, lock, paused, storeLocked, scanned, gate,
              pcP, pcB, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars)
\* releaseBlob (shard lock) -> compressed_ = {} -> ACTIVE, unlock, leave gate
T3 == /\ ~forked /\ pcT = "T3" /\ ~storeLocked
      /\ pcT' = "T3b"
      /\ U(<< st, prot, present, bval, blob, data, lock, paused, storeLocked, scanned,
              gate, pcP, pcB, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars)
T3b == /\ ~forked /\ pcT = "T3b"
       /\ blob' = NONE /\ pcT' = "T4"
       /\ U(<< st, prot, present, bval, data, lock, paused, storeLocked, scanned, gate,
               pcP, pcB, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars)
T4 == /\ ~forked /\ pcT = "T4"
      /\ st' = "ACTIVE" /\ lock' = "free" /\ pcT' = "T0"
      /\ U(<< prot, present, bval, blob, data, paused, storeLocked, scanned, gate,
              pcP, pcB, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars)
TPub == /\ ~forked /\ pcT = "TPub"
        /\ blob' = NONE /\ st' = "ACTIVE" /\ lock' = "free" /\ pcT' = "TRel"
        /\ U(<< prot, present, bval, data, paused, storeLocked, scanned, gate,
                pcP, pcB, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars)
TRel == /\ ~forked /\ pcT = "TRel" /\ ~storeLocked
        /\ pcT' = "T0"
        /\ U(<< st, prot, present, bval, blob, data, lock, paused, storeLocked, scanned,
                gate, pcP, pcB, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars)

\* Exempt compressor-thread restore (only if ExemptComp): passes a closed
\* gate; checks forkPending() under the page lock before restoring.
R0 == /\ ExemptComp /\ ~forked /\ pcR = "R0" /\ nFault < MaxFault /\ live = "live"
      /\ RestoreStart("R", pcR, TRUE)
      /\ pcR' = "RCheck" /\ nFault' = nFault + 1
      /\ U(<< st, prot, present, bval, blob, data, paused, storeLocked, scanned, gate,
              pcP, pcB, pcT, pcF, scratch, nW, nComp, live >>) /\ U(childVars)
RCheck == /\ ~forked /\ pcR = "RCheck"
          /\ IF paused THEN /\ lock' = "free" /\ pcR' = "R0"
                       ELSE /\ pcR' = "R1" /\ UNCHANGED lock
          /\ U(<< st, prot, present, bval, blob, data, paused, storeLocked, scanned, gate,
                  pcP, pcB, pcT, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars)
R1 == /\ ~forked /\ pcR = "R1" /\ RestoreCopy /\ pcR' = "R2"
      /\ U(<< st, prot, blob, data, lock, paused, storeLocked, scanned, gate,
              pcP, pcB, pcT, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars)
R2 == /\ ~forked /\ pcR = "R2" /\ prot' = "RW" /\ pcR' = "R3"
      /\ U(<< st, present, bval, blob, data, lock, paused, storeLocked, scanned, gate,
              pcP, pcB, pcT, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars)
R3 == /\ ~forked /\ pcR = "R3" /\ ~storeLocked /\ blob' = NONE /\ pcR' = "R4"
      /\ U(<< st, prot, present, bval, data, lock, paused, storeLocked, scanned, gate,
              pcP, pcB, pcT, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars)
R4 == /\ ~forked /\ pcR = "R4" /\ st' = "ACTIVE" /\ lock' = "free" /\ pcR' = "R0"
      /\ U(<< prot, present, bval, blob, data, paused, storeLocked, scanned, gate,
              pcP, pcB, pcT, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars)

\* Large-block free (only if Free): large_alloc.h deallocate clears the
\* page_map entry (block unreachable), then releaseCompressedPages: page lock,
\* releaseBlob (shard lock), compressed_ = {}, EMPTY, unlock; then the block
\* goes to the cache / free list (commitPages + zero-fill): reusable.
F0 == /\ Free /\ ~forked /\ pcF = "F0" /\ live = "live" /\ pcT = "T0" /\ pcR = "R0"
      /\ live' = "freeing" /\ pcF' = "F1"
      /\ U(<< st, prot, present, bval, blob, data, lock, paused, storeLocked, scanned,
              gate, pcP, pcB, pcT, pcR, scratch, nW, nComp, nFault >>) /\ U(childVars)
F1 == /\ ~forked /\ pcF = "F1" /\ lock = "free" /\ lock' = "F" /\ pcF' = "F2"
      /\ U(<< st, prot, present, bval, blob, data, paused, storeLocked, scanned, gate,
              pcP, pcB, pcT, pcR, scratch, nW, nComp, nFault, live >>) /\ U(childVars)
F2 == /\ ~forked /\ pcF = "F2" /\ ~storeLocked /\ blob' = NONE /\ pcF' = "F3"
      /\ U(<< st, prot, present, bval, data, lock, paused, storeLocked, scanned, gate,
              pcP, pcB, pcT, pcR, scratch, nW, nComp, nFault, live >>) /\ U(childVars)
F3 == /\ ~forked /\ pcF = "F3" /\ st' = "EMPTY" /\ lock' = "free" /\ pcF' = "F4"
      /\ U(<< prot, present, bval, blob, data, paused, storeLocked, scanned, gate,
              pcP, pcB, pcT, pcR, scratch, nW, nComp, nFault, live >>) /\ U(childVars)
F4 == /\ ~forked /\ pcF = "F4"
      /\ prot' = "RW" /\ present' = TRUE /\ bval' = 0 /\ live' = "free" /\ pcF' = "F5"
      /\ U(<< st, blob, data, lock, paused, storeLocked, scanned, gate,
              pcP, pcB, pcT, pcR, scratch, nW, nComp, nFault >>) /\ U(childVars)

\* ---------------- forking thread ----------------
\* gate: close the gate, then wait for every gated section in flight.
PGate == /\ pcP = "PGate" /\ gate' = "closed" /\ pcP' = "PDrain"
         /\ U(<< st, prot, present, bval, blob, data, lock, paused, storeLocked, scanned,
                 pcB, pcT, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars)
PDrain == /\ pcP = "PDrain" /\ pcT = "T0" /\ pcP' = "P0"
          /\ U(<< st, prot, present, bval, blob, data, lock, paused, storeLocked, scanned,
                  gate, pcB, pcT, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars)
\* pauseForFork: paused_ := TRUE (its in_tick_ wait is capped: modeled as none)
P0 == /\ pcP = "P0" /\ paused' = TRUE /\ pcP' = IF Mode = "uffd" THEN "PScan" ELSE "PStore"
      /\ U(<< st, prot, present, bval, blob, data, lock, storeLocked, scanned, gate,
              pcB, pcT, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars)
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
                 pcB, pcT, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars)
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
                   nW, nComp, nFault, live >>) /\ U(childVars)
PStore == /\ pcP = "PStore"
          /\ (Variant = "waitRestores" => pcT = "T0")   \* wait for in-flight restores
          /\ storeLocked' = TRUE /\ pcP' = "PFork"
          /\ U(<< st, prot, present, bval, blob, data, lock, paused, scanned, gate,
                  pcB, pcT, pcR, pcF, scratch, nW, nComp, nFault, live >>) /\ U(childVars)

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
                   scanned, gate, pcB, pcT, pcR, pcF, scratch, nW, nComp, nFault, live >>)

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

Next == \/ W \/ Comp \/ B0 \/ Block \/ BCheck \/ BCmp \/ BRO \/ BCmpC
        \/ T0 \/ T1 \/ T2 \/ T3 \/ T3b \/ T4 \/ TPub \/ TRel
        \/ R0 \/ RCheck \/ R1 \/ R2 \/ R3 \/ R4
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
