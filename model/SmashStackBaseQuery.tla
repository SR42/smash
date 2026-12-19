------------------------- MODULE SmashStackBaseQuery -------------------------
(*
 * smash's lazy stack-base query against glibc's pthread_getattr_np
 * (smash_heap.h computeThreadStackBase / SmashHeap::threadInit).
 *
 * callsiteArena() needs the thread's stack base; smash resolved it on the
 * thread's FIRST allocation with pthread_getattr_np(pthread_self()). glibc's
 * pthread_getattr_np(T) takes T's descriptor lock (lll_lock, not recursive)
 * and, holding it, realloc()s the affinity mask. If that realloc is the
 * calling thread's first allocation, smash's query nests a second
 * pthread_getattr_np(self) inside it:
 *   - target = self: the thread waits on the lock it holds (Ruby: every
 *     thread's first act is native_thread_init_stack -> pthread_getattr_np;
 *     every Puma / Rails 7.2 thread hung at birth);
 *   - target = another thread whose first allocation is likewise nested:
 *     two threads, each holding the other's lock (lock-order cycle).
 * smash's reentrancy guard (computing) only stops smash's OWN nested query.
 *
 * Fix (Prime = TRUE): threadInit resolves the base before the thread runs
 * app code, holding no lock; the realloc glibc makes inside THAT query finds
 * the guard set. Every later allocation finds the base cached and never
 * queries, so every lock acquisition is made holding no lock.
 *
 * Each thread runs: [prime] then one app pthread_getattr_np(target), target
 * chosen nondeterministically (itself or the other thread).
 *
 * TLC (deadlock checking ON: the only terminal state is all threads done):
 *   SmashStackBaseQuery_lazy_buggy.cfg         -> NoSelfWait violated
 *   SmashStackBaseQuery_lazy_cross_buggy.cfg   (CrossOnly) -> Deadlock reached
 *   SmashStackBaseQuery_prime_fixed.cfg        -> No error
 *   SmashStackBaseQuery_prime_cross_fixed.cfg  (CrossOnly) -> No error
 * Companion proofs: SmashStackBaseQuery.lean.
 *)
EXTENDS Naturals

CONSTANTS Prime, CrossOnly, Threads, None   \* CrossOnly: the app only queries the OTHER thread

VARIABLES pc, owner, base, computing, target

vars == <<pc, owner, base, computing, target>>

Init == /\ pc = [t \in Threads |-> "start"]
        /\ owner = [l \in Threads |-> None]       \* descriptor lock of thread l
        /\ base = [t \in Threads |-> FALSE]       \* g_arena_stack_base cached
        /\ computing = [t \in Threads |-> FALSE]  \* smash's reentrancy guard
        /\ target = [t \in Threads |-> None]

Free(l) == owner[l] = None

\* threadInit (fixed only): smash's own query, guard set, holding no lock.
Start(t) == /\ pc[t] = "start"
            /\ IF Prime
                 THEN /\ computing' = [computing EXCEPT ![t] = TRUE]
                      /\ pc' = [pc EXCEPT ![t] = "pAcq"]
                 ELSE /\ pc' = [pc EXCEPT ![t] = "app"]
                      /\ UNCHANGED computing
            /\ UNCHANGED <<owner, base, target>>

PAcq(t) == /\ pc[t] = "pAcq" /\ Free(t)
           /\ owner' = [owner EXCEPT ![t] = t]
           /\ pc' = [pc EXCEPT ![t] = "pRealloc"]
           /\ UNCHANGED <<base, computing, target>>

\* glibc's realloc inside smash's own query: the guard is set, no query.
PRealloc(t) == /\ pc[t] = "pRealloc"
               /\ pc' = [pc EXCEPT ![t] = "pRel"]
               /\ UNCHANGED <<owner, base, computing, target>>

PRel(t) == /\ pc[t] = "pRel"
           /\ owner' = [owner EXCEPT ![t] = None]
           /\ base' = [base EXCEPT ![t] = TRUE]
           /\ computing' = [computing EXCEPT ![t] = FALSE]
           /\ pc' = [pc EXCEPT ![t] = "app"]
           /\ UNCHANGED target

\* The app calls pthread_getattr_np(u).
App(t) == /\ pc[t] = "app"
          /\ \E u \in Threads : /\ (CrossOnly => u # t)
                                /\ target' = [target EXCEPT ![t] = u]
          /\ pc' = [pc EXCEPT ![t] = "aAcq"]
          /\ UNCHANGED <<owner, base, computing>>

AAcq(t) == /\ pc[t] = "aAcq" /\ Free(target[t])
           /\ owner' = [owner EXCEPT ![target[t]] = t]
           /\ pc' = [pc EXCEPT ![t] = "aRealloc"]
           /\ UNCHANGED <<base, computing, target>>

\* glibc's realloc, under target's lock: smash queries iff the base is not
\* cached and its guard is clear.
ARealloc(t) == /\ pc[t] = "aRealloc"
               /\ IF ~base[t] /\ ~computing[t]
                    THEN /\ computing' = [computing EXCEPT ![t] = TRUE]
                         /\ pc' = [pc EXCEPT ![t] = "sAcq"]
                    ELSE /\ pc' = [pc EXCEPT ![t] = "aRel"]
                         /\ UNCHANGED computing
               /\ UNCHANGED <<owner, base, target>>

\* smash's nested pthread_getattr_np(self): needs t's own lock.
SAcq(t) == /\ pc[t] = "sAcq" /\ Free(t)
           /\ owner' = [owner EXCEPT ![t] = t]
           /\ pc' = [pc EXCEPT ![t] = "sRel"]
           /\ UNCHANGED <<base, computing, target>>

SRel(t) == /\ pc[t] = "sRel"
           /\ owner' = [owner EXCEPT ![t] = None]
           /\ base' = [base EXCEPT ![t] = TRUE]
           /\ computing' = [computing EXCEPT ![t] = FALSE]
           /\ pc' = [pc EXCEPT ![t] = "aRel"]
           /\ UNCHANGED target

ARel(t) == /\ pc[t] = "aRel"
           /\ owner' = [owner EXCEPT ![target[t]] = None]
           /\ pc' = [pc EXCEPT ![t] = "done"]
           /\ UNCHANGED <<base, computing, target>>

\* All threads finished: the intended terminal state (stutter).
Finished == /\ \A t \in Threads : pc[t] = "done"
            /\ UNCHANGED vars

Next == \/ \E t \in Threads : Start(t) \/ PAcq(t) \/ PRealloc(t) \/ PRel(t)
                              \/ App(t) \/ AAcq(t) \/ ARealloc(t)
                              \/ SAcq(t) \/ SRel(t) \/ ARel(t)
        \/ Finished

Spec == Init /\ [][Next]_vars

TypeOK == /\ pc \in [Threads -> {"start", "pAcq", "pRealloc", "pRel", "app", "aAcq",
                                 "aRealloc", "sAcq", "sRel", "aRel", "done"}]
          /\ owner \in [Threads -> Threads \cup {None}]

\* No thread ever waits for a lock it holds itself.
NoSelfWait == \A t \in Threads : ~(pc[t] = "sAcq" /\ owner[t] = t)

\* Every lock acquisition is made holding no lock (no hold-and-wait), which
\* rules out every wait-for cycle.
NoHoldAndWait == \A t \in Threads :
    pc[t] \in {"pAcq", "aAcq", "sAcq"} => \A l \in Threads : owner[l] # t
=============================================================================
