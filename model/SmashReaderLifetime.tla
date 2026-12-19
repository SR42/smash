------------------------- MODULE SmashReaderLifetime -------------------------
(*
 * Lifetime of the uffd REMOVE-event reader (compressor_thread.h:
 * removeReaderLoop, stopRemoveReader, ~CompressorThread, resetForFork).
 *
 * The reader is a thread that loops: build the pollfd from the object's
 * fields (ext_uffd_, rm_wake_fd_), ppoll, check rm_stop_, read the event (this
 * releases the madvise that queued it), handle it. Every step reads the
 * CompressorThread object. A discard madvise of a registered range blocks in
 * the kernel until the reader reads its event.
 *
 * Actors:
 *   App        while the heap lives: issues up to MaxD discard madvises,
 *              each waiting for the reader; may call stop() (the exit path)
 *              at any point; then finishes.
 *   Destroyer  after the app finished: ~CompressorThread. With Join: set
 *              rm_stop_, write the eventfd, join the reader (only if
 *              joinable), then free the object.
 *   Reader     the loop above. ppoll returns when an event is queued, the
 *              eventfd is written, or spuriously (EINTR).
 *
 * Child: the process is a fork child. It has no reader (Linux fork copies
 * only the calling thread) and no registration (no EVENT_FORK), so its
 * discards do not wait. resetForFork clears joinable iff ForkReset.
 *
 * Constants:
 *   Join       the fix: eventfd wake + join in the destructor. FALSE = master
 *              (detached reader, nothing stops it).
 *   StopKills  a wrong fix: stop() (not the destructor) stops the reader.
 *   ForkReset  resetForFork clears joinable.
 *   Children   the set of Child values to check ({FALSE}, {TRUE} or both).
 *   MaxD       discards the app issues.
 *
 * Invariants: NoUseAfterFree (the reader never reads the freed object).
 * Deadlock checking on (the only stuttering state is the end): a join that
 * never returns, or a discard never answered, is a deadlock.
 * Property: Terminates (with weak fairness on every step but the spurious
 * ppoll return, the destructor completes).
 *
 *   SmashReaderLifetime_fixed.cfg           -> No error
 *   SmashReaderLifetime_detached_buggy.cfg  -> NoUseAfterFree violated (master)
 *   SmashReaderLifetime_stopkills_buggy.cfg -> Deadlock (a discard after stop())
 *   SmashReaderLifetime_noforkreset_buggy.cfg -> Deadlock (the child joins a
 *                                               thread it does not have)
 *)
EXTENDS Naturals

CONSTANTS Join, StopKills, ForkReset, Children, MaxD

VARIABLES child, obj, rpc, stopf, wake, pending, apc, nd, stopped, dpc, joinable, uaf

vars == <<child, obj, rpc, stopf, wake, pending, apc, nd, stopped, dpc, joinable, uaf>>

\* rpc: "none" (no reader thread), "top" (about to build the pollfd), "poll",
\*      "check" (ppoll returned; reads rm_stop_), "read", "handle", "exit".
Init == /\ child \in Children
        /\ obj = "live"
        /\ rpc = IF child THEN "none" ELSE "top"
        /\ stopf = FALSE
        /\ wake = FALSE
        /\ pending = FALSE
        /\ apc = "idle"
        /\ nd = 0
        /\ stopped = FALSE
        /\ dpc = "idle"
        \* The parent's reader was joinable (fix) or detached (master). A child
        \* inherits the flag; resetForFork clears it.
        /\ joinable = IF child THEN (Join /\ ~ForkReset) ELSE Join
        /\ uaf = FALSE

Touch == uaf' = (uaf \/ obj = "freed")

\* ---- App (the heap is live) ----
Issue == /\ apc = "idle" /\ nd < MaxD /\ obj = "live"
         /\ nd' = nd + 1
         /\ IF child
              THEN UNCHANGED <<pending, apc>>   \* not registered: returns at once
              ELSE /\ pending' = TRUE /\ apc' = "wait"
         /\ UNCHANGED <<child, obj, rpc, stopf, wake, stopped, dpc, joinable, uaf>>
Answered == /\ apc = "wait" /\ ~pending
            /\ apc' = "idle"
            /\ UNCHANGED <<child, obj, rpc, stopf, wake, pending, nd, stopped, dpc, joinable, uaf>>
