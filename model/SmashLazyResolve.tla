--------------------------- MODULE SmashLazyResolve ---------------------------
(*
 * SMASH_LAZY_RESOLVE (src/linux_syscall_wrappers.cpp): a wrapper's first
 * call resolves the real libc function with dlsym(RTLD_NEXT). A recursion
 * guard skips resolution when dlsym itself re-enters a wrapper on the same
 * thread; a skipped resolution leaves the pointer NULL and the wrapper fails
 * the call (ENOSYS) or falls back to a raw syscall.
 *
 * Two threads, each making its FIRST call to a different wrapper (f1, f2).
 * Thread t: Check (pointer NULL? guard set?) -> Resolve (guard set, dlsym,
 * pointer stored, guard cleared) -> Call. While resolving, dlsym may
 * re-enter a wrapper on the same thread (Nested): that call must skip
 * resolution, and may fail.
 *
 * The PerThread constant selects the guard:
 *   FALSE (pre-fix): one process-wide flag. Thread 2's Check sees thread
 *         1's flag and skips resolution: its call fails although nothing
 *         recursed (the nightly's test_log_sinks: fopen -> ENOSYS).
 *   TRUE  (fixed)  : a thread-local flag. Only the thread's own nested call
 *         can see it.
 *
 * Invariant NoSpuriousFail: a top-level call (not a nested one inside
 * dlsym) never fails.
 *
 * TLC:
 *   SmashLazyResolve_global_buggy.cfg     -> NoSpuriousFail violated
 *   SmashLazyResolve_perthread_fixed.cfg  -> No error
 *)

EXTENDS TLC

CONSTANT PerThread

Threads == {1, 2}

VARIABLES pc, resolved, guard, failed

vars == <<pc, resolved, guard, failed>>

\* guard[t]: the recursion flag thread t sees (per-thread: its own; global:
\* both threads read and write guard[1]).
GuardOf(t) == IF PerThread THEN t ELSE 1

Init == /\ pc = [t \in Threads |-> "Check"]
        /\ resolved = [t \in Threads |-> FALSE]   \* real_<f_t> != NULL
        /\ guard = [t \in Threads |-> FALSE]
        /\ failed = [t \in Threads |-> FALSE]     \* a TOP-LEVEL call failed

\* First call: pointer NULL. Guard clear -> resolve; guard set -> skip, fail.
Check(t) == /\ pc[t] = "Check"
            /\ IF resolved[t] THEN /\ pc' = [pc EXCEPT ![t] = "Done"]
                                   /\ UNCHANGED <<guard, failed>>
               ELSE IF guard[GuardOf(t)]
                    THEN /\ failed' = [failed EXCEPT ![t] = TRUE]   \* skipped: ENOSYS
                         /\ pc' = [pc EXCEPT ![t] = "Done"]
                         /\ UNCHANGED guard
                    ELSE /\ guard' = [guard EXCEPT ![GuardOf(t)] = TRUE]
                         /\ pc' = [pc EXCEPT ![t] = "Resolving"]
                         /\ UNCHANGED failed
            /\ UNCHANGED resolved

\* dlsym re-enters a wrapper on this thread: it sees the guard and skips (an
\* expected, nested failure; not counted).
Nested(t) == /\ pc[t] = "Resolving"
             /\ guard[GuardOf(t)]
             /\ UNCHANGED vars

\* dlsym returns: store the pointer, clear the guard, make the call.
Resolve(t) == /\ pc[t] = "Resolving"
              /\ resolved' = [resolved EXCEPT ![t] = TRUE]
              /\ guard' = [guard EXCEPT ![GuardOf(t)] = FALSE]
              /\ pc' = [pc EXCEPT ![t] = "Done"]
              /\ UNCHANGED failed

\* Both calls made: the intended final state.
Terminated == /\ \A t \in Threads : pc[t] = "Done"
              /\ UNCHANGED vars

Next == (\E t \in Threads : Check(t) \/ Nested(t) \/ Resolve(t)) \/ Terminated

Spec == Init /\ [][Next]_vars

NoSpuriousFail == \A t \in Threads : ~failed[t]

=============================================================================
