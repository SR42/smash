--------------------------- MODULE SmashAllocSettle ---------------------------
(*
 * Fresh malloc blocks the KERNEL can write (compressor_thread.h
 * settleAllocPage / holdCachedRange / allocHeld; smash_heap.cpp
 * ThreadCache::refill).
 *
 * glibc's pthread_getattr_np reallocs a cpuset buffer and fills it with an
 * internal sched_getaffinity: a kernel-mode write no interposer sees and the
 * fault handler never serves. If the block is on a page smash made
 * inaccessible, the write fails with EFAULT (every HotSpot thread start
 * after the heap went cold).
 *
 * One page. The application gets a block on it in two ways:
 *   Refill   a refill hands out a slot on the page whatever its state (the
 *            slab's fallback slots), then settles it (Settle = "full":
 *            hold := Hold; user-mode touch; if the page is not ACTIVE,
 *            settle under the page lock and loop; if it is but Phase 1 used
 *            the hold more than once meanwhile, loop; "touch": the touch only;
 *            "none": master);
 *   Pop      the lean malloc pops a slot the thread cache held. No check,
 *            unless the scan marked the lane stale: then the slow path runs
 *            the same settle loop on the slot first. A slot enters the
 *            cache by a lean free only while the page tag is warm (TAP:
 *            ACTIVE and cold < Close at the last Phase 1).
 * After it gets the block, the kernel writes it before Phase 1 has run
 * Window + 1 more times (Window = 0: before the next Phase 1 pass, as in
 * pthread_getattr_np, microseconds later; Window = 1: up to a full tick
 * later).
 *
 * The compressor runs ticks: Phase 1 (cold streak; a hold is used up and
 * restarts the streak), the cached-slot scan (Scan: a lane not yet stale is
 * marked stale and its page held for ScanHold ticks and restored if needed;
 * a stale lane is left alone), Phase 2 (decide on cold >= Floor and no hold; CAS
 * ACTIVE -> COMPRESSING under the page lock; Dekker re-check of the hold;
 * make it inaccessible), and optionally Phase 3 (Phase3: arm ACTIVE pages
 * PROT_READ regardless of coldness: CAS ACTIVE -> MONITORING, then under the
 * lock re-check the hold and mprotect).
 *
 * States: "A" ACTIVE (plain RW), "C" COMPRESSING (lock held; still RW until
 * the hold re-check passes, protected after: `protecting`), "M" MONITORING
 * claimed but not yet protected (RW), "X" inaccessible (COMPRESSED:
 * PROT_NONE / uffd MISSING; or an armed PROT_READ / PROT_NONE). A user-mode
 * touch of "X" faults and the handler restores it (cold := Close, the TAP
 * refault probation); a touch of a protecting page waits for the compressor.
 *
 * TLC (run with -deadlock: bounded by MaxTicks), NoKernelEfault:
 *   _master_buggy, _touchonly_buggy, _nodekker_buggy, _noscan_buggy,
 *   _hold2_phase3_buggy                                    -> violated
 *   _fixed (floor 4, close 2, window 1), _floor2_window0_fixed,
 *   _phase3_refill_fixed, _noscanhold_fixed                -> holds
 *   documented residuals                                   -> violated:
 *   _floor2_window1_buggy, _floor1_window0_buggy (a slot freed into the
 *     cache after a scan and popped before the next is not settled; at
 *     floor <= close + 1 (window 1) or floor = close (window 0) the next
 *     Phase 2 can compress it), _phase3_residual_buggy (Phase 3 arms
 *     regardless of coldness, so the same pop loses on a Phase 3 config),
 *     _straddle_residual_buggy (a pop preempted between its load and store
 *     of the lane count drops the stale bit).
 *)
EXTENDS Naturals

CONSTANTS Settle,    \* "none" | "touch" | "full"
          Hold,      \* ticks of hold a settle sets (0 = no hold)
          ScanHold,  \* ticks of hold the scan sets on a lane it marks stale
          Dekker,    \* compressor re-checks the hold after its CAS
          Scan,      \* the cached-slot scan runs
          Cache,     \* the thread-cache path exists
          Phase3,    \* Phase 3 PROT_READ arms run
          Floor,     \* cold ticks before compression (>= 1)
          Close,     \* TAP cooling threshold (1 <= Close <= Floor)
          Window,    \* Phase 1 passes after return the kernel write may trail (0 or 1)
          Straddle,  \* Phase 1 passes a lean pop may span between its load and
                     \* store of the lane count (0: none; 1: preempted a tick)
          MaxTicks

ASSUME Settle \in {"none", "touch", "full"} /\ Hold \in Nat /\ ScanHold \in Nat /\ Floor >= 1
       /\ Close >= 1 /\ Close <= Floor /\ Window \in {0, 1} /\ Straddle \in {0, 1}
       /\ MaxTicks \in Nat

Min(a, b) == IF a < b THEN a ELSE b

