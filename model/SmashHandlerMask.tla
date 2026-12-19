--------------------------- MODULE SmashHandlerMask ---------------------------
(*
 * SmashHandlerMask -- the mask a signal handler runs with vs. faults on
 * compressed pages. Companion: SmashHandlerMask.lean.
 *
 * A synchronous fault on a thread that has SIGSEGV/SIGBUS blocked cannot be
 * handled: the kernel forces SIG_DFL and the process dies. The kernel adds a
 * handler's sa_mask (and the signal itself, unless SA_NODEFER) to the thread
 * mask while the handler runs. Found with go-ycsb (Go + SQLite through cgo):
 * Go installs every handler with a full sa_mask (_cgo_sigaction ->
 * sigaction), and its SIGURG preemption handler reads the M struct in the
 * (externally tracked) Go heap.
 *   - uffd: SIGBUS with the signal blocked, exit 135.
 *   - classic: SIGURG ran nested inside smash's own SIGSEGV handler (empty
 *     sa_mask, SA_NODEFER; core: restorePageContents -> Spinlock::lockSlow)
 *     and Go's handler touched a PROT_NONE page: killed.
 *
 * One application thread (signal masks are per thread; other threads only
 * delay a lock and are abstracted away), pages Pages, the compressor as an
 * environment that reclaims any page whose lock is free. SIGSEGV and SIGBUS
 * are one signal "SEGV"; every asynchronous signal is "URG".
 *
 * stack: the handler frames above the application code (Top = innermost):
 *   [k |-> "urg"]                the app's asynchronous (SIGURG) handler
 *   [k |-> "smash", pc, pg]      smash's fault handler for page pg;
 *                                pc "lock" (taking the page lock) or
 *                                "restore" (lock held, page still PROT_NONE:
 *                                the restore gap the test hook widens)
 *   [k |-> "chain"]              smash declined a foreign fault and chains
 *   [k |-> "segvh"]              the app's own SIGSEGV handler, chained
 * Every frame records saved, the mask to restore on return (uc_sigmask).
 *
 * Fix flags (the code: all TRUE):
 *   SigactionFix  the sigaction wrapper strips SEGV from an app's sa_mask
 *   FaultMaskFix  smash's handler runs with every asynchronous signal blocked
 *                 (handlerMask); FALSE = the old empty sa_mask
 *   ChainMask     before chaining, the mask is the kernel's (saved | the app
 *                 handler's sa_mask) minus SEGV (enterChainedMask)
 * App: AppSaMask = the async handler's sa_mask as requested (Go: {SEGV,URG}),
 * AppNodefer = SA_NODEFER on it, AppSegvMask = the app SIGSEGV handler's.
 * The existing sigprocmask wrapper is modeled: the app's sigprocmask can
 * block URG but never SEGV.
 *
 * Invariants:
 *   Alive                no fault is taken with SEGV blocked
 *   NoSelfDeadlock       smash never waits for a page lock its own thread
 *                        holds (nested restore of a half-restored page)
 *   NoAsyncInsideRestore no async handler runs above a smash frame that is
 *                        taking or holding a page lock (what the test checks)
 *   ChainedAsKernel      a chained app SIGSEGV handler runs with the mask the
 *                        kernel would have given it, minus SEGV
 *)
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS Pages, SigactionFix, FaultMaskFix, ChainMask,
          AppSaMask, AppNodefer, AppSegvMask, MaxURG

Sigs == {"SEGV", "URG"}

VARIABLES prot,     \* [Pages -> {"RW", "NONE"}]
          lockHeld, \* [Pages -> BOOLEAN]  smash's per-page lock
          stack,    \* Seq of frames
          blocked,  \* SUBSET Sigs: the thread's signal mask
          pending,  \* a URG is pending
          sent,     \* URGs sent so far (bound)
          dead,     \* killed: fault with SEGV blocked
          hung      \* smash spins on a lock its own thread holds

vars == << prot, lockHeld, stack, blocked, pending, sent, dead, hung >>

Installed == IF SigactionFix THEN AppSaMask \ {"SEGV"} ELSE AppSaMask
SmashMask == IF FaultMaskFix THEN Sigs \ {"SEGV"} ELSE {}   \* SA_NODEFER: SEGV never added
Top == stack[Len(stack)]
Push(f) == stack' = Append(stack, f)
Pop(n) == SubSeq(stack, 1, Len(stack) - n)
Running == ~dead /\ ~hung
\* Application code runs: the base frame, an async handler, a chained SIGSEGV handler.
AppCode == IF Len(stack) = 0 THEN TRUE ELSE Top.k \in {"urg", "segvh"}

Init == /\ prot = [p \in Pages |-> "RW"] /\ lockHeld = [p \in Pages |-> FALSE]
        /\ stack = << >> /\ blocked = {} /\ pending = FALSE /\ sent = 0
        /\ dead = FALSE /\ hung = FALSE

\* The compressor reclaims a page whose lock is free.
Compress(p) == /\ prot[p] = "RW" /\ ~lockHeld[p]
               /\ prot' = [prot EXCEPT ![p] = "NONE"]
               /\ UNCHANGED << lockHeld, stack, blocked, pending, sent, dead, hung >>

