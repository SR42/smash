--------------------------- MODULE SmashAllocScan ---------------------------
(*
 * The cached-slot scan of SmashAllocSettle, step by step against the owner
 * thread (core/thread_cache.h ThreadCache::markCachedLanes / allocate /
 * deallocate; smash_heap.cpp refill / drain / settleStaleLane;
 * compressor_thread.h holdCachedRange).
 *
 * SmashAllocSettle models one slot and makes the scan one atomic step. Here
 * one lane of depth D holds slots of NB blocks (one page each), and the scan
 * runs as the code does, each step interleaved with the owner's:
 *   SL  n := count            (skip the lane if 0 or stale)
 *   SO  count |= kStaleBit    (atomic OR, on the count as it is then)
 *   SR  for k in 0..n-1: p := slot[k]; hold p's page one tick (restore it
 *       if it is not ACTIVE; tryLock may fail)
 * The owner's lean pop and push are a load of the count, (push) a store of
 * the slot, and a store of the count; a store drops a bit the OR set after
 * the load. Refill and drain are a load and a store of the count too.
 *
 * Read selects what SR's load of slot[k] returns:
 *   "sc"    the slot's current value;
 *   "weak"  the value the scan's core sees: a slot store can stay invisible
 *           to it (arm64: the slot and count stores are both relaxed, so the
 *           count can be seen first), until Flush or the next Phase 1 pass
 *           (assumption: a store is visible within a tick);
 *   "torn"  as "weak", or a value no store wrote (a torn or invented read of
 *           a plain store; it names no tracked page, so nothing is held).
 * The fix makes every store to a slot an atomic store, which rules "torn"
 * out (C++: a relaxed atomic load returns some value stored to it).
 *
 * WarmTag: a free puts a block in the lane only while its page is warm: the
 * lean free reads the page tag (ACTIVE, cold < Close at the last Phase 1),
 * and a free whose tag is cold re-checks the page on the slow path
 * (SmashHeap::free, Slab::tapColdSlot: ACTIVE and cold < Close now), else it
 * goes straight to the span (FreeDirect). TRUE: TAP (SMASH_AGE_ORDER=3, the
 * default), and since the fix every order (the compressor publishes the tag
 * and SmashHeap::free re-checks in every order, Slab::coldFreeEnabled).
 * FALSE: the other orders before the fix (or with SMASH_ALLOC_SETTLE=0): no
 * tag, so a free caches the block whatever its page state.
 * Latch: the slow path's re-check calls every page warm until some page has
 * been COMPRESSED (master's Span::classifySlotPage g_any_page_compressed
 * short cut; SMASH_ALLOC_SETTLE=0). Phase 2 makes a page inaccessible ("X")
 * either by compressing it (anyc) or, in classic mode, by a read-check arm
 * (PROT_NONE, ACTIVE_MONITORING), which is not a compression. The fix
 * (Span::slotPageWarmForCache) has no short cut: Latch = FALSE.
 * Straddle: 0 = no owner operation spans a Phase 1 pass (it may span every
 * step of the scan and Phase 2 of a tick); 1 = it may (preempted a tick).
 *
 * Settling (the refill batch, settleStaleLane) is one step: the page is made
 * ACTIVE and left with hold Hold - 1 or Hold (the settle loop returns only
 * while at most one Phase 1 pass used the hold it stored; SmashAllocSettle
 * proves that loop and its Dekker handshake with Phase 2).
 *
 * NoKernelEfault: the kernel's first write of a block malloc returned, before
 * Window + 1 more Phase 1 passes, finds its page ACTIVE.
 *
 * TLC (run with -deadlock: bounded by MaxTicks), floor 4 / close 2, D = 2:
 *   _weak_fixed, _sc_fixed (NB = 2, MaxTicks = 7)           -> holds
 *   _tornread_buggy (one torn read and a free straddling
 *     the OR leave a cached block unheld two ticks running)  -> violated
 *   _straddle_residual_buggy (an operation preempted across
 *     a Phase 1 pass: SmashAllocSettle's documented residual) -> violated
 *   _notap_buggy (SMASH_AGE_ORDER != 3 before the fix: a
 *     block on a page compressed while live is freed into the
 *     lane and popped again before any scan)                 -> violated
 *   _notap_fixed (the same constants with the fix: the warm
 *     rule in every order)                                   -> holds
 *   _latch_buggy (SMASH_AGE_ORDER=3, classic mode, before the
 *     fix: a page read-check armed before any page was
 *     compressed passes the re-check, its block is cached and
 *     popped)                                                -> violated
 * SmashAllocScan.lean proves the fixed configuration for unbounded ticks
 * (one tracked block, the others abstracted).
 *)
