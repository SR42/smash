--------------------------- MODULE SmashLiveness ---------------------------
(*
 * Progress (not safety) of the page-fault / deferred-reclaim protocol.
 *
 *   AccessCompletes  every access an application thread starts completes, even
 *                    if the page is compressed, or is taken away again before
 *                    the thread retries the instruction.
 *   LocksReleased    every page lock that is held is eventually released.
 *   ColdCompressed   a compressible page the application stops touching ends
 *                    up COMPRESSED and stays so.
 *
 * Code correspondence (src/compress/compressor_thread.h):
 *   Fault path   handleFaultImpl: lock page -> spin for a fault slot ->
 *                restore -> release slot -> unlock -> prefetch -> retry the
 *                instruction. Prefetch tryLocks the neighbour, then takes a
 *                slot only if one is free (never waits holding anything).
 *   Compressor   one coordinator. Per page and tick: Phase B (lock, block
 *                access, spin for a slot, verify, reclaim or give back),
 *                Phase 1 (cold count), Phase 2 (lock, compress a copy ->
 *                SHADOW, or the ratio gate rejects), Phase 3 (Classic only:
 *                PROT_READ).
 *
 * Fairness. Every step that is continuously enabled is eventually taken (WF):
 * the OS scheduler runs each thread. Three steps need more, SF, because the
 * thing they wait for can come and go: taking a page lock, taking a fault
 * slot, and re-executing the faulting instruction while the page is
 * accessible. Locks and slots are test-and-set spins with NO queue, so SF is
 * an assumption about contention, not something the code guarantees;
 * StrongLocks = FALSE drops it and TLC finds the starvation run.
 *
 * Prefetch adds a timing assumption. The handler restores the faulted page,
 * prefetches, and only then retries. If the compressor always reclaimed the
 * page inside that window, the thread would fault forever. RetryInTime = TRUE
 * assumes the page is still accessible infinitely often when prefetch ends.
 * In the code the window is microseconds and the compressor needs the page to
 * stay cold for the whole cold timeout (seconds), but nothing enforces it;
 * RetryInTime = FALSE makes TLC exhibit the livelock.
 *
 * Not modeled: fork, external memory, thrash back-off (it delays compression
 * by a bounded number of ticks), a restore that fails for lack of VMAs.
 *)
EXTENDS Integers, FiniteSets

CONSTANTS Pages, Threads, Incompressible, NumSlots, ColdFloor,
          Classic,        \* TRUE: mprotect tracking (Phase 3); FALSE: uffd
          Prefetch,       \* TRUE: faults prefetch the neighbour
          BlockingPrefetch, \* TRUE (buggy): take a slot, then WAIT for the lock
          StrongLocks,    \* TRUE: SF on lock / slot / retry
          RetryInTime     \* TRUE: prefetch does not always outlast ColdFloor

VARIABLES st, acc, lock, cold, touched, slots, pc, tgt, cpc, cur
vars == <<st, acc, lock, cold, touched, slots, pc, tgt, cpc, cur>>

NP == Cardinality(Pages)          \* Pages = 1..n
Next1(p) == (p % NP) + 1
None == "free"

Init ==
        /\ st = [p \in Pages |-> "ACTIVE"]
        /\ acc = [p \in Pages |-> "rw"]
        /\ lock = [p \in Pages |-> None]
        /\ cold = [p \in Pages |-> 0]
        /\ touched = [p \in Pages |-> FALSE]
        /\ slots = NumSlots
        /\ pc = [t \in Threads |-> "idle"]
        /\ tgt = [t \in Threads |-> 1]
        /\ cpc = "B" /\ cur = 1

\* ---------------- application thread (accesses are writes) ---------------
Start(t) ==
            /\ pc[t] = "idle"
            /\ \E p \in Pages : tgt' = [tgt EXCEPT ![t] = p]
            /\ pc' = [pc EXCEPT ![t] = "access"]
            /\ UNCHANGED <<st, acc, lock, cold, touched, slots, cpc, cur>>

Succeed(t) == LET p == tgt[t] IN
            /\ pc[t] = "access" /\ acc[p] = "rw"
            /\ touched' = [touched EXCEPT ![p] = TRUE]
            /\ pc' = [pc EXCEPT ![t] = "idle"]
            /\ UNCHANGED <<st, acc, lock, cold, slots, tgt, cpc, cur>>

Trap(t) ==
           /\ pc[t] = "access" /\ acc[tgt[t]] # "rw"
           /\ pc' = [pc EXCEPT ![t] = "lock"]
           /\ UNCHANGED <<st, acc, lock, cold, touched, slots, tgt, cpc, cur>>

TakeLock(t) == LET p == tgt[t] IN
           /\ pc[t] = "lock" /\ lock[p] = None
           /\ lock' = [lock EXCEPT ![p] = t]
           /\ pc' = [pc EXCEPT ![t] = IF st[p] = "COMPRESSED" THEN "slot" ELSE "fix"]
           /\ UNCHANGED <<st, acc, cold, touched, slots, tgt, cpc, cur>>

