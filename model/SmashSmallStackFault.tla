------------------------- MODULE SmashSmallStackFault -------------------------
(*
 * Where the frame of smash's fault handler lands (src/vm/fault_handler.h
 * altStackWanted / installThreadAltStack; the sigaction calls that add
 * SA_ONSTACK; SmashHeap::threadInit).
 *
 * A thread that touches a compressed page takes SIGSEGV/SIGBUS. The kernel
 * pushes the signal frame, and smash's handler then runs, on the thread's
 * registered alternate stack iff the handler was installed SA_ONSTACK and
 * the thread has one; otherwise on the stack the thread is running on. A
 * thread's own stack has room and a guard page. A coroutine, fiber or
 * goroutine stack is small and has none: a frame there overwrites the memory
 * below it (go-ycsb, SMASH_TRACK_EXTERNAL=0: Go heap corruption in 9 of 10
 * runs).
 *
 * smash decides once (altStackWanted) whether to install SA_ONSTACK and
 * whether threadInit gives each thread a 64 KiB alternate stack (only if the
 * thread has none). The app may register its own alternate stack at any
 * time (the sigaltstack interposers keep it) and, with AppMayDisable, may
 * disable it (SS_DISABLE). Threads switch between their own stack and a
 * small one (swapcontext) and fault at any time.
 *
 * Mode:
 *   "master"  altStackWanted on master 8b7c7371: SMASH_ALTSTACK=0/1 decides;
 *             unset: on Linux iff SMASH_TRACK_EXTERNAL != 0, on macOS iff
 *             SMASH_TRACK_EXTERNAL = 1;
 *   "fixed"   on unless SMASH_ALTSTACK=0.
 * The environment (platform, SMASH_TRACK_EXTERNAL, SMASH_ALTSTACK) is
 * chosen in Init from the constant sets, so one cfg covers every
 * combination in them.
 *
 * TLC:
 *   _master_te0_linux_buggy        -> NoFrameOnSmallStack violated
 *   _master_macos_buggy            -> NoFrameOnSmallStack violated
 *   _nofix_buggy (SMASH_ALTSTACK=0) -> NoFrameOnSmallStack violated
 *   _appdisable_residual_buggy     -> NoFrameOnSmallStack violated (app
 *                                     disables every alternate stack)
 *   _fixed                         -> No error
 *)
EXTENDS Naturals

CONSTANTS Mode, Threads, Platforms, TEValues, AltValues, AppMayDisable

VARIABLES plat, te, ae, started, alt, sp, frame

vars == <<plat, te, ae, started, alt, sp, frame>>

\* altStackWanted(): decided once, from the environment.
Wanted ==
  IF Mode = "master"
  THEN IF ae # "unset" THEN ae = "1"
       ELSE IF plat = "linux" THEN te # "0" ELSE te = "1"
  ELSE ae # "0"

\* The handler is installed SA_ONSTACK iff Wanted (sa_flags at install).
OnStack == Wanted

TypeOK ==
  /\ plat \in Platforms /\ te \in TEValues /\ ae \in AltValues
  /\ started \in [Threads -> BOOLEAN]
  /\ alt \in [Threads -> {"none", "smash", "app"}]
  /\ sp \in [Threads -> {"own", "small"}]
  /\ frame \in [Threads -> {"-", "alt", "own", "small"}]

Init ==
  /\ plat \in Platforms /\ te \in TEValues /\ ae \in AltValues
  /\ started = [t \in Threads |-> FALSE]
  /\ alt = [t \in Threads |-> "none"]
  /\ sp = [t \in Threads |-> "own"]
  /\ frame = [t \in Threads |-> "-"]

\* threadInit -> installThreadAltStack, before the thread runs app code.
ThreadInit(t) ==
  /\ ~started[t]
  /\ started' = [started EXCEPT ![t] = TRUE]
  /\ alt' = IF Wanted /\ alt[t] = "none"
            THEN [alt EXCEPT ![t] = "smash"] ELSE alt
  /\ UNCHANGED <<plat, te, ae, sp, frame>>

\* The app registers its own alternate stack (kept by the interposers).
AppAltStack(t) ==
  /\ started[t]
  /\ alt' = [alt EXCEPT ![t] = "app"]
  /\ UNCHANGED <<plat, te, ae, started, sp, frame>>

\* The app disables the alternate stack (sigaltstack SS_DISABLE).
AppDisable(t) ==
  /\ AppMayDisable /\ started[t]
  /\ alt' = [alt EXCEPT ![t] = "none"]
  /\ UNCHANGED <<plat, te, ae, started, sp, frame>>

\* swapcontext onto / off a small stack.
Switch(t) ==
  /\ started[t]
  /\ sp' = [sp EXCEPT ![t] = IF @ = "own" THEN "small" ELSE "own"]
  /\ UNCHANGED <<plat, te, ae, started, alt, frame>>

\* A touch of a compressed page: the kernel pushes the frame, smash's
\* handler runs on top of it.
Fault(t) ==
  /\ started[t]
  /\ frame' = [frame EXCEPT ![t] =
                 IF OnStack /\ alt[t] # "none" THEN "alt" ELSE sp[t]]
  /\ UNCHANGED <<plat, te, ae, started, alt, sp>>

Next == \E t \in Threads :
          ThreadInit(t) \/ AppAltStack(t) \/ AppDisable(t) \/ Switch(t) \/ Fault(t)

Spec == Init /\ [][Next]_vars

\* No handler frame ever lands on a small stack (the memory below it intact).
NoFrameOnSmallStack == \A t \in Threads : frame[t] # "small"

\* Fixed mode (SMASH_ALTSTACK not 0, the app never disables): every running
\* thread has an alternate stack and the handler is SA_ONSTACK.
RunningHasAltStack == \A t \in Threads : started[t] => (OnStack /\ alt[t] # "none")
=============================================================================