EXTENDS Naturals, FiniteSets

CONSTANTS D,         \* lane depth (slots)
          NB,        \* blocks, each on its own page
          Floor,     \* cold ticks before compression
          Close,     \* TAP warm threshold (cold < Close)
          Hold,      \* kAllocHoldTicks
          ScanHold,  \* kScanHoldTicks
          Window,    \* Phase 1 passes the kernel write may trail (0 or 1)
          Straddle,  \* 0 | 1
          Read,      \* "sc" | "weak" | "torn"
          WarmTag,   \* a free caches a block only on a warm page
          Latch,     \* the re-check calls a page warm while ~anyc
          MaxTicks

ASSUME D >= 1 /\ NB >= 1 /\ Floor >= 1 /\ Close >= 1 /\ Close <= Floor
       /\ Hold >= 1 /\ Window \in {0, 1} /\ Straddle \in {0, 1}
       /\ Read \in {"sc", "weak", "torn"}

Blocks == 1..NB
Idx == 0..(D - 1)
Min(a, b) == IF a < b THEN a ELSE b
Max(a, b) == IF a > b THEN a ELSE b

VARIABLES st, cold, hold, acc, tag, loc,
          slot, seen, cnt, sbit,
          apc, aN, aB,
          fresh, p1s,
          cpc, cN, cK, ticks, efault, anyc

vars == <<st, cold, hold, acc, tag, loc, slot, seen, cnt, sbit, apc, aN, aB,
          fresh, p1s, cpc, cN, cK, ticks, efault, anyc>>
pageVars == <<st, cold, hold, acc, tag>>
laneVars == <<slot, seen, cnt, sbit>>

\* loc: "slab" (free in its span), "app" (allocated, written), "fresh"
\* (malloc returned it, the kernel has not written it), "lane" (in the
\* lane, index < cnt), "pushing" (a lean free in flight).
InLane(b) == \E k \in Idx : k < cnt /\ slot[k] = b

Init == /\ st = [b \in Blocks |-> "A"]
        /\ cold \in [Blocks -> {0, Floor}]
        /\ hold = [b \in Blocks |-> 0]
        /\ acc = [b \in Blocks |-> FALSE]
        /\ tag = [b \in Blocks |-> cold[b] < Close]
        /\ loc \in [Blocks -> {"slab", "app"}]
        /\ slot = [k \in Idx |-> 0]
        /\ seen = [k \in Idx |-> 0]
        /\ cnt = 0
        /\ sbit = FALSE
        /\ apc = "idle" /\ aN = 0 /\ aB = 0
        /\ fresh = 0 /\ p1s = 0
        /\ cpc = "p1" /\ cN = 0 /\ cK = 0 /\ ticks = 0
        /\ efault = FALSE
        /\ anyc = FALSE

\* Make the pages of the blocks in set S ACTIVE with a settle's hold.
Settle(S) == \E h \in {Hold - 1, Hold} :
    /\ st' = [b \in Blocks |-> IF b \in S THEN "A" ELSE st[b]]
    /\ hold' = [b \in Blocks |-> IF b \in S THEN Max(hold[b], h) ELSE hold[b]]
    /\ acc' = [b \in Blocks |-> IF b \in S THEN TRUE ELSE acc[b]]
LaneSet == {slot[k] : k \in {i \in Idx : i < cnt}}

\* ---------------- compressor ----------------
P1 == /\ cpc = "p1" /\ ~efault
      /\ (Straddle = 1 \/ apc = "idle")
      /\ LET c(b) == IF hold[b] > 0 THEN 0
                     ELSE IF st[b] = "A" /\ acc[b] THEN 0 ELSE Min(cold[b] + 1, Floor)
         IN /\ cold' = [b \in Blocks |-> c(b)]
            /\ tag' = [b \in Blocks |-> st[b] = "A" /\ c(b) < Close]
      /\ hold' = [b \in Blocks |-> IF hold[b] > 0 THEN hold[b] - 1 ELSE 0]
      /\ acc' = [b \in Blocks |-> FALSE]
      /\ p1s' = IF fresh # 0 THEN Min(p1s + 1, 2) ELSE p1s
      /\ seen' = slot
      /\ cpc' = "sl"
      /\ UNCHANGED <<anyc, st, loc, slot, cnt, sbit, apc, aN, aB, fresh, cN, cK, ticks, efault>>

