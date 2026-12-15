--------------------------- MODULE SmashBlockedFault ---------------------------
(*
 * SmashBlockedFault -- glibc freeing cached thread stacks with every signal
 * blocked, racing the compressor's reclaim of the DTVs it reads.
 * Companion: SmashBlockedFault.lean.
 *
 * Found with clangd under smash (it died with SIGBUS after closing files:
 * its per-file worker threads exit) and rust-analyzer / cargo at shutdown.
 * Cores: the dying thread in start_thread -> __nptl_deallocate_stack ->
 * __nptl_free_stacks -> _dl_deallocate_tls, signal mask "all blocked but
 * 7, 9, 19, 33" (the kernel unblocked the SIGBUS it forced).
 *
 * glibc keeps exited threads' stacks in a cache. A detached thread's exit
 * blocks every signal, queues its own stack and, when the cache is over its
 * limit, frees the oldest cached stacks, reading each one's DTV (an object
 * ld.so allocated at pthread_create). A smash fault there cannot be
 * handled: with the fault signal blocked the kernel forces the default
 * action and the process dies.
 *
 * Threads: "old" (exits first; its stack is cached) and "ex" (exits later and
 * overflows the cache, freeing old's stack, then its own). Each DTV is one
 * page.
 *   loc   where the DTVs live: "smash" (smash heap: the compressor may
 *         reclaim an untouched page) or "system" (never reclaimed)
 *   prot  per DTV: "RW" | "NONE" (reclaimed)
 * A live thread may touch its own DTV (TLS access; a user-mode fault is
 * handled, so the page comes back). A cached stack's DTV is touched by no
 * one.
 *
 * Mode:
 *   "smash"   before the fix: ld.so's DTVs are smash memory.
 *   "warm"    an alternative rejected here: smash touches the exiting
 *             thread's own DTV before glibc blocks signals (a pthread key
 *             destructor runs then). The cached ones stay cold.
 *   "system"  the fix: ld.so's allocations come from the system allocator.
 *
 * Invariant Alive: the process is never killed by a blocked-signal fault.
 *   _smash_buggy.cfg   old exits, its DTV is reclaimed, ex exits: dies
 *   _warm_buggy.cfg    the same: ex's own DTV is warm, old's is not
 *   _system_fixed.cfg  no error
 *)
EXTENDS Naturals

CONSTANTS Mode   \* "smash" | "warm" | "system"

Threads == {"old", "ex"}

VARIABLES st,    \* [Threads -> {"live", "cached", "exiting", "freed"}]
          prot,  \* [Threads -> {"RW", "NONE"}]
          dead   \* ghost: killed by a fault with the signal blocked

vars == << st, prot, dead >>

Reclaimable(t) == Mode # "system" /\ prot[t] = "RW" /\ st[t] # "freed"

Init == st = [t \in Threads |-> "live"] /\ prot = [t \in Threads |-> "RW"] /\ dead = FALSE

\* old exits (joined, or detached under the cache limit): its stack is cached.
OldExit == st["old"] = "live" /\ st' = [st EXCEPT !["old"] = "cached"] /\ UNCHANGED << prot, dead >>

\* The compressor reclaims an untouched DTV page.
Reclaim(t) == Reclaimable(t) /\ prot' = [prot EXCEPT ![t] = "NONE"] /\ UNCHANGED << st, dead >>

\* A live thread's own TLS access: a user-mode fault, handled.
Touch(t) == st[t] = "live" /\ prot[t] = "NONE" /\ prot' = [prot EXCEPT ![t] = "RW"] /\ UNCHANGED << st, dead >>

\* ex's exit, after old's: key destructors (warm: touch own DTV), then
\* every signal is blocked.
ExBlock == st["ex"] = "live" /\ st["old"] = "cached"
    /\ st' = [st EXCEPT !["ex"] = "exiting"]
    /\ prot' = (IF Mode = "warm" THEN [prot EXCEPT !["ex"] = "RW"] ELSE prot)
    /\ UNCHANGED dead

\* Signals blocked: the cache overflows, glibc frees old's stack and then
\* ex's own, reading each DTV. A reclaimed one kills the process.
ExFree == st["ex"] = "exiting"
    /\ dead' = (dead \/ prot["old"] # "RW" \/ prot["ex"] # "RW")
    /\ st' = [t \in Threads |-> "freed"]
    /\ UNCHANGED prot

\* Terminal: every stack freed (stuttering, so TLC's deadlock check passes).
Done == \A t \in Threads : st[t] = "freed"
Finished == Done /\ UNCHANGED vars

Next == OldExit \/ ExBlock \/ ExFree \/ Finished \/ \E t \in Threads : Reclaim(t) \/ Touch(t)
Spec == Init /\ [][Next]_vars

TypeOK == st \in [Threads -> {"live", "cached", "exiting", "freed"}]
          /\ prot \in [Threads -> {"RW", "NONE"}] /\ dead \in BOOLEAN
Alive == ~dead
=============================================================================
