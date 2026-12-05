---------------------------- MODULE SmashForkRestore ----------------------------
(*
 * SmashForkRestore -- fork() vs an in-flight decompress-on-fault restore,
 * one page P (uffd mode, Linux).  Companion: SmashForkRestore.lean.
 *
 * The race (found 2026-12-04, audit model/2026-12-audit):
 *   1. app thread T faults on COMPRESSED P after uffdPrepareFork's scan
 *      (compressor_thread.h:824-858) has passed P;
 *   2. handleFault (10887-10999) restores the bytes (restorePageContents:
 *      UFFDIO_COPY / pwrite /proc/self/mem) and P is now present and RW;
 *   3. T then blocks in releaseBlob (10982) on a CompressStore shard lock
 *      that the forking thread's atfork prepare holds
 *      (SmashHeap::lock -> compress_store_.lockForFork, smash_heap.h:2170),
 *      BEFORE compressed_[P] = {} (10983) / states_->set(ACTIVE) (10994);
 *   4. fork(): the child inherits P RW + correct bytes, but state COMPRESSED
 *      and the blob (or, if T got past 10983, an EMPTY entry). resetForFork's
 *      releaseForeignForFork (page_state.h:155-163) just frees T's lock.
 *   5. the child writes P (no fault: it is RW);
 *   6. a later child restore of P that does not come from a fault on P --
 *      prefetchPage from a neighbour fault (4278-4330), pinWaitPage ->
 *      settlePinnedLocked -> restoreCompressedLocked (10806-10828, 7032),
 *      makeInert -- installs the STALE blob over the child's write, or
 *      decompresses the empty entry as the zero-page sentinel (algo NONE ->
 *      memset 0).
 *
 * Parent actors: Comp (Phase 2 -> SHADOW), PB (Phase B uffd MOVE reclaim,
 * forkPending() checked under the page lock), T (fault restore), W (app
 * writer), Prep (pauseForFork: paused_ := TRUE, uffdPrepareFork scan of P
 * under the page lock, SmashHeap::lock() incl. the store shard locks, fork).
 * pauseForFork's wait for an in-flight tick is capped (50 ms), so PB/Comp are
 * stopped only by their own forkPending() checks.
 * Child (no uffd: a MISSING page reads as zeros; locks of vanished threads
 * released): CW (store, only when RW), CFault (fault on a PROT_NONE page,
 * classic restore from the blob), CPf (prefetch-style restore of a COMPRESSED
 * page with a non-null blob, no fault on P), CSettle (settlePinned/makeInert
 * restore: no null check, a cleared entry restores as zeros).
 *
 * Variant:
 *   "master"       -- 84f0bb9 ordering.                               BUGGY
 *   "buggyB"       -- Phase B reads forkPending() BEFORE the page lock. BUGGY
 *   "buggyScan"    -- prepare skips SHADOW pages without the lock.     BUGGY
 *   "reconcile"    -- FIX option 1: resetForFork, for each page whose lock
 *                     was foreign-held and whose state is COMPRESSED: if the
 *                     blob entry is already cleared or the page is present and
 *                     RW (the restore's bytes are in place), set ACTIVE and drop
 *                     the blob; otherwise leave it COMPRESSED.
 *   "publishFirst" -- option 2, NOT a fix: handleFault publishes
 *                     compressed_[P] = {} and ACTIVE (and unlocks) BEFORE
 *                     releaseBlob takes the shard lock. TLC: still violated:
 *                     fork() can land between UFFDIO_COPY making P present+RW
 *                     and the publish even when T never blocks; the shard lock
 *                     only widens that window.
 *   "waitRestores" -- FIX option 3: prepare waits until no restore is in
 *                     flight before taking the store locks, and a restore does
 *                     not start while the store locks are held.
 * (Branch fix/fork-restore-window had no commits beyond master when this
 * model was written; none of the options is "the branch's".)
 *
 * Invariants:
 *   NoMissingLiveInChild -- every page the child can access was present.
 *   ChildNoZero          -- the child never reads zeros where data lived.
 *   ChildCoherent        -- the child's accessible page holds its logical
 *                           value (catches lost child writes and zero restores).
 *   ParentCoherent       -- parent sanity.
 *)
EXTENDS Integers, TLC

CONSTANTS Variant, MaxW, MaxCW, MaxComp, MaxFault

NONE == -1

VARIABLES
  st, prot, present, bval, blob, data, lock,
  paused, storeLocked, scanned,
  pcP, pcB, pcT, scratch, nW, nComp, nFault,
  forked, cst, cprot, cpresent, cbval, cblob, cdata, clock, nCW

vars == << st, prot, present, bval, blob, data, lock, paused, storeLocked,
           scanned, pcP, pcB, pcT, scratch, nW, nComp, nFault, forked, cst,
           cprot, cpresent, cbval, cblob, cdata, clock, nCW >>
parentVars == << st, prot, present, bval, blob, data, lock, paused,
                 storeLocked, scanned, pcP, pcB, pcT, scratch, nW, nComp, nFault >>
childVars == << forked, cst, cprot, cpresent, cbval, cblob, cdata, clock, nCW >>

Init ==
  /\ st = "ACTIVE" /\ prot = "RW" /\ present = TRUE
  /\ bval = 1 /\ blob = NONE /\ data = 1 /\ lock = "free"
  /\ paused = FALSE /\ storeLocked = FALSE /\ scanned = FALSE
  /\ pcP = "P0" /\ pcB = "B0" /\ pcT = "T0" /\ scratch = NONE
  /\ nW = 0 /\ nComp = 0 /\ nFault = 0
  /\ forked = FALSE /\ cst = "none" /\ cprot = "NONE" /\ cpresent = FALSE
  /\ cbval = NONE /\ cblob = NONE /\ cdata = NONE /\ clock = "free" /\ nCW = 0

\* ---------------- parent (all disabled once forked) ----------------
W == /\ ~forked /\ nW < MaxW /\ present /\ prot = "RW"
     /\ data' = data + 1 /\ bval' = data + 1 /\ nW' = nW + 1
     /\ UNCHANGED << st, prot, present, blob, lock, paused, storeLocked, scanned,
                     pcP, pcB, pcT, scratch, nComp, nFault >> /\ UNCHANGED childVars

Comp == /\ ~forked /\ nComp < MaxComp /\ st = "ACTIVE" /\ lock = "free"
        /\ present /\ prot = "RW"
        /\ st' = "SHADOW" /\ blob' = bval /\ nComp' = nComp + 1
        /\ UNCHANGED << prot, present, bval, data, lock, paused, storeLocked,
                        scanned, pcP, pcB, pcT, scratch, nW, nFault >> /\ UNCHANGED childVars

\* Phase B (uffdReclaim / reclaimBatch)
B0 == /\ ~forked /\ pcB = "B0" /\ st = "SHADOW"
      /\ (Variant = "buggyB" => ~paused)      \* buggyB: check before the lock
      /\ pcB' = "Block"
      /\ UNCHANGED << st, prot, present, bval, blob, data, lock, paused,
                      storeLocked, scanned, pcP, pcT, scratch, nW, nComp, nFault >>
      /\ UNCHANGED childVars
Block == /\ ~forked /\ pcB = "Block" /\ lock = "free"
         /\ IF st /= "SHADOW"
              THEN /\ pcB' = "B0" /\ UNCHANGED lock
              ELSE /\ lock' = "B" /\ pcB' = "BCheck"
         /\ UNCHANGED << st, prot, present, bval, blob, data, paused, storeLocked,
                         scanned, pcP, pcT, scratch, nW, nComp, nFault >> /\ UNCHANGED childVars
BCheck == /\ ~forked /\ pcB = "BCheck"
          /\ IF Variant /= "buggyB" /\ paused             \* forkPending() under lock
               THEN /\ lock' = "free" /\ pcB' = "B0"
                    /\ UNCHANGED << present, scratch >>
               ELSE /\ present' = FALSE /\ scratch' = bval /\ pcB' = "BCmp"  \* MOVE out
                    /\ UNCHANGED lock
          /\ UNCHANGED << st, prot, bval, blob, data, paused, storeLocked, scanned,
                          pcP, pcT, nW, nComp, nFault >> /\ UNCHANGED childVars
BCmp == /\ ~forked /\ pcB = "BCmp"
        /\ IF scratch = blob
             THEN /\ st' = "COMPRESSED" /\ UNCHANGED << present, bval, blob >>
             ELSE /\ st' = "ACTIVE" /\ present' = TRUE /\ bval' = scratch
                  /\ blob' = NONE
        /\ lock' = "free" /\ pcB' = "B0" /\ scratch' = NONE
        /\ UNCHANGED << prot, data, paused, storeLocked, scanned, pcP, pcT,
                        nW, nComp, nFault >> /\ UNCHANGED childVars

\* App fault restore (handleFault COMPRESSED case)
T0 == /\ ~forked /\ pcT = "T0" /\ nFault < MaxFault
      /\ st = "COMPRESSED" /\ (prot = "NONE" \/ ~present) /\ lock = "free"
      /\ (Variant = "waitRestores" => ~storeLocked)   \* no restore starts under the fork gate
      /\ lock' = "T" /\ pcT' = "T1" /\ nFault' = nFault + 1
      /\ UNCHANGED << st, prot, present, bval, blob, data, paused, storeLocked,
                      scanned, pcP, pcB, scratch, nW, nComp >> /\ UNCHANGED childVars
T1 == /\ ~forked /\ pcT = "T1"   \* UFFDIO_COPY / pwrite: data in place
      /\ present' = TRUE /\ bval' = blob /\ pcT' = "T2"
      /\ UNCHANGED << st, prot, blob, data, lock, paused, storeLocked, scanned,
                      pcP, pcB, scratch, nW, nComp, nFault >> /\ UNCHANGED childVars
T2 == /\ ~forked /\ pcT = "T2"   \* mprotect RW (no-op if already RW)
      /\ prot' = "RW"
      /\ pcT' = IF Variant = "publishFirst" THEN "TPub" ELSE "T3"
      /\ UNCHANGED << st, present, bval, blob, data, lock, paused, storeLocked,
                      scanned, pcP, pcB, scratch, nW, nComp, nFault >> /\ UNCHANGED childVars
\* master order: releaseBlob (shard lock) -> compressed_ = {} -> ACTIVE, unlock
T3 == /\ ~forked /\ pcT = "T3" /\ ~storeLocked
      /\ pcT' = "T3b"
      /\ UNCHANGED << st, prot, present, bval, blob, data, lock, paused, storeLocked,
                      scanned, pcP, pcB, scratch, nW, nComp, nFault >> /\ UNCHANGED childVars
T3b == /\ ~forked /\ pcT = "T3b"
       /\ blob' = NONE /\ pcT' = "T4"
       /\ UNCHANGED << st, prot, present, bval, data, lock, paused, storeLocked,
                       scanned, pcP, pcB, scratch, nW, nComp, nFault >> /\ UNCHANGED childVars
T4 == /\ ~forked /\ pcT = "T4"
      /\ st' = "ACTIVE" /\ lock' = "free" /\ pcT' = "T0"
      /\ UNCHANGED << prot, present, bval, blob, data, paused, storeLocked, scanned,
                      pcP, pcB, scratch, nW, nComp, nFault >> /\ UNCHANGED childVars
\* publishFirst order: compressed_ = {} + ACTIVE + unlock, THEN releaseBlob
TPub == /\ ~forked /\ pcT = "TPub"
        /\ blob' = NONE /\ st' = "ACTIVE" /\ lock' = "free" /\ pcT' = "TRel"
        /\ UNCHANGED << prot, present, bval, data, paused, storeLocked, scanned,
                        pcP, pcB, scratch, nW, nComp, nFault >> /\ UNCHANGED childVars
TRel == /\ ~forked /\ pcT = "TRel" /\ ~storeLocked
        /\ pcT' = "T0"
        /\ UNCHANGED << st, prot, present, bval, blob, data, lock, paused, storeLocked,
                        scanned, pcP, pcB, scratch, nW, nComp, nFault >> /\ UNCHANGED childVars

\* Forking thread
P0 == /\ pcP = "P0" /\ paused' = TRUE /\ pcP' = "PScan"
      /\ UNCHANGED << st, prot, present, bval, blob, data, lock, storeLocked,
                      scanned, pcB, pcT, scratch, nW, nComp, nFault >> /\ UNCHANGED childVars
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
         /\ UNCHANGED << st, prot, present, bval, blob, data, paused, storeLocked,
                         pcB, pcT, scratch, nW, nComp, nFault >> /\ UNCHANGED childVars
PLocked == /\ pcP = "PLocked"
           /\ prot' = IF st = "COMPRESSED" THEN "NONE" ELSE prot   \* protectForFork
           /\ lock' = "free" /\ scanned' = TRUE /\ pcP' = "PStore"
           /\ UNCHANGED << st, present, bval, blob, data, paused, storeLocked,
                           pcB, pcT, scratch, nW, nComp, nFault >> /\ UNCHANGED childVars
PStore == /\ pcP = "PStore"
          /\ (Variant = "waitRestores" => pcT = "T0")   \* wait for in-flight restores
          /\ storeLocked' = TRUE /\ pcP' = "PFork"
          /\ UNCHANGED << st, prot, present, bval, blob, data, lock, paused, scanned,
                          pcB, pcT, scratch, nW, nComp, nFault >> /\ UNCHANGED childVars

\* fork() + resetForFork (releaseForeignForFork [+ reconcile]).
Reconciled(s, b, p, pr) ==
  IF Variant = "reconcile" /\ lock /= "free" /\ s = "COMPRESSED"
     /\ (b = NONE \/ (p = "RW" /\ pr))
    THEN [st |-> "ACTIVE", blob |-> NONE]
    ELSE [st |-> s, blob |-> b]
PForkOK == /\ pcP = "PFork" /\ pcP' = "Done" /\ forked' = TRUE
           /\ LET r == Reconciled(st, blob, prot, present) IN
                /\ cst' = r.st /\ cblob' = r.blob
           /\ cprot' = prot /\ cpresent' = present
           /\ cbval' = IF present THEN bval ELSE 0     \* child: no uffd
           /\ cdata' = data /\ clock' = "free" /\ nCW' = 0
           /\ UNCHANGED << st, prot, present, bval, blob, data, lock, paused,
                           storeLocked, scanned, pcB, pcT, scratch, nW, nComp, nFault >>

\* ---------------- child ----------------
CW == /\ forked /\ nCW < MaxCW /\ cprot = "RW"
      /\ cdata' = cdata + 1 /\ cbval' = cdata + 1 /\ cpresent' = TRUE /\ nCW' = nCW + 1
      /\ UNCHANGED << cst, cprot, cblob, clock, forked >> /\ UNCHANGED parentVars

CRestore(newbval) ==   \* restorePageContents (/proc/self/mem) + bookkeeping
  /\ cbval' = newbval /\ cpresent' = TRUE /\ cprot' = "RW"
  /\ cst' = "ACTIVE" /\ cblob' = NONE

CFault == /\ forked /\ cprot = "NONE" /\ clock = "free"
          /\ IF cst = "COMPRESSED"
               THEN CRestore(IF cblob = NONE THEN 0 ELSE cblob)
               ELSE /\ cprot' = "RW" /\ cst' = "ACTIVE" /\ cblob' = NONE
                    /\ UNCHANGED << cbval, cpresent >>
          /\ UNCHANGED << cdata, clock, nCW, forked >> /\ UNCHANGED parentVars
CPf == /\ forked /\ clock = "free" /\ cst = "COMPRESSED" /\ cblob /= NONE
       /\ CRestore(cblob)
       /\ UNCHANGED << cdata, clock, nCW, forked >> /\ UNCHANGED parentVars
CSettle == /\ forked /\ clock = "free" /\ cst = "COMPRESSED"
           /\ CRestore(IF cblob = NONE THEN 0 ELSE cblob)
           /\ UNCHANGED << cdata, clock, nCW, forked >> /\ UNCHANGED parentVars

Next == \/ W \/ Comp \/ B0 \/ Block \/ BCheck \/ BCmp
        \/ T0 \/ T1 \/ T2 \/ T3 \/ T3b \/ T4 \/ TPub \/ TRel
        \/ P0 \/ PScan \/ PLocked \/ PStore \/ PForkOK
        \/ CW \/ CFault \/ CPf \/ CSettle

Spec == Init /\ [][Next]_vars

NoMissingLiveInChild == (forked /\ cprot = "RW") => cpresent
ChildNoZero    == (forked /\ cprot = "RW") => cbval /= 0
ChildCoherent  == (forked /\ cprot = "RW") => cbval = cdata
ParentCoherent == (~forked /\ present /\ prot = "RW" /\ st /= "COMPRESSED")
                    => bval = data
=============================================================================
