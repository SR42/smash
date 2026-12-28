-------------------------- MODULE SmashForkForeign --------------------------
(***************************************************************************)
(* fork() with libsmash loaded behind another malloc (jemalloc):           *)
(* src/linux_foreign_malloc.cpp.                                           *)
(*                                                                         *)
(* Locks: A (the allocator's), M (smash's: the VmRegion tracking lock).    *)
(*  - an application thread allocates: takes A, calls mmap, whose wrapper  *)
(*    takes M, then releases both;                                         *)
(*  - the compressor's tick may allocate (it creates helper threads, and   *)
(*    pthread_create callocs): takes A inside the tick. No tick starts     *)
(*    once paused is set;                                                  *)
(*  - the forking thread runs the prepare handlers in the order Order,     *)
(*    then the parent handlers release everything.                         *)
(* Handlers:                                                               *)
(*   "F"  the allocator's prepare: takes A                                 *)
(*   "S"  smash's prepare: sets paused, waits for the tick, takes M        *)
(*   "Q"  the wait-only handler: sets paused, waits for the tick           *)
(* Old order <<S, F>> deadlocks (A held by a thread waiting for M).        *)
(* Smash last, <<F, S>>, alone still deadlocks (the tick waits for A).     *)
(* <<Q, F, S>> does not.                                                   *)
(***************************************************************************)
EXTENDS Naturals, Sequences

CONSTANTS Threads, Order, Forks

OrderOld == <<"S", "F">>
OrderSmashLast == <<"F", "S">>
OrderFixed == <<"Q", "F", "S">>

VARIABLES A, M, app, tick, paused, pc, waiting, forks
vars == <<A, M, app, tick, paused, pc, waiting, forks>>

Free == "free"

Init ==
    /\ A = Free /\ M = Free
    /\ app = [t \in Threads |-> "out"]
    /\ tick = "idle" /\ paused = FALSE
    /\ pc = 0            \* 0: not forking; k: handler Order[k] is next
    /\ waiting = FALSE   \* handler pc has set paused and waits for the tick
    /\ forks = 0

AppLockA(t) == /\ app[t] = "out" /\ A = Free
               /\ A' = t /\ app' = [app EXCEPT ![t] = "hasA"]
               /\ UNCHANGED <<M, tick, paused, pc, waiting, forks>>
AppLockM(t) == /\ app[t] = "hasA" /\ M = Free
               /\ M' = t /\ app' = [app EXCEPT ![t] = "hasAM"]
               /\ UNCHANGED <<A, tick, paused, pc, waiting, forks>>
AppRelease(t) == /\ app[t] = "hasAM"
                 /\ A' = Free /\ M' = Free /\ app' = [app EXCEPT ![t] = "out"]
                 /\ UNCHANGED <<tick, paused, pc, waiting, forks>>

TickStart == /\ tick = "idle" /\ ~paused /\ tick' = "in"
             /\ UNCHANGED <<A, M, app, paused, pc, waiting, forks>>
TickLockA == /\ tick = "in" /\ A = Free /\ A' = "tick" /\ tick' = "hasA"
             /\ UNCHANGED <<M, app, paused, pc, waiting, forks>>
TickEnd == /\ tick = "hasA" /\ A' = Free /\ tick' = "idle"
           /\ UNCHANGED <<M, app, paused, pc, waiting, forks>>

ForkStart == /\ pc = 0 /\ forks < Forks /\ pc' = 1 /\ forks' = forks + 1
             /\ UNCHANGED <<A, M, app, tick, paused, waiting>>
Pause == /\ pc \in 1..Len(Order) /\ Order[pc] \in {"S", "Q"} /\ ~waiting
         /\ paused' = TRUE /\ waiting' = TRUE
         /\ UNCHANGED <<A, M, app, tick, pc, forks>>
QDone == /\ pc \in 1..Len(Order) /\ Order[pc] = "Q" /\ waiting /\ tick = "idle"
         /\ pc' = pc + 1 /\ waiting' = FALSE
         /\ UNCHANGED <<A, M, app, tick, paused, forks>>
SDone == /\ pc \in 1..Len(Order) /\ Order[pc] = "S" /\ waiting /\ tick = "idle" /\ M = Free
         /\ M' = "fork" /\ pc' = pc + 1 /\ waiting' = FALSE
         /\ UNCHANGED <<A, app, tick, paused, forks>>
FDone == /\ pc \in 1..Len(Order) /\ Order[pc] = "F" /\ A = Free
         /\ A' = "fork" /\ pc' = pc + 1
         /\ UNCHANGED <<M, app, tick, paused, waiting, forks>>
ForkEnd == /\ pc = Len(Order) + 1
           /\ A' = Free /\ M' = Free /\ paused' = FALSE /\ pc' = 0
           /\ UNCHANGED <<app, tick, waiting, forks>>

ForkNext == ForkStart \/ Pause \/ QDone \/ SDone \/ FDone \/ ForkEnd
AppNext(t) == AppLockA(t) \/ AppLockM(t) \/ AppRelease(t)
TickNext == TickStart \/ TickLockA \/ TickEnd
Next == ForkNext \/ TickNext \/ \E t \in Threads : AppNext(t)

Spec == Init /\ [][Next]_vars /\ WF_vars(Pause \/ QDone \/ ForkEnd)
             /\ SF_vars(SDone) /\ SF_vars(FDone)
             /\ SF_vars(TickLockA) /\ WF_vars(TickEnd)
             /\ \A t \in Threads : SF_vars(AppLockM(t)) /\ WF_vars(AppRelease(t))

\* The fork snapshot is taken with both locks held by the forking thread and
\* no tick running.
Snapshot == pc = Len(Order) + 1 => A = "fork" /\ M = "fork" /\ tick = "idle"
\* Every fork that starts finishes.
ForkCompletes == (pc # 0) ~> (pc = 0)
=============================================================================