TakeSlot(t) ==
           /\ pc[t] = "slot" /\ slots > 0
           /\ slots' = slots - 1
           /\ pc' = [pc EXCEPT ![t] = "restore"]
           /\ UNCHANGED <<st, acc, lock, cold, touched, tgt, cpc, cur>>

Restore(t) == LET p == tgt[t] IN
           /\ pc[t] = "restore"
           /\ st' = [st EXCEPT ![p] = "ACTIVE"]
           /\ acc' = [acc EXCEPT ![p] = "rw"]
           /\ cold' = [cold EXCEPT ![p] = 0]
           /\ slots' = slots + 1
           /\ lock' = [lock EXCEPT ![p] = None]
           /\ pc' = [pc EXCEPT ![t] = IF Prefetch THEN "pf" ELSE "access"]
           /\ UNCHANGED <<touched, tgt, cpc, cur>>

\* MONITORING / SHADOW / already restored: make it writable, drop any blob.
Fix(t) == LET p == tgt[t] IN
           /\ pc[t] = "fix"
           /\ st' = [st EXCEPT ![p] = "ACTIVE"]
           /\ acc' = [acc EXCEPT ![p] = "rw"]
           /\ cold' = [cold EXCEPT ![p] = 0]
           /\ lock' = [lock EXCEPT ![p] = None]
           /\ pc' = [pc EXCEPT ![t] = "access"]
           /\ UNCHANGED <<touched, slots, tgt, cpc, cur>>

\* Shipped prefetch: tryLock + slot-if-free, else skip. One atomic step: it
\* never waits, so its duration only delays others.
PfTry(t) == LET q == Next1(tgt[t]) IN
           /\ pc[t] = "pf" /\ ~BlockingPrefetch
           /\ IF lock[q] = None /\ st[q] = "COMPRESSED" /\ slots > 0
                THEN /\ st' = [st EXCEPT ![q] = "ACTIVE"]
                     /\ acc' = [acc EXCEPT ![q] = "rw"]
                     /\ cold' = [cold EXCEPT ![q] = 0]
                ELSE UNCHANGED <<st, acc, cold>>
           /\ pc' = [pc EXCEPT ![t] = "access"]
           /\ UNCHANGED <<lock, touched, slots, tgt, cpc, cur>>

\* Buggy variant: hold a slot while waiting for the neighbour's lock.
PfSlot(t) ==
           /\ pc[t] = "pf" /\ BlockingPrefetch /\ slots > 0
           /\ slots' = slots - 1
           /\ pc' = [pc EXCEPT ![t] = "pfwait"]
           /\ UNCHANGED <<st, acc, lock, cold, touched, tgt, cpc, cur>>
PfWait(t) == LET q == Next1(tgt[t]) IN
           /\ pc[t] = "pfwait" /\ lock[q] = None
           /\ IF st[q] = "COMPRESSED"
                THEN /\ st' = [st EXCEPT ![q] = "ACTIVE"]
                     /\ acc' = [acc EXCEPT ![q] = "rw"]
                     /\ cold' = [cold EXCEPT ![q] = 0]
                ELSE UNCHANGED <<st, acc, cold>>
           /\ slots' = slots + 1
           /\ pc' = [pc EXCEPT ![t] = "access"]
           /\ UNCHANGED <<lock, touched, tgt, cpc, cur>>

\* ---------------- compressor: B, 1, 2, 3 over all pages, forever ---------
Adv(c) == IF cur < NP THEN cpc' = c /\ cur' = cur + 1
          ELSE /\ cur' = 1
               /\ cpc' = CASE c = "B" -> "1" [] c = "1" -> "2"
                           [] c = "2" -> (IF Classic THEN "3" ELSE "B")
                           [] c = "3" -> "B"

BSkip ==
         /\ cpc = "B" /\ st[cur] # "SHADOW" /\ Adv("B")
         /\ UNCHANGED <<st, acc, lock, cold, touched, slots, pc, tgt>>
BLock ==
         /\ cpc = "B" /\ st[cur] = "SHADOW" /\ lock[cur] = None
         /\ lock' = [lock EXCEPT ![cur] = "comp"]
         /\ cpc' = "Bblock"
         /\ UNCHANGED <<st, acc, cold, touched, slots, pc, tgt, cur>>
BBlock ==
         /\ cpc = "Bblock"
         /\ acc' = [acc EXCEPT ![cur] = "none"]
         /\ cpc' = "Bslot"
         /\ UNCHANGED <<st, lock, cold, touched, slots, pc, tgt, cur>>
BSlot ==
         /\ cpc = "Bslot" /\ slots > 0
         /\ slots' = slots - 1 /\ cpc' = "Bverify"
         /\ UNCHANGED <<st, acc, lock, cold, touched, pc, tgt, cur>>