VARIABLES st, cold, hold, tag, acc, cpc, ticks, apc, cached, fresh, p1Since, efault

vars == <<st, cold, hold, tag, acc, cpc, ticks, apc, cached, fresh, p1Since, efault>>

Init == /\ st \in {"A", "X"}            \* the heap may already be cold
        /\ cold \in 0..Floor
        /\ hold = 0
        /\ tag = (st = "A" /\ cold < Close)
        /\ acc = FALSE
        /\ cpc = "p1"
        /\ ticks = 0
        /\ apc = "idle"
        /\ cached = "no"         \* "no" | "yes" | "stale" (lane bit set)
        /\ fresh = FALSE
        /\ p1Since = 0
        /\ efault = FALSE

lockHeld == cpc \in {"chk", "fin"}      \* compressPage holds the page lock
\* compressPage changes protection only after its hold re-check (Fin): a
\* COMPRESSING page before that is still RW.
protecting == st = "C" /\ cpc = "fin"

\* ---------------- compressor ----------------
P1 == /\ cpc = "p1"
      /\ LET c0 == IF st = "A" /\ acc THEN 0 ELSE Min(cold + 1, Floor)
             c1 == IF hold > 0 THEN 0 ELSE c0
         IN /\ cold' = c1
            /\ tag' = (st = "A" /\ c1 < Close)
      /\ hold' = IF hold > 0 THEN hold - 1 ELSE 0
      /\ acc' = FALSE
      /\ p1Since' = IF fresh THEN Min(p1Since + 1, 2) ELSE p1Since
      /\ apc' = IF apc = "pop0" THEN "pop1" ELSE apc
      /\ cpc' = "scan"
      /\ UNCHANGED <<st, ticks, cached, fresh, efault>>

\* markCachedLanes + holdCachedRange: tryLock may fail (page busy), then the
\* page waits a tick. The hold never lowers a settle's.
ScanStep == /\ cpc = "scan"
            /\ IF Scan /\ cached = "yes"
                 THEN /\ cached' = "stale"
                      /\ hold' = IF hold < ScanHold THEN ScanHold ELSE hold
                      /\ st' \in IF st \in {"X", "M"} THEN {"A", st} ELSE {st}
                 ELSE UNCHANGED <<hold, st, cached>>
            /\ cpc' = "p2"
            /\ UNCHANGED <<cold, tag, acc, ticks, apc, fresh, p1Since, efault>>

P2 == /\ cpc = "p2"
      /\ cpc' = IF st = "A" /\ cold >= Floor /\ hold = 0 THEN "cas" ELSE "p3"
      /\ UNCHANGED <<st, cold, hold, tag, acc, ticks, apc, cached, fresh, p1Since, efault>>

Cas == /\ cpc = "cas"
       /\ IF st = "A" THEN st' = "C" /\ cpc' = "chk" ELSE UNCHANGED st /\ cpc' = "p3"
       /\ UNCHANGED <<cold, hold, tag, acc, ticks, apc, cached, fresh, p1Since, efault>>

Chk == /\ cpc = "chk"
       /\ IF Dekker /\ hold > 0 THEN st' = "A" /\ cpc' = "p3" ELSE UNCHANGED st /\ cpc' = "fin"
       /\ UNCHANGED <<cold, hold, tag, acc, ticks, apc, cached, fresh, p1Since, efault>>

Fin == /\ cpc = "fin"
       /\ st' = "X"
       /\ cpc' = "p3"
       /\ UNCHANGED <<cold, hold, tag, acc, ticks, apc, cached, fresh, p1Since, efault>>

P3 == /\ cpc = "p3"
      /\ IF Phase3 /\ st = "A" /\ hold = 0 THEN st' = "M" /\ cpc' = "p3chk"
                                           ELSE UNCHANGED st /\ cpc' = "end"
      /\ UNCHANGED <<cold, hold, tag, acc, ticks, apc, cached, fresh, p1Since, efault>>

\* flushPhase3Run: under the page lock, after a fence.
P3Chk == /\ cpc = "p3chk"
         /\ st' = IF st = "M" THEN (IF Dekker /\ hold > 0 THEN "A" ELSE "X") ELSE st
         /\ cpc' = "end"
         /\ UNCHANGED <<cold, hold, tag, acc, ticks, apc, cached, fresh, p1Since, efault>>

EndTick == /\ cpc = "end" /\ ticks < MaxTicks
           /\ ticks' = ticks + 1
           /\ cpc' = "p1"
           /\ UNCHANGED <<st, cold, hold, tag, acc, apc, cached, fresh, p1Since, efault>>

\* ---------------- application ----------------
Got == fresh' = TRUE /\ p1Since' = 0