SL == /\ cpc = "sl"
      /\ cN' = cnt
      /\ cpc' = IF cnt = 0 \/ sbit THEN "p2" ELSE "so"
      /\ UNCHANGED <<anyc, st, cold, hold, acc, tag, loc, slot, seen, cnt, sbit, apc, aN, aB,
                     fresh, p1s, cK, ticks, efault>>

SO == /\ cpc = "so"
      /\ sbit' = TRUE
      /\ cK' = 0
      /\ cpc' = "sr"
      /\ UNCHANGED <<anyc, st, cold, hold, acc, tag, loc, slot, seen, cnt, apc, aN, aB,
                     fresh, p1s, cN, ticks, efault>>

ReadVals(k) == CASE Read = "sc"   -> {slot[k]}
               []   Read = "weak" -> {seen[k]}
               []   Read = "torn" -> {seen[k], 0}

SR == /\ cpc = "sr"
      /\ cK < Min(cN, D)
      /\ \E v \in ReadVals(cK) :
           IF v = 0 THEN UNCHANGED <<st, hold>>
           ELSE /\ hold' = [hold EXCEPT ![v] = Max(@, ScanHold)]
                /\ st' \in {[st EXCEPT ![v] = "A"], st}   \* tryLock may fail
      /\ cK' = cK + 1
      /\ cpc' = IF cK + 1 >= Min(cN, D) THEN "p2" ELSE "sr"
      /\ UNCHANGED <<anyc, cold, acc, tag, loc, slot, seen, cnt, sbit, apc, aN, aB,
                     fresh, p1s, cN, ticks, efault>>

\* Phase 2: any subset of the unheld ACTIVE pages at the floor. With Latch
\* (only then does it matter) each is compressed or read-check armed.
P2 == /\ cpc = "p2"
      /\ \E S \in SUBSET {b \in Blocks : st[b] = "A" /\ cold[b] >= Floor /\ hold[b] = 0} :
           /\ st' = [b \in Blocks |-> IF b \in S THEN "X" ELSE st[b]]
           /\ anyc' \in IF Latch /\ S # {} THEN {anyc, TRUE} ELSE {anyc}
      /\ cpc' = "end"
      /\ cN' = 0 /\ cK' = 0      \* dead after the scan (fewer states)
      /\ UNCHANGED <<cold, hold, acc, tag, loc, slot, seen, cnt, sbit, apc, aN, aB,
                     fresh, p1s, ticks, efault>>

EndTick == /\ cpc = "end" /\ ticks < MaxTicks
           /\ ticks' = ticks + 1
           /\ cpc' = "p1"
           /\ UNCHANGED <<anyc, st, cold, hold, acc, tag, loc, slot, seen, cnt, sbit, apc, aN, aB,
                          fresh, p1s, cN, cK, efault>>

\* ---------------- owner thread ----------------
Idle == apc = "idle" /\ ~efault

\* allocate(): stale lane -> refill's settleStaleLane path (settle every
\* slot, clear the bit, pop the top), one step: the scan leaves a stale
\* lane's count alone.
PopStale == /\ Idle /\ fresh = 0 /\ sbit /\ cnt > 0
            /\ Settle(LaneSet)
            /\ LET b == slot[cnt - 1] IN
                 /\ fresh' = b /\ p1s' = 0
                 /\ loc' = [loc EXCEPT ![b] = "fresh"]
            /\ cnt' = cnt - 1 /\ sbit' = FALSE
            /\ UNCHANGED <<anyc, cold, tag, slot, seen, apc, aN, aB, cpc, cN, cK, ticks, efault>>

\* Lean pop: load the count (not stale, not empty) ...
PopLoad == /\ Idle /\ fresh = 0 /\ ~sbit /\ cnt > 0
           /\ apc' = "popL" /\ aN' = cnt
           /\ UNCHANGED <<anyc, st, cold, hold, acc, tag, loc, slot, seen, cnt, sbit, aB,
                          fresh, p1s, cpc, cN, cK, ticks, efault>>
