------------------------------ MODULE SmashSigChain ------------------------------
(*
 * Chaining between smash's SIGSEGV/SIGBUS handler and an application handler
 * that chains to "the old handler" the way HotSpot does (signals_posix.cpp:
 * the old handler sigaction reported is saved; for a fault the VM does not
 * recognize it is called, SIG_DFL meaning "unexpected": the VM's crash
 * reporter runs; a return from the chained call means "handled").
 * src/vm/fault_handler.h, src/linux_syscall_wrappers.cpp, src/smash_heap.cpp.
 *
 * Actors: the application installs its handler once (Install), smash's
 * compressor tick takes the signal back when the kernel runs a foreign
 * handler first (TakeBack: ensureInstalled), and one fault is delivered:
 * a smash fault (a compressed page), a fault the application owns, or a
 * fault neither owns (a genuine crash). The fault is handled as a stack of
 * handler activations on the faulting thread (one frame per handler call,
 * same siginfo). A handler that returns to the faulting instruction makes it
 * re-execute (refault).
 *
 * smash's default action (dieOfFault): Linux returns with the signal blocked
 * in the interrupted context, so the process dies at the re-executed
 * instruction unless an application frame below leaves first (`doomed`);
 * macOS terminates at once.
 *
 * Constants:
 *   Virtual     the sigaction interposer records the app's handler as the one
 *               smash chains to and reports the pre-smash disposition (SIG_DFL)
 *               as the old one; the kernel keeps running smash first (the fix).
 *               FALSE: the app's handler is installed, it is told smash's
 *               handler is the old one (master).
 *   CycleBreak  smash re-entered from inside its own chained call for the same
 *               fault takes the default action instead of chaining (the fix).
 *   Bypass      the app installs behind the interposer (raw rt_sigaction,
 *               signal()): the kernel runs it first and it saves smash's
 *               handler as its old one, even with Virtual.
 *   Linux       dieOfFault masks and returns (TRUE) or terminates (FALSE).
 *   Fallthrough the app goes to its fatal path after a chained call returns
 *               (FALSE: it returns, HotSpot).
 *
 * Invariants:
 *   Faithful  every fault ends as it would without smash: a smash fault is
 *             served, an app-owned fault is served, an unowned fault reaches
 *             the app's fatal path (crash report) if the app installed its
 *             handler, else the process dies of the signal.
 *   NoCycle   no fault handling exceeds MaxDepth nested handler calls or
 *             MaxRefault re-executions (the JVM's endless chain / spin).
 *
 * TLC (all with -deadlock: final states are terminal):
 *   _master_buggy            Faithful violated (unowned fault: smash -> app ...)
 *   _master_cycle_buggy      NoCycle violated
 *   _fixed, _macos_fixed, _fallthrough_fixed, _virtualonly_fixed  no error
 *   _breakonly_buggy         Faithful violated (dies, but no crash report)
 *   _breakonly_nocycle_fixed NoCycle holds without Virtual
 *   _bypass_nobreak_buggy    NoCycle violated (raw install, no breaker)
 *   _bypass_fixed            NoCycle holds (the breaker); Faithful cannot hold
 *                            for a HotSpot-like app that bypasses the interposer
 *)
EXTENDS Naturals, Sequences

CONSTANTS Virtual, CycleBreak, Bypass, Linux, Fallthrough, MaxDepth, MaxRefault

VARIABLES installed, kernel, smashOld, appOld, fault, stack, ret, doomed, refaults, outcome

vars == <<installed, kernel, smashOld, appOld, fault, stack, ret, doomed, refaults, outcome>>

Kinds == {"smash", "appown", "unowned"}

Init == /\ installed = FALSE
        /\ kernel = "smash"          \* smash installed at startup, pre-smash: SIG_DFL
        /\ smashOld = "dfl"
        /\ appOld = "dfl"
        /\ fault = "none"
        /\ stack = <<>>
        /\ ret = FALSE               \* the top frame resumes after its callee returned
        /\ doomed = FALSE
        /\ refaults = 0
        /\ outcome = "none"

Top == stack[Len(stack)]
Pop == SubSeq(stack, 1, Len(stack) - 1)

\* The app installs its handler (at startup, before the fault).
Install == /\ ~installed /\ fault = "none"
           /\ installed' = TRUE
           /\ IF Virtual /\ ~Bypass
                THEN /\ smashOld' = "app"   \* recorded, not installed
                     /\ appOld' = "dfl"     \* the disposition without smash
                     /\ UNCHANGED kernel
                ELSE /\ appOld' = kernel     \* = "smash": sigaction's old value
                     /\ kernel' = "app"
                     /\ UNCHANGED smashOld
           /\ UNCHANGED <<fault, stack, ret, doomed, refaults, outcome>>

\* ensureInstalled on a compressor tick (another thread, any time).
TakeBack == /\ kernel = "app" /\ outcome = "none"
            /\ kernel' = "smash"
            /\ smashOld' = "app"
            /\ UNCHANGED <<installed, appOld, fault, stack, ret, doomed, refaults, outcome>>

Deliver == /\ fault = "none"
           /\ \E k \in Kinds : /\ (k = "appown" => installed)
                               /\ fault' = k
           /\ stack' = <<kernel>>
           /\ UNCHANGED <<installed, kernel, smashOld, appOld, ret, doomed, refaults, outcome>>

Push(h) == IF Len(stack) >= MaxDepth
             THEN /\ outcome' = "cycle" /\ UNCHANGED <<stack, ret, doomed>>
             ELSE /\ stack' = Append(stack, h) /\ UNCHANGED <<ret, doomed, outcome>>

\* smash's default action for a fault it declines.
DieOfFault == IF Linux
                THEN /\ doomed' = TRUE /\ stack' = Pop /\ ret' = TRUE /\ UNCHANGED outcome
                ELSE /\ outcome' = "sigdie" /\ UNCHANGED <<stack, ret, doomed>>

SmashInside == \E i \in 1..(Len(stack) - 1) : stack[i] = "smash"

\* The top frame runs its handler.
Step == /\ outcome = "none" /\ fault /= "none" /\ stack /= <<>> /\ ~ret
        /\ IF Top = "smash"
             THEN IF fault = "smash" THEN /\ outcome' = "served" /\ UNCHANGED <<stack, ret, doomed>>
                  ELSE IF CycleBreak /\ SmashInside THEN DieOfFault
                  ELSE IF smashOld = "dfl" THEN DieOfFault
                  ELSE Push("app")
             ELSE IF fault = "appown" THEN /\ outcome' = "served" /\ UNCHANGED <<stack, ret, doomed>>
                  ELSE IF appOld = "dfl" THEN /\ outcome' = "report" /\ UNCHANGED <<stack, ret, doomed>>
                  ELSE Push("smash")
        /\ UNCHANGED <<installed, kernel, smashOld, appOld, fault, refaults>>

\* A chained call returned to the top frame.
Resume == /\ outcome = "none" /\ ret /\ stack /= <<>>
          /\ IF Top = "app" /\ Fallthrough
               THEN /\ outcome' = "report" /\ UNCHANGED <<stack, ret>>
               ELSE /\ stack' = Pop /\ UNCHANGED <<ret, outcome>>
          /\ UNCHANGED <<installed, kernel, smashOld, appOld, fault, doomed, refaults>>

\* Back at the faulting instruction: it re-executes.
Refault == /\ outcome = "none" /\ ret /\ stack = <<>>
           /\ IF doomed
                THEN /\ outcome' = "sigdie" /\ UNCHANGED <<stack, ret, refaults>>
                ELSE IF refaults >= MaxRefault
                       THEN /\ outcome' = "cycle" /\ UNCHANGED <<stack, ret, refaults>>
                       ELSE /\ refaults' = refaults + 1
                            /\ stack' = <<kernel>>
                            /\ ret' = FALSE
                            /\ UNCHANGED outcome
           /\ UNCHANGED <<installed, kernel, smashOld, appOld, fault, doomed>>

Next == Install \/ TakeBack \/ Deliver \/ Step \/ Resume \/ Refault

Spec == Init /\ [][Next]_vars

Expected == IF fault \in {"smash", "appown"} THEN "served"
            ELSE IF installed THEN "report" ELSE "sigdie"

Faithful == outcome /= "none" => outcome = Expected
NoCycle == outcome /= "cycle"

TypeOK == /\ kernel \in {"smash", "app"} /\ smashOld \in {"dfl", "app"}
          /\ appOld \in {"dfl", "smash"} /\ fault \in Kinds \cup {"none"}
          /\ outcome \in {"none", "served", "report", "sigdie", "cycle"}
          /\ Len(stack) <= MaxDepth
=============================================================================