\* A refill hands out a slot on the page (takeSlot resets the streak of a
\* resident page; a slot on a compressed page leaves it).
Refill == /\ apc = "idle" /\ ~fresh /\ ~efault
          /\ cold' = IF st = "A" THEN 0 ELSE cold
          /\ IF Settle = "none" THEN Got /\ UNCHANGED apc
             ELSE IF Settle = "touch" THEN apc' = "touch" /\ UNCHANGED <<fresh, p1Since>>
             ELSE apc' = "sethold" /\ UNCHANGED <<fresh, p1Since>>
          /\ UNCHANGED <<st, hold, tag, acc, cpc, ticks, cached, efault>>

SetHold == /\ apc = "sethold"
           /\ hold' = Hold
           /\ apc' = "touch"
           /\ UNCHANGED <<st, cold, tag, acc, cpc, ticks, cached, fresh, p1Since, efault>>

\* User-mode write of one byte of the block.
Touch == /\ apc = "touch" /\ ~protecting   \* a fault there waits on the lock
         /\ IF st = "X" THEN st' = "A" /\ cold' = Close /\ acc' = TRUE
                        ELSE UNCHANGED <<st, cold, acc>>
         /\ IF Settle = "touch" THEN Got /\ apc' = "idle" ELSE apc' = "check" /\ UNCHANGED <<fresh, p1Since>>
         /\ UNCHANGED <<hold, tag, cpc, ticks, cached, efault>>

\* Return only if at most one Phase 1 pass used the hold since it was stored
\* (the thread may have been descheduled between the store and here); else
\* store it again.
Check == /\ apc = "check"
         /\ IF st = "A" /\ hold + 1 >= Hold THEN Got /\ apc' = "idle"
            ELSE IF st = "A" THEN apc' = "sethold" /\ UNCHANGED <<fresh, p1Since>>
            ELSE apc' = "settle" /\ UNCHANGED <<fresh, p1Since>>
         /\ UNCHANGED <<st, cold, hold, tag, acc, cpc, ticks, cached, efault>>

\* settlePinnedLocked under the page lock, then the loop starts over.
LockedSettle == /\ apc = "settle" /\ ~lockHeld
                /\ st' = IF st \in {"X", "M"} THEN "A" ELSE st
                /\ apc' = "sethold"
                /\ UNCHANGED <<cold, hold, tag, acc, cpc, ticks, cached, fresh, p1Since, efault>>

FreeToCache == /\ Cache /\ apc = "idle" /\ ~fresh /\ cached = "no" /\ tag /\ ~efault
               /\ cached' = "yes"
               /\ UNCHANGED <<st, cold, hold, tag, acc, cpc, ticks, apc, fresh, p1Since, efault>>

\* The lean pop, in two steps: it loads the lane count (not stale), then
\* stores count - 1, which drops a stale bit the scan set in between.
PopLoad == /\ apc = "idle" /\ ~fresh /\ cached = "yes" /\ ~efault
           /\ apc' = "pop0"
           /\ UNCHANGED <<st, cold, hold, tag, acc, cpc, ticks, cached, fresh, p1Since, efault>>

PopStore == /\ apc \in (IF Straddle = 1 THEN {"pop0", "pop1"} ELSE {"pop0"})
            /\ cached' = "no"
            /\ apc' = "idle"
            /\ Got
            /\ UNCHANGED <<st, cold, hold, tag, acc, cpc, ticks, efault>>

\* A stale lane: allocate fails its compare, refill runs settleStaleLane (the
\* settle loop on the slot's page), clears the bit and pops the slot.
PopStale == /\ apc = "idle" /\ ~fresh /\ cached = "stale" /\ ~efault
            /\ cached' = "no"
            /\ apc' = "sethold"
            /\ UNCHANGED <<st, cold, hold, tag, acc, cpc, ticks, fresh, p1Since, efault>>

KernelWrite == /\ fresh /\ p1Since <= Window
               /\ efault' = (st = "X" \/ protecting)
               /\ fresh' = FALSE
               /\ UNCHANGED <<st, cold, hold, tag, acc, cpc, ticks, apc, cached, p1Since>>

\* Later than that the block is no longer fresh (out of scope).
Expire == /\ fresh /\ p1Since > Window
          /\ fresh' = FALSE
          /\ UNCHANGED <<st, cold, hold, tag, acc, cpc, ticks, apc, cached, p1Since, efault>>

Next == \/ P1 \/ ScanStep \/ P2 \/ Cas \/ Chk \/ Fin \/ P3 \/ P3Chk \/ EndTick
        \/ Refill \/ SetHold \/ Touch \/ Check \/ LockedSettle
        \/ FreeToCache \/ PopLoad \/ PopStore \/ PopStale \/ KernelWrite \/ Expire

Spec == Init /\ [][Next]_vars

NoKernelEfault == ~efault

TypeOK == /\ st \in {"A", "C", "M", "X"} /\ cold \in 0..Floor
          /\ hold \in 0..(IF Hold > ScanHold THEN Hold ELSE ScanHold)
          /\ cached \in {"no", "yes", "stale"}
          /\ p1Since \in 0..2
=============================================================================