\* touched since the snapshot: contents differ, give the page back.
BVerify ==
         /\ cpc = "Bverify"
         /\ IF touched[cur]
              THEN /\ st' = [st EXCEPT ![cur] = "ACTIVE"]
                   /\ acc' = [acc EXCEPT ![cur] = "rw"]
                   /\ cold' = [cold EXCEPT ![cur] = 0]
              ELSE /\ st' = [st EXCEPT ![cur] = "COMPRESSED"]
                   /\ UNCHANGED <<acc, cold>>
         /\ slots' = slots + 1
         /\ lock' = [lock EXCEPT ![cur] = None]
         /\ Adv("B")
         /\ UNCHANGED <<touched, pc, tgt>>
Ph1 ==
         /\ cpc = "1"
         /\ IF touched[cur]
              THEN /\ cold' = [cold EXCEPT ![cur] = 0]
                   /\ touched' = [touched EXCEPT ![cur] = FALSE]
                   \* a write to a shadow page discards the blob
                   /\ st' = [st EXCEPT ![cur] =
                        IF @ = "SHADOW" /\ lock[cur] = None THEN "ACTIVE" ELSE @]
              ELSE /\ cold' = [cold EXCEPT ![cur] = IF @ < ColdFloor THEN @ + 1 ELSE @]
                   /\ UNCHANGED <<touched, st>>
         /\ Adv("1")
         /\ UNCHANGED <<acc, lock, slots, pc, tgt>>
Elig == st[cur] \in {"ACTIVE", "MONITORING"} /\ cold[cur] >= ColdFloor
P2Skip ==
         /\ cpc = "2" /\ ~Elig /\ Adv("2")
         /\ UNCHANGED <<st, acc, lock, cold, touched, slots, pc, tgt>>
P2Lock ==
         /\ cpc = "2" /\ Elig /\ lock[cur] = None
         /\ lock' = [lock EXCEPT ![cur] = "comp"]
         /\ cpc' = "2comp"
         /\ UNCHANGED <<st, acc, cold, touched, slots, pc, tgt, cur>>
\* The copy stays writable while it is compressed. A page touched since
\* Phase 1 is still caught by the verify in Phase B.
P2Comp ==
         /\ cpc = "2comp"
         /\ IF cur \in Incompressible
              THEN /\ st' = [st EXCEPT ![cur] = "ACTIVE"]
                   /\ cold' = [cold EXCEPT ![cur] = 0]
              ELSE /\ st' = [st EXCEPT ![cur] = "SHADOW"]
                   /\ UNCHANGED cold
         /\ acc' = [acc EXCEPT ![cur] = "rw"]
         /\ lock' = [lock EXCEPT ![cur] = None]
         /\ Adv("2")
         /\ UNCHANGED <<touched, slots, pc, tgt>>
Ph3 ==
         /\ cpc = "3"
         /\ IF st[cur] = "ACTIVE" /\ lock[cur] = None
              THEN /\ st' = [st EXCEPT ![cur] = "MONITORING"]
                   /\ acc' = [acc EXCEPT ![cur] = "ro"]
              ELSE UNCHANGED <<st, acc>>
         /\ Adv("3")
         /\ UNCHANGED <<lock, cold, touched, slots, pc, tgt>>

Comp == BSkip \/ BLock \/ BBlock \/ BSlot \/ BVerify \/ Ph1
        \/ P2Skip \/ P2Lock \/ P2Comp \/ Ph3
Wait(t) == TakeLock(t) \/ TakeSlot(t) \/ PfSlot(t) \/ PfWait(t)
Work(t) == Trap(t) \/ Restore(t) \/ Fix(t) \/ PfTry(t)
Next == Comp \/ \E t \in Threads : Start(t) \/ Succeed(t) \/ Wait(t) \/ Work(t)

InTime(t) == PfTry(t) /\ acc[tgt[t]] = "rw"
\* Start(t) has no fairness: a thread may stop accessing memory for good.
Fair(t) ==
           /\ WF_vars(Work(t))
           /\ IF StrongLocks THEN SF_vars(Wait(t)) /\ SF_vars(Succeed(t))
                             ELSE WF_vars(Wait(t)) /\ WF_vars(Succeed(t))
           /\ IF RetryInTime THEN SF_vars(InTime(t)) ELSE TRUE
CompFair == IF StrongLocks THEN SF_vars(Comp) ELSE WF_vars(Comp)
Spec == Init /\ [][Next]_vars /\ CompFair /\ \A t \in Threads : Fair(t)

TypeOK ==
          /\ slots \in 0..NumSlots
          /\ \A p \in Pages : /\ st[p] = "COMPRESSED" => acc[p] = "none"
                              /\ lock[p] = None /\ st[p] # "COMPRESSED" => acc[p] # "none"

\* ---------------- properties ---------------------------------------------
AccessCompletes == \A t \in Threads : (pc[t] = "access") ~> (pc[t] = "idle")
LocksReleased   == \A p \in Pages : (lock[p] # None) ~> (lock[p] = None)
Untouched(p)    == \A t \in Threads : pc[t] = "idle" \/ tgt[t] # p
ColdCompressed  == \A p \in Pages \ Incompressible :
                      <>[]Untouched(p) => <>[](st[p] = "COMPRESSED")
=============================================================================
