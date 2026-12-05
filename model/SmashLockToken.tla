--------------------------- MODULE SmashLockToken ---------------------------
(*
 * SmashLockToken -- per-page lock owner tokens across fork() (PR #153).
 *
 * PR #153 makes each page lock ONE 32-bit word: 0 = free, else the holder's
 * pageLockToken() (src/vm/page_state.h). heldByThisThread(p) is
 * `word == pageLockToken()`; the fault handler uses it to bail out instead
 * of self-deadlocking. Tokens:
 *   Linux: an initial-exec TLS counter, assigned on first use; it survives
 *          fork() in the forking thread, and every later thread gets a value
 *          above all earlier ones.
 *   macOS: the thread's Mach port name (pthread_mach_thread_np). libpthread
 *          gives the child's thread a NEW port name, which may equal the
 *          token of any parent thread (measured by the PR #153 audit:
 *          6915 -> 515, 259 -> 515).
 * In the child, releaseForeignForFork clears locks held at fork by threads
 * that do not exist in the child (a fault handler mid-restore, ...).
 *
 * Variant:
 *   "macos_current" -- PR #153 @779e4e7: keep a word iff it equals the
 *                      child's CURRENT token, clear the rest. BUGGY on macOS.
 *   "record_forker" -- PR #153 @6bab4d0: noteForkPrepare records the forking
 *                      thread's parent token; the child re-owns words equal to
 *                      it under its current token and clears every other word.
 *   "release_all"   -- alternative: clear every word (valid only if the
 *                      forking thread holds no page lock across fork(); the
 *                      cfg sets ForkerMayHold = FALSE to state that premise).
 *   "linux"         -- @779e4e7 code with Linux tokens (child token = the
 *                      forker's parent token).
 *
 * Invariants (child, after the reconcile; trivially true in the parent):
 *   NoFalseHeld  -- heldByThisThread(p) only for a lock the child thread
 *                   really holds (else: handler bails -> chained SIGSEGV).
 *   NoStaleOwner -- every nonzero word is a lock the child thread really
 *                   holds (else lock() / tryLock on it never succeed: hang).
 *   ForkerKeeps  -- a lock the forking thread held at fork is still its own.
 *)
EXTENDS Integers, FiniteSets, TLC

CONSTANTS Variant, Threads, Forker, Pages, Tokens, ForkerMayHold

VARIABLES tok,      \* parent tokens (injective)
          owner,    \* lock word per page: 0 or a token
          phase,    \* "parent" | "forked" | "child"
          ctok,     \* the child thread's token
          fheld     \* pages the forker held at fork (ghost)

vars == <<tok, owner, phase, ctok, fheld>>

Init == /\ tok \in {f \in [Threads -> Tokens] :
                      \A a, b \in Threads : a /= b => f[a] /= f[b]}
        /\ owner = [p \in Pages |-> 0]
        /\ phase = "parent" /\ ctok = 0 /\ fheld = {}

Acquire(t, p) == /\ phase = "parent" /\ owner[p] = 0
                 /\ (t = Forker => ForkerMayHold)
                 /\ owner' = [owner EXCEPT ![p] = tok[t]]
                 /\ UNCHANGED <<tok, phase, ctok, fheld>>
Release(t, p) == /\ phase = "parent" /\ owner[p] = tok[t]
                 /\ owner' = [owner EXCEPT ![p] = 0]
                 /\ UNCHANGED <<tok, phase, ctok, fheld>>

\* fork(): only Forker survives; its child token is assigned.
Fork == /\ phase = "parent"
        /\ fheld' = {p \in Pages : owner[p] = tok[Forker]}
        /\ phase' = "forked"
        /\ \E c \in Tokens :
             /\ ctok' = c
             /\ Variant = "linux" => c = tok[Forker]
        /\ UNCHANGED <<tok, owner>>

\* releaseForeignForFork in the child (atomic: the child is single-threaded).
Reconcile ==
    /\ phase = "forked"
    /\ owner' = [p \in Pages |->
         CASE owner[p] = 0 -> 0
           [] Variant \in {"macos_current", "linux"} ->
                IF owner[p] = ctok THEN ctok ELSE 0
           [] Variant = "record_forker" ->
                IF owner[p] = tok[Forker] THEN ctok ELSE 0
           [] Variant = "release_all" -> 0]
    /\ phase' = "child"
    /\ UNCHANGED <<tok, ctok, fheld>>

Next == \/ \E t \in Threads, p \in Pages : Acquire(t, p) \/ Release(t, p)
        \/ Fork \/ Reconcile
Spec == Init /\ [][Next]_vars

InChild == phase = "child"
NoFalseHeld  == InChild => \A p \in Pages : owner[p] = ctok => p \in fheld
NoStaleOwner == InChild => \A p \in Pages : owner[p] /= 0 => (p \in fheld /\ owner[p] = ctok)
ForkerKeeps  == InChild => \A p \in fheld : owner[p] = ctok
=============================================================================