\* ... store count - 1 (drops a bit set in between), return the slot.
PopStore == /\ apc = "popL"
            /\ cnt' = aN - 1 /\ sbit' = FALSE
            /\ LET b == slot[aN - 1] IN
                 /\ fresh' = b /\ p1s' = 0
                 /\ loc' = [loc EXCEPT ![b] = "fresh"]
            /\ apc' = "idle"
            /\ aN' = 0
            /\ UNCHANGED <<anyc, st, cold, hold, acc, tag, slot, seen, aB, cpc, cN, cK, ticks, efault>>

\* Empty lane: refill. Load the count (0) ...
RefillLoad == /\ Idle /\ fresh = 0 /\ ~sbit /\ cnt = 0
              /\ \E b \in Blocks : loc[b] = "slab"
              /\ apc' = "refillL"
              /\ UNCHANGED <<anyc, st, cold, hold, acc, tag, loc, slot, seen, cnt, sbit, aN, aB,
                             fresh, p1s, cpc, cN, cK, ticks, efault>>
\* ... settle the batch, store its slots and the count, return the last.
RefillStore == /\ apc = "refillL"
               /\ \E r \in Blocks, keep \in SUBSET Blocks :
                    /\ loc[r] = "slab" /\ r \notin keep
                    /\ \A b \in keep : loc[b] = "slab"
                    /\ Cardinality(keep) <= D - 1
                    /\ Settle(keep \cup {r})
                    /\ \E order \in [Idx -> keep \cup {0}] :
                         /\ \A b \in keep : \E k \in Idx : k < Cardinality(keep) /\ order[k] = b
                         /\ \A k \in Idx : (k < Cardinality(keep)) = (order[k] # 0)
                         /\ slot' = [k \in Idx |-> IF k < Cardinality(keep) THEN order[k] ELSE slot[k]]
                         /\ seen' = IF Read = "sc" THEN slot' ELSE seen
                         /\ cnt' = Cardinality(keep)
                    /\ loc' = [b \in Blocks |-> IF b = r THEN "fresh"
                                                ELSE IF b \in keep THEN "lane" ELSE loc[b]]
                    /\ fresh' = r /\ p1s' = 0
               /\ sbit' = FALSE
               /\ apc' = "idle"
               /\ UNCHANGED <<anyc, cold, tag, aN, aB, cpc, cN, cK, ticks, efault>>

\* deallocate() on a stale lane: drain() settles the lane and clears the
\* bit (one step, as PopStale); the free then retries.
PushStale == /\ Idle /\ sbit
             /\ \E b \in Blocks : loc[b] = "app"
             /\ Settle(LaneSet)
             /\ sbit' = FALSE
             /\ UNCHANGED <<anyc, cold, tag, loc, slot, seen, cnt, apc, aN, aB, fresh, p1s,
                            cpc, cN, cK, ticks, efault>>

\* Free into the lane (the lean free, or SmashHeap::free after its
\* re-check): load the count ...
PushLoad == /\ Idle /\ ~sbit /\ cnt < D
            /\ \E b \in Blocks :
                 /\ loc[b] = "app"
                 /\ (~WarmTag \/ tag[b] \/ (Latch /\ ~anyc) \/
                     (st[b] = "A" /\ cold[b] < Close))
                 /\ aB' = b /\ loc' = [loc EXCEPT ![b] = "pushing"]
            /\ apc' = "pushL" /\ aN' = cnt
            /\ UNCHANGED <<anyc, st, cold, hold, acc, tag, slot, seen, cnt, sbit, fresh, p1s,
                           cpc, cN, cK, ticks, efault>>
\* ... store the slot ...
PushSlot == /\ apc = "pushL"
            /\ slot' = [slot EXCEPT ![aN] = aB]
            /\ seen' = IF Read = "sc" THEN slot' ELSE seen
            /\ apc' = "pushW"
            /\ UNCHANGED <<anyc, st, cold, hold, acc, tag, loc, cnt, sbit, aN, aB, fresh, p1s,
                           cpc, cN, cK, ticks, efault>>
\* ... store count + 1 (drops a bit set since the load).
PushStore == /\ apc = "pushW"
             /\ cnt' = aN + 1 /\ sbit' = FALSE
             /\ loc' = [loc EXCEPT ![aB] = "lane"]
             /\ apc' = "idle"
             /\ aN' = 0 /\ aB' = 0
             /\ UNCHANGED <<anyc, st, cold, hold, acc, tag, slot, seen, fresh, p1s,
                            cpc, cN, cK, ticks, efault>>

