---------------------------- MODULE SmashForkGate ----------------------------
(*
 * The fork gate's bounded slot table (src/util/fork_gate.h).
 *
 * Gated sections (a fault's restore, a futex-wait pin, a detach) enter()
 * before taking a page lock and leave() after; the fork prepare close()s the
 * gate and waits until no slot is held (Drain). A thread inside a section can
 * enter again: pinWaitPage holds the gate and calls pinWaitIndex, whose
 * tryEnter() nests; a fault taken inside a section enters from the handler.
 * The table has K slots.
 *
 * Master (Fix = FALSE): every entry, nested or not, claims a free slot and
 * waits (sched_yield) while there is none. tryEnter, documented as "never
 * waits", waits there too. With K threads inside, each about to nest, no one
 * can claim and no one leaves: every thread at the gate spins forever
 * (Renaissance akka-uct on HotSpot, classic reclaim, on the x86-64 test host:
 * 128 threads in a nested pin entry, ~300 at enter(), the coordinator in
 * tryEnter; 83% system time, no progress).
 *
 * Fix (Fix = TRUE): on a full table, an entry by a thread that already holds
 * a slot (nested) or by an exempt (compressor) thread goes in without a slot
 * (kNoSlot); a non-nested tryEnter gives up (-1, retried on a later tick);
 * any other entry waits for a slot, holding nothing.
 *
 * Actors: application threads Threads (enter, nested entry, leave, leave);
 * one compressor thread (exempt), whose sections run inside a tick, either
 * tryEnter (the futex-waiter scan's pin) or a blocking exempt enter (a fault
 * on a compressor thread); the forker (close + drain, then pauseForFork's
 * wait for the tick, fork, open). Drain is one atomic check that no slot is
 * held; close() scans slot by slot, but closed is published first and every
 * entry checks it after claiming (Dekker, seq_cst), so an entry that claims a
 * scanned slot after the store backs off; atomic drain abstracts that.
 * Waiting is modelled as a disabled action: a spin that makes no progress is
 * a state with no enabled step.
 *
 * Properties:
 *   ForkSafe          no thread is inside a section when fork() runs
 *   NestedNeverWaits  a nested entry can always proceed
 *   TryNeverWaits     the compressor's tryEnter can always proceed
 *   (TLC deadlock check on) no reachable state without an enabled step
 *
 * TLC:
 *   SmashForkGate_master_buggy.cfg      -> NestedNeverWaits violated
 *   SmashForkGate_master_try_buggy.cfg  -> TryNeverWaits violated
 *   SmashForkGate_master_deadlock_buggy.cfg -> Deadlock reached
 *   SmashForkGate_fixed.cfg, _k1_fixed  -> No error
 *)
EXTENDS Naturals, FiniteSets

CONSTANTS Threads, K, Fix

None == "none"   \* a free slot's owner
NoS == 0          \* a thread's slot variable: no entry
NoSlot == K + 1   \* entered without a slot (kNoSlot)
Slots == 1..K

VARIABLES owner,    \* [Slots -> Threads \cup {"C", None}]
          pc,       \* application thread program counters
          outerS,   \* slot of the outer entry
          innerS,   \* slot of the nested entry (or NoSlot)
          pcC, cS,  \* compressor
          inTick, paused,
          closed, fpc

vars == <<owner, pc, outerS, innerS, pcC, cS, inTick, paused, closed, fpc>>

Free == {k \in Slots : owner[k] = None}
Holds(x) == \E k \in Slots : owner[k] = x

Init == /\ owner = [k \in Slots |-> None]
        /\ pc = [t \in Threads |-> "Idle"]
        /\ outerS = [t \in Threads |-> NoS]
        /\ innerS = [t \in Threads |-> NoS]
        /\ pcC = "CIdle" /\ cS = NoS
        /\ inTick = FALSE /\ paused = FALSE
        /\ closed = FALSE /\ fpc = "FIdle"

AppUnch == UNCHANGED <<pcC, cS, inTick, paused, closed, fpc>>

\* --- Application thread ---------------------------------------------------
Start(t) == /\ pc[t] = "Idle" /\ pc' = [pc EXCEPT ![t] = "OClaim"]
            /\ UNCHANGED <<owner, outerS, innerS>> /\ AppUnch

\* enter(): claim a free slot. A full table: wait (not nested, not exempt).
OClaim(t) == /\ pc[t] = "OClaim"
             /\ \E k \in Free : /\ owner' = [owner EXCEPT ![k] = t]
                                /\ outerS' = [outerS EXCEPT ![t] = k]
             /\ pc' = [pc EXCEPT ![t] = "OCheck"]
             /\ UNCHANGED innerS /\ AppUnch

\* ... then check closed: closed and not inside: release, wait for open.
OCheck(t) == /\ pc[t] = "OCheck"
             /\ IF ~closed
                  THEN /\ pc' = [pc EXCEPT ![t] = "InOuter"]
                       /\ UNCHANGED <<owner, outerS>>
                  ELSE /\ owner' = [owner EXCEPT ![outerS[t]] = None]
                       /\ outerS' = [outerS EXCEPT ![t] = NoS]
                       /\ pc' = [pc EXCEPT ![t] = "OWait"]
             /\ UNCHANGED innerS /\ AppUnch

OWait(t) == /\ pc[t] = "OWait" /\ ~closed
            /\ pc' = [pc EXCEPT ![t] = "OClaim"]
            /\ UNCHANGED <<owner, outerS, innerS>> /\ AppUnch

Nest(t) == /\ pc[t] = "InOuter" /\ pc' = [pc EXCEPT ![t] = "NClaim"]
           /\ UNCHANGED <<owner, outerS, innerS>> /\ AppUnch

\* Nested entry (tryEnter in pinWaitIndex, or a fault's enter). It passes a
\* closed gate (heldElsewhere). Master: needs a free slot. Fix: on a full
\* table, goes in without one.
NClaim(t) == /\ pc[t] = "NClaim"
             /\ \/ \E k \in Free : /\ owner' = [owner EXCEPT ![k] = t]
                                   /\ innerS' = [innerS EXCEPT ![t] = k]
                \/ /\ Fix /\ Free = {}
                   /\ innerS' = [innerS EXCEPT ![t] = NoSlot]
                   /\ UNCHANGED owner
             /\ pc' = [pc EXCEPT ![t] = "InNested"]
             /\ UNCHANGED outerS /\ AppUnch

NLeave(t) == /\ pc[t] = "InNested"
             /\ owner' = IF innerS[t] \in Slots
                           THEN [owner EXCEPT ![innerS[t]] = None] ELSE owner
             /\ innerS' = [innerS EXCEPT ![t] = NoS]
             /\ pc' = [pc EXCEPT ![t] = "LeaveOuter"]
             /\ UNCHANGED outerS /\ AppUnch

OLeave(t) == /\ pc[t] = "LeaveOuter"
             /\ owner' = [owner EXCEPT ![outerS[t]] = None]
             /\ outerS' = [outerS EXCEPT ![t] = NoS]
             /\ pc' = [pc EXCEPT ![t] = "Idle"]
             /\ UNCHANGED innerS /\ AppUnch

\* --- Compressor thread (exempt), sections inside a tick ------------------
CUnch == UNCHANGED <<pc, outerS, innerS, closed, fpc, paused>>

\* Tick start: inTick set, paused checked (SmashForkPause: set-then-check).
CTick == /\ pcC = "CIdle" /\ ~paused /\ inTick' = TRUE
         /\ pcC' \in {"CClaim", "XClaim"}
         /\ UNCHANGED <<owner, cS>> /\ CUnch

\* tryEnter (futex-waiter scan pin). Master: waits for a free slot. Fix: a
\* full table gives up (-1; the page is pinned on a later scan).
CClaim == /\ pcC = "CClaim"
          /\ \/ \E k \in Free : /\ owner' = [owner EXCEPT ![k] = "C"]
                                /\ cS' = k /\ pcC' = "CCheck"
             \/ /\ Fix /\ Free = {}
                /\ pcC' = "CEnd" /\ UNCHANGED <<owner, cS>>
          /\ UNCHANGED inTick /\ CUnch

CCheck == /\ pcC = "CCheck"
          /\ pcC' = IF closed THEN "CEnd" ELSE "CIn"
          /\ owner' = IF closed THEN [owner EXCEPT ![cS] = None] ELSE owner
          /\ cS' = IF closed THEN NoS ELSE cS
          /\ UNCHANGED inTick /\ CUnch

\* Blocking exempt enter (a fault on a compressor thread): passes a closed
\* gate. Master: waits for a free slot. Fix: a full table goes in slotless.
XClaim == /\ pcC = "XClaim"
          /\ \/ \E k \in Free : /\ owner' = [owner EXCEPT ![k] = "C"] /\ cS' = k
             \/ /\ Fix /\ Free = {} /\ cS' = NoSlot /\ UNCHANGED owner
          /\ pcC' = "CIn"
          /\ UNCHANGED inTick /\ CUnch

CLeave == /\ pcC = "CIn"
          /\ owner' = IF cS \in Slots THEN [owner EXCEPT ![cS] = None] ELSE owner
          /\ cS' = NoS /\ pcC' = "CEnd"
          /\ UNCHANGED inTick /\ CUnch

CEnd == /\ pcC = "CEnd" /\ inTick' = FALSE /\ pcC' = "CIdle"
        /\ UNCHANGED <<owner, cS>> /\ CUnch

\* --- Fork prepare / fork / open -----------------------------------------
FUnch == UNCHANGED <<owner, pc, outerS, innerS, pcC, cS, inTick>>

FClose == /\ fpc = "FIdle" /\ closed' = TRUE /\ paused' = TRUE /\ fpc' = "Drain" /\ FUnch
FDrain == /\ fpc = "Drain" /\ Free = Slots /\ fpc' = "Pause"
          /\ UNCHANGED <<closed, paused>> /\ FUnch
FPause == /\ fpc = "Pause" /\ ~inTick /\ fpc' = "Forked"
          /\ UNCHANGED <<closed, paused>> /\ FUnch
FOpen  == /\ fpc = "Forked" /\ closed' = FALSE /\ paused' = FALSE /\ fpc' = "FIdle" /\ FUnch

AppNext(t) == Start(t) \/ OClaim(t) \/ OCheck(t) \/ OWait(t) \/ Nest(t)
              \/ NClaim(t) \/ NLeave(t) \/ OLeave(t)
CompNext == CTick \/ CClaim \/ CCheck \/ XClaim \/ CLeave \/ CEnd
ForkNext == FClose \/ FDrain \/ FPause \/ FOpen

Next == (\E t \in Threads : AppNext(t)) \/ CompNext \/ ForkNext
Spec == Init /\ [][Next]_vars

\* --- Properties ----------------------------------------------------------
TypeOK == /\ owner \in [Slots -> Threads \cup {"C", None}]
          /\ outerS \in [Threads -> Slots \cup {NoS}]
          /\ innerS \in [Threads -> Slots \cup {NoS, NoSlot}]
          /\ cS \in Slots \cup {NoS, NoSlot}

InSection == {"InOuter", "NClaim", "InNested", "LeaveOuter"}

ForkSafe == fpc = "Forked" =>
              /\ \A t \in Threads : pc[t] \notin InSection
              /\ pcC # "CIn"

\* Every thread inside a section holds its outer slot (what Drain waits for).
InsideHolds == \A t \in Threads : pc[t] \in InSection =>
                 outerS[t] \in Slots /\ owner[outerS[t]] = t

NestedNeverWaits == \A t \in Threads : pc[t] = "NClaim" => ENABLED NClaim(t)
TryNeverWaits == pcC = "CClaim" => ENABLED CClaim
=============================================================================