\* Another thread (Go's sysmon) sends SIGURG.
Send == /\ sent < MaxURG /\ ~pending /\ pending' = TRUE /\ sent' = sent + 1
        /\ UNCHANGED << prot, lockHeld, stack, blocked, dead, hung >>

\* The app's sigprocmask (base frame only); the wrapper strips SEGV.
SigBlock == Running /\ Len(stack) = 0 /\ blocked' = blocked \cup {"URG"}
            /\ UNCHANGED << prot, lockHeld, stack, pending, sent, dead, hung >>
SigUnblock == Running /\ Len(stack) = 0 /\ blocked' = blocked \ {"URG"}
              /\ UNCHANGED << prot, lockHeld, stack, pending, sent, dead, hung >>

\* Kernel delivers the pending URG to the app's handler, whatever runs now.
Deliver == /\ Running /\ pending /\ "URG" \notin blocked
           /\ pending' = FALSE
           /\ Push([k |-> "urg", saved |-> blocked, pc |-> "body", pg |-> "none"])
           /\ blocked' = blocked \cup Installed \cup (IF AppNodefer THEN {} ELSE {"URG"})
           /\ UNCHANGED << prot, lockHeld, sent, dead, hung >>

\* App code touches a compressed (or half-restored: PROT_NONE, lock held) page.
Fault(p) == /\ Running /\ AppCode /\ prot[p] = "NONE"
            /\ IF "SEGV" \in blocked
               THEN /\ dead' = TRUE /\ UNCHANGED << stack, blocked >>
               ELSE /\ Push([k |-> "smash", saved |-> blocked, pc |-> "lock", pg |-> p])
                    /\ blocked' = blocked \cup SmashMask /\ UNCHANGED dead
            /\ UNCHANGED << prot, lockHeld, pending, sent, hung >>

\* App code faults on an address smash does not own: smash chains.
\* (One at a time: a foreign fault inside a chained handler adds nothing.)
Foreign == /\ Running /\ AppCode /\ \A i \in 1..Len(stack) : stack[i].k # "chain"
           /\ IF "SEGV" \in blocked
              THEN /\ dead' = TRUE /\ UNCHANGED << stack, blocked >>
              ELSE /\ Push([k |-> "chain", saved |-> blocked, pc |-> "chain", pg |-> "none"])
                   /\ blocked' = blocked \cup SmashMask /\ UNCHANGED dead
           /\ UNCHANGED << prot, lockHeld, pending, sent, hung >>

\* smash takes the page lock; one held by this thread (an outer frame) never frees.
Lock == /\ Running /\ Len(stack) > 0 /\ Top.k = "smash" /\ Top.pc = "lock"
        /\ IF lockHeld[Top.pg]
           THEN /\ hung' = TRUE /\ UNCHANGED << lockHeld, stack >>
           ELSE /\ lockHeld' = [lockHeld EXCEPT ![Top.pg] = TRUE]
                /\ stack' = [stack EXCEPT ![Len(stack)].pc = "restore"]
                /\ UNCHANGED hung
        /\ UNCHANGED << prot, blocked, pending, sent, dead >>

\* Restore done: page RW, unlock, sigreturn.
Finish == /\ Running /\ Len(stack) > 0 /\ Top.k = "smash" /\ Top.pc = "restore"
          /\ prot' = [prot EXCEPT ![Top.pg] = "RW"]
          /\ lockHeld' = [lockHeld EXCEPT ![Top.pg] = FALSE]
          /\ blocked' = Top.saved /\ stack' = Pop(1)
          /\ UNCHANGED << pending, sent, dead, hung >>

\* smash calls the app's SIGSEGV handler.
Chain == /\ Running /\ Len(stack) > 0 /\ Top.k = "chain"
         /\ Push([k |-> "segvh", saved |-> blocked, pc |-> "body", pg |-> "none"])
         /\ blocked' = IF ChainMask /\ FaultMaskFix
                       THEN (Top.saved \cup AppSegvMask) \ {"SEGV"} ELSE blocked
         /\ UNCHANGED << prot, lockHeld, pending, sent, dead, hung >>

\* The app's SIGSEGV handler returns (both sigreturns) or longjmps out
\* (mask left as it is).
SegvReturn == /\ Running /\ Len(stack) > 0 /\ Top.k = "segvh"
              /\ blocked' = stack[Len(stack) - 1].saved /\ stack' = Pop(2)
              /\ UNCHANGED << prot, lockHeld, pending, sent, dead, hung >>
SegvLongjmp == /\ Running /\ Len(stack) > 0 /\ Top.k = "segvh"
               /\ stack' = Pop(2)
               /\ UNCHANGED << prot, lockHeld, blocked, pending, sent, dead, hung >>

\* The async handler returns.
UrgReturn == /\ Running /\ Len(stack) > 0 /\ Top.k = "urg"
             /\ blocked' = Top.saved /\ stack' = Pop(1)
             /\ UNCHANGED << prot, lockHeld, pending, sent, dead, hung >>

Next == \/ Send \/ SigBlock \/ SigUnblock \/ Deliver \/ Foreign \/ Lock \/ Finish
        \/ Chain \/ SegvReturn \/ SegvLongjmp \/ UrgReturn
        \/ \E p \in Pages : Compress(p) \/ Fault(p)
Spec == Init /\ [][Next]_vars

TypeOK == /\ prot \in [Pages -> {"RW", "NONE"}] /\ lockHeld \in [Pages -> BOOLEAN]
          /\ blocked \subseteq Sigs /\ pending \in BOOLEAN /\ sent \in 0..MaxURG
          /\ dead \in BOOLEAN /\ hung \in BOOLEAN

Alive == ~dead
NoSelfDeadlock == ~hung
NoAsyncInsideRestore ==
    \A i \in 1..Len(stack) : stack[i].k = "urg" =>
        \A j \in 1..(i - 1) : ~(stack[j].k = "smash" /\ stack[j].pc \in {"lock", "restore"})
ChainedAsKernel ==
    (Len(stack) > 0 /\ Top.k = "segvh") =>
        blocked = (stack[Len(stack) - 1].saved \cup AppSegvMask) \ {"SEGV"}
=============================================================================