\* Full lane: drain() loads the count ...
DrainLoad == /\ Idle /\ ~sbit /\ cnt = D
             /\ \E b \in Blocks : loc[b] = "app"
             /\ apc' = "drainL" /\ aN' = cnt
             /\ UNCHANGED <<anyc, st, cold, hold, acc, tag, loc, slot, seen, cnt, sbit, aB,
                            fresh, p1s, cpc, cN, cK, ticks, efault>>
\* ... returns the top half to the slab and stores the count.
DrainStore == /\ apc = "drainL"
              /\ LET start == aN - (IF aN \div 2 = 0 THEN aN ELSE aN \div 2)
                     out == {slot[k] : k \in {i \in Idx : i >= start /\ i < aN}}
                 IN /\ cnt' = start
                    /\ loc' = [b \in Blocks |-> IF b \in out THEN "slab" ELSE loc[b]]
              /\ sbit' = FALSE
              /\ apc' = "idle"
              /\ aN' = 0
              /\ UNCHANGED <<anyc, st, cold, hold, acc, tag, slot, seen, aB, fresh, p1s,
                             cpc, cN, cK, ticks, efault>>

\* Any other free (cold page, aged span, ...): straight to the slab.
FreeDirect == /\ Idle
              /\ \E b \in Blocks : loc[b] = "app" /\ loc' = [loc EXCEPT ![b] = "slab"]
              /\ UNCHANGED <<anyc, st, cold, hold, acc, tag, slot, seen, cnt, sbit, apc, aN, aB,
                             fresh, p1s, cpc, cN, cK, ticks, efault>>

\* A user-mode access of an allocated block (a fault restores its page).
Touch == /\ ~efault
         /\ \E b \in Blocks :
              /\ loc[b] = "app"
              /\ st' = [st EXCEPT ![b] = "A"] /\ acc' = [acc EXCEPT ![b] = TRUE]
         /\ UNCHANGED <<anyc, cold, hold, tag, loc, slot, seen, cnt, sbit, apc, aN, aB,
                        fresh, p1s, cpc, cN, cK, ticks, efault>>

KernelWrite == /\ fresh # 0 /\ p1s <= Window /\ ~efault
               /\ efault' = (st[fresh] = "X")
               /\ acc' = [acc EXCEPT ![fresh] = TRUE]
               /\ loc' = [loc EXCEPT ![fresh] = "app"]
               /\ fresh' = 0
               /\ UNCHANGED <<anyc, st, cold, hold, tag, slot, seen, cnt, sbit, apc, aN, aB,
                              cpc, cN, cK, ticks>>
               /\ p1s' = 0

Expire == /\ fresh # 0 /\ p1s > Window
          /\ loc' = [loc EXCEPT ![fresh] = "app"]
          /\ fresh' = 0
          /\ UNCHANGED <<anyc, st, cold, hold, acc, tag, slot, seen, cnt, sbit, apc, aN, aB,
                         cpc, cN, cK, ticks, efault>>
          /\ p1s' = 0

\* "weak"/"torn": a slot store becomes visible to the scan's core.
Flush == /\ Read # "sc"
         /\ \E k \in Idx : seen[k] # slot[k] /\ seen' = [seen EXCEPT ![k] = slot[k]]
         /\ UNCHANGED <<anyc, st, cold, hold, acc, tag, loc, slot, cnt, sbit, apc, aN, aB,
                        fresh, p1s, cpc, cN, cK, ticks, efault>>

Next == \/ P1 \/ SL \/ SO \/ SR \/ P2 \/ EndTick
        \/ PopStale \/ PopLoad \/ PopStore \/ RefillLoad \/ RefillStore
        \/ PushStale \/ PushLoad \/ PushSlot \/ PushStore \/ DrainLoad \/ DrainStore
        \/ FreeDirect \/ Touch \/ KernelWrite \/ Expire \/ Flush

Spec == Init /\ [][Next]_vars

NoKernelEfault == ~efault

\* The lane and loc agree (outside an in-flight lean operation).
LaneConsistent == apc = "idle" =>
    \A b \in Blocks : (loc[b] = "lane") <=> InLane(b)

TypeOK == /\ st \in [Blocks -> {"A", "X"}]
          /\ cold \in [Blocks -> 0..Floor]
          /\ cnt \in 0..D
          /\ loc \in [Blocks -> {"slab", "app", "fresh", "lane", "pushing"}]
=============================================================================