Stop == /\ apc = "idle" /\ ~stopped
        /\ stopped' = TRUE
        \* StopKills: stop() wakes the reader to exit (and joins it).
        /\ IF StopKills /\ Join /\ ~child
             THEN /\ stopf' = TRUE /\ wake' = TRUE
             ELSE UNCHANGED <<stopf, wake>>
        /\ UNCHANGED <<child, obj, rpc, pending, apc, nd, dpc, joinable, uaf>>
Finish == /\ apc = "idle"
          /\ apc' = "done"
          /\ UNCHANGED <<child, obj, rpc, stopf, wake, pending, nd, stopped, dpc, joinable, uaf>>

\* ---- Destroyer (~CompressorThread, after the app finished) ----
DStart == /\ dpc = "idle" /\ apc = "done"
          /\ IF joinable
               THEN /\ stopf' = TRUE /\ wake' = TRUE /\ dpc' = "join"
               ELSE /\ dpc' = "free" /\ UNCHANGED <<stopf, wake>>
          /\ UNCHANGED <<child, obj, rpc, pending, apc, nd, stopped, joinable, uaf>>
DJoin == /\ dpc = "join" /\ rpc = "exit"     \* pthread_join returns
         /\ dpc' = "free" /\ joinable' = FALSE
         /\ UNCHANGED <<child, obj, rpc, stopf, wake, pending, apc, nd, stopped, uaf>>
DFree == /\ dpc = "free"
         /\ obj' = "freed" /\ dpc' = "done"
         /\ UNCHANGED <<child, rpc, stopf, wake, pending, apc, nd, stopped, joinable, uaf>>

\* ---- Reader ----
RTop == /\ rpc = "top"
        /\ rpc' = "poll" /\ Touch    \* pollfd from ext_uffd_, rm_wake_fd_
        /\ UNCHANGED <<child, obj, stopf, wake, pending, apc, nd, stopped, dpc, joinable>>
RPollReturn == /\ rpc = "poll" /\ (pending \/ wake)
               /\ rpc' = "check"
               /\ UNCHANGED <<child, obj, stopf, wake, pending, apc, nd, stopped, dpc, joinable, uaf>>
RSpurious == /\ rpc = "poll" /\ ~pending /\ ~wake   \* EINTR
             /\ rpc' = "check"
             /\ UNCHANGED <<child, obj, stopf, wake, pending, apc, nd, stopped, dpc, joinable, uaf>>
\* After ppoll: the fix reads rm_stop_ (and returns); master has no stop.
RCheck == /\ rpc = "check"
          /\ Touch
          /\ rpc' = IF Join /\ stopf THEN "exit"
                    ELSE IF pending THEN "read" ELSE "top"
          /\ UNCHANGED <<child, obj, stopf, wake, pending, apc, nd, stopped, dpc, joinable>>
RRead == /\ rpc = "read"
         /\ Touch
         /\ pending' = FALSE              \* the read releases the madvise
         /\ rpc' = "handle"
         /\ UNCHANGED <<child, obj, stopf, wake, apc, nd, stopped, dpc, joinable>>
RHandle == /\ rpc = "handle"
           /\ Touch
           /\ rpc' = "top"
           /\ UNCHANGED <<child, obj, stopf, wake, pending, apc, nd, stopped, dpc, joinable>>

Done == /\ dpc = "done"
        /\ UNCHANGED vars

Next == Issue \/ Answered \/ Stop \/ Finish \/ DStart \/ DJoin \/ DFree
        \/ RTop \/ RPollReturn \/ RSpurious \/ RCheck \/ RRead \/ RHandle \/ Done

Fair == /\ WF_vars(Issue) /\ WF_vars(Answered) /\ WF_vars(Finish)
        /\ WF_vars(DStart) /\ WF_vars(DJoin) /\ WF_vars(DFree)
        /\ WF_vars(RTop) /\ WF_vars(RPollReturn) /\ WF_vars(RCheck)
        /\ WF_vars(RRead) /\ WF_vars(RHandle)

Spec == Init /\ [][Next]_vars /\ Fair

TypeOK == /\ child \in BOOLEAN /\ obj \in {"live", "freed"}
          /\ rpc \in {"none", "top", "poll", "check", "read", "handle", "exit"}
          /\ stopf \in BOOLEAN /\ wake \in BOOLEAN /\ pending \in BOOLEAN
          /\ apc \in {"idle", "wait", "done"} /\ nd \in 0..MaxD
          /\ stopped \in BOOLEAN /\ dpc \in {"idle", "join", "free", "done"}
          /\ joinable \in BOOLEAN /\ uaf \in BOOLEAN

NoUseAfterFree == ~uaf

Terminates == <>(dpc = "done")
=============================================================================
