--------------------------- MODULE SmashKernelPin ---------------------------
(*
 * SmashKernelPin -- a page pin held across a syscall whose kernel side
 * consumes something and only then writes user memory (PR #175's
 * waitpin::KernelGuard around mach_msg / kevent / recvmsg / stream I/O),
 * racing every compressor path that makes a page inaccessible.
 * Companion: SmashKernelPin.lean (unbounded pages and threads).
 *
 * This models the PIN PROTOCOL (pin + settle, compressor transitions, the
 * page lock), not the per-syscall wrappers: who takes the pin is abstract
 * (a "kernel thread" with a guard over a set of pages), so the model applies
 * unchanged to any caller that pins the pages a syscall will write.
 *
 * Abstractions:
 * - A step holding a page lock is one atomic step (every locked section in
 *   these paths is short and touches one page); there is no lock variable.
 *   The windows where code drops the lock are explicit program counters.
 * - prot = "RW" means the kernel can write the page. "RO" = PROT_READ,
 *   "NONE" = PROT_NONE / decommitted / uffd-MISSING. uffd write-protect
 *   (wp_scan_) is WP_ASYNC: the kernel resolves it itself, so it counts as RW
 *   and is not modeled.
 * - A failed write is a lost message (MACH_RCV_INVALID_DATA destroys the
 *   message; kevent / recvmsg lose the consumed event / data / fds). A retry
 *   cannot bring it back, so "today's retry path" = no pin.
 *
 * Kernel thread t (guard over Order(t)); t1 pins {p1, p2}, t2 pins {p1}:
 *   pin each page   pinWaitIndex: atomic { pins++; settlePinnedLocked }
 *                   settle: COMPRESSED -> restore; SHADOW -> discard;
 *                   AM -> PROT_RW, ACTIVE; may FAIL (VMA cap) and leave the
 *                   page as it was (SettleFail).
 *   touch each      (Touch) a user-mode write of one byte: a protected page
 *                   faults into handleFault, which restores it.
 *   consume         the kernel dequeues / consumes (irreversible)
 *   write           the kernel writes every guarded page
 *   unpin each      lock-free decrement
 *
 * Compressor (actors Comps), on any page:
 *   P3Cas/P3Flush/P3Prot  Phase 3 PROT_READ arm (P3Locked: #175 order)
 *   ArmRC                 armReadCheck PROT_NONE arm (pin checked, locked)
 *   Esc                   escalateToDeepMonitoring (pin checked, locked)
 *   CompD                 compressPage, deferred reclaim (default): locked
 *                         throughout; -> COMPRESSED_SHADOW, page RW
 *   PhaseB                shadow reclaim: pinned -> discard; else PROT_NONE
 *   CompND1/2/3           compressPage, SMASH_DEFERRED_RECLAIM=0. Code before
 *                         this fix: lock, pin check, COMPRESSING, UNLOCK,
 *                         mprotect(PROT_READ), relock, state check (no pin
 *                         re-check), compress. SnapLocked: the mprotect and
 *                         the tail stay under the lock.
 *     tail, P2Chunk (default): COMPRESSED + pending (page still PROT_READ)
 *     tail, deferMadvise branch (P2Chunk = FALSE): COMPRESSED + pending,
 *       UNLOCK, if state = COMPRESSED then mprotect(PROT_NONE), then if
 *       pinned: lock, state # COMPRESSED -> PROT_RW (D2/D3/D4). DMLocked:
 *       PROT_NONE under the lock.
 *   Sweep                 sweepDeferredMadvise: locked, COMPRESSED+pending
 *                         -> PROT_NONE
 * Other application threads: AppFault = handleFault on any protected page.
 *)
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS
    Pin,         \* BOOLEAN: the guard pins its pages (FALSE = pre-#175 retry path)
    Touch,       \* BOOLEAN: the guard write-touches each page after pinning it
    P3Locked,    \* BOOLEAN: Phase 3 mprotect(PROT_READ) under the page lock
    SnapLocked,  \* BOOLEAN: non-deferred compressPage keeps the lock across its snapshot mprotect(PROT_READ)
    DMLocked,    \* BOOLEAN: deferMadvise branch: mprotect(PROT_NONE) under the lock
    Deferred,    \* BOOLEAN: deferred reclaim (default) vs SMASH_DEFERRED_RECLAIM=0
    P2Chunk,     \* BOOLEAN: SMASH_P2_CHUNK (default on); FALSE = deferMadvise branch
    SettleFail,  \* BOOLEAN: settlePinnedLocked may fail (VMA cap)
    Rounds,      \* syscalls per kernel thread
    Comps        \* compressor actors

Pages == {"p1", "p2"}
KThreads == {"t1", "t2"}
Order(t) == IF t = "t1" THEN << "p1", "p2" >> ELSE << "p1" >>
G(t) == {Order(t)[i] : i \in 1..Len(Order(t))}
Pos(t, p) == CHOOSE i \in 1..Len(Order(t)) : Order(t)[i] = p

States == {"ACTIVE", "AM", "COMPRESSING", "SHADOW", "COMPRESSED"}
Prots == {"RW", "RO", "NONE"}

VARIABLES st, prot, pins, pend,       \* per page
          kpc, kidx, krnd,            \* per kernel thread
          cpc, ctgt,                  \* per compressor actor
          lost                        \* ghost
vars == << st, prot, pins, pend, kpc, kidx, krnd, cpc, ctgt, lost >>
pageVars == << st, prot, pins, pend >>

Init ==
    /\ st = [p \in Pages |-> "ACTIVE"] /\ prot = [p \in Pages |-> "RW"]
    /\ pins = [p \in Pages |-> 0] /\ pend = [p \in Pages |-> FALSE]
    /\ kpc = [t \in KThreads |-> "pin"] /\ kidx = [t \in KThreads |-> 1]
    /\ krnd = [t \in KThreads |-> 0]
    /\ cpc = [c \in Comps |-> "idle"] /\ ctgt = [c \in Comps |-> "p1"]
    /\ lost = FALSE

\* Set page p's (st, prot, pend); pins unchanged.
SetPage(p, s, r, d) == st' = [st EXCEPT ![p] = s] /\ prot' = [prot EXCEPT ![p] = r]
                       /\ pend' = [pend EXCEPT ![p] = d]

\* handleFault on a protected page (under its lock; a COMPRESSING page waits).
Fault(p) == prot[p] # "RW" /\ st[p] # "COMPRESSING" /\ SetPage(p, "ACTIVE", "RW", FALSE)

\* ---------------- kernel threads ----------------

KPin(t) == kpc[t] = "pin" /\
    IF ~Pin THEN kpc' = [kpc EXCEPT ![t] = "ready"] /\ UNCHANGED << pageVars, kidx, krnd, cpc, ctgt, lost >>
    ELSE IF kidx[t] > Len(Order(t))
      THEN kpc' = [kpc EXCEPT ![t] = IF Touch THEN "touch" ELSE "ready"] /\ kidx' = [kidx EXCEPT ![t] = 1]
           /\ UNCHANGED << pageVars, krnd, cpc, ctgt, lost >>
      ELSE LET p == Order(t)[kidx[t]] IN
           /\ pins' = [pins EXCEPT ![p] = @ + 1]
           /\ kidx' = [kidx EXCEPT ![t] = @ + 1]
           /\ \/ /\ st[p] \in {"COMPRESSED", "SHADOW", "AM"}      \* settle succeeds
                 /\ SetPage(p, "ACTIVE", "RW", FALSE)
              \/ /\ st[p] \notin {"COMPRESSED", "SHADOW", "AM"} \/ SettleFail  \* nothing / failed
                 /\ UNCHANGED << st, prot, pend >>
           /\ UNCHANGED << kpc, krnd, cpc, ctgt, lost >>

KTouch(t) == kpc[t] = "touch" /\
    IF kidx[t] > Len(Order(t))
      THEN kpc' = [kpc EXCEPT ![t] = "ready"] /\ kidx' = [kidx EXCEPT ![t] = 1]
           /\ UNCHANGED << pageVars, krnd, cpc, ctgt, lost >>
      ELSE LET p == Order(t)[kidx[t]] IN
           /\ \/ prot[p] = "RW" /\ UNCHANGED << st, prot, pend >>     \* no fault
              \/ Fault(p)
           /\ kidx' = [kidx EXCEPT ![t] = @ + 1]
           /\ UNCHANGED << pins, kpc, krnd, cpc, ctgt, lost >>

KConsume(t) == kpc[t] = "ready" /\ kpc' = [kpc EXCEPT ![t] = "consumed"]
               /\ UNCHANGED << pageVars, kidx, krnd, cpc, ctgt, lost >>

KWrite(t) == kpc[t] = "consumed"
    /\ lost' = (lost \/ \E p \in G(t) : prot[p] # "RW")
    /\ kpc' = [kpc EXCEPT ![t] = IF Pin THEN "unpin" ELSE "next"]
    /\ UNCHANGED << pageVars, kidx, krnd, cpc, ctgt >>

KUnpin(t) == kpc[t] = "unpin" /\
    IF kidx[t] > Len(Order(t))
      THEN kpc' = [kpc EXCEPT ![t] = "next"] /\ kidx' = [kidx EXCEPT ![t] = 1]
           /\ UNCHANGED << pageVars, krnd, cpc, ctgt, lost >>
      ELSE LET p == Order(t)[kidx[t]] IN
           /\ pins' = [pins EXCEPT ![p] = @ - 1] /\ kidx' = [kidx EXCEPT ![t] = @ + 1]
           /\ UNCHANGED << st, prot, pend, kpc, krnd, cpc, ctgt, lost >>

KNext(t) == kpc[t] = "next"
    /\ krnd' = [krnd EXCEPT ![t] = @ + 1]
    /\ kpc' = [kpc EXCEPT ![t] = IF krnd[t] + 1 < Rounds THEN "pin" ELSE "done"]
    /\ UNCHANGED << pageVars, kidx, cpc, ctgt, lost >>

\* ---------------- compressor ----------------

Go(c, pc, p) == cpc' = [cpc EXCEPT ![c] = pc] /\ ctgt' = [ctgt EXCEPT ![c] = p]
Idle(c) == cpc' = [cpc EXCEPT ![c] = "idle"] /\ UNCHANGED ctgt
Keep == UNCHANGED << pins, kpc, kidx, krnd, lost >>

\* Phase 3: lock-free CAS, then flushPhase3Run.
P3Cas(c, p) == cpc[c] = "idle" /\ st[p] = "ACTIVE"
    /\ st' = [st EXCEPT ![p] = "AM"] /\ Go(c, "p3", p) /\ UNCHANGED << prot, pend >> /\ Keep
P3Flush(c) == cpc[c] = "p3" /\ LET p == ctgt[c] IN
    /\ (IF st[p] # "AM" THEN Idle(c) /\ UNCHANGED << st, prot, pend >>
        ELSE IF pins[p] > 0 THEN SetPage(p, "ACTIVE", prot[p], pend[p]) /\ Idle(c)
        ELSE IF P3Locked THEN SetPage(p, "AM", "RO", pend[p]) /\ Idle(c)
        ELSE Go(c, "p3gap", p) /\ UNCHANGED << st, prot, pend >>)
    /\ Keep
P3Prot(c) == cpc[c] = "p3gap" /\ LET p == ctgt[c] IN
    prot' = [prot EXCEPT ![p] = "RO"] /\ Idle(c) /\ UNCHANGED << st, pend >> /\ Keep

ArmRC(c, p) == cpc[c] = "idle" /\ pins[p] = 0 /\ st[p] = "ACTIVE"
    /\ SetPage(p, "AM", "NONE", pend[p]) /\ UNCHANGED << cpc, ctgt >> /\ Keep
Esc(c, p) == cpc[c] = "idle" /\ pins[p] = 0 /\ st[p] = "AM"
    /\ SetPage(p, "AM", "NONE", pend[p]) /\ UNCHANGED << cpc, ctgt >> /\ Keep

\* Deferred reclaim (default).
CompD(c, p) == Deferred /\ cpc[c] = "idle" /\ pins[p] = 0 /\ st[p] \in {"ACTIVE", "AM"}
    /\ SetPage(p, "SHADOW", "RW", pend[p]) /\ UNCHANGED << cpc, ctgt >> /\ Keep
PhaseB(c, p) == Deferred /\ cpc[c] = "idle" /\ st[p] = "SHADOW"
    /\ (IF pins[p] > 0 THEN SetPage(p, "ACTIVE", "RW", pend[p])
        ELSE SetPage(p, "COMPRESSED", "NONE", pend[p]))
    /\ UNCHANGED << cpc, ctgt >> /\ Keep

\* compressPage's tail once the snapshot is taken (page PROT_READ, locked).
TailLocked(c, p) ==
    IF P2Chunk THEN SetPage(p, "COMPRESSED", "RO", TRUE) /\ Idle(c)
    ELSE IF DMLocked THEN SetPage(p, "COMPRESSED", "NONE", TRUE) /\ Idle(c)
    ELSE SetPage(p, "COMPRESSED", "RO", TRUE) /\ Go(c, "d2", p)

CompND1(c, p) == ~Deferred /\ cpc[c] = "idle" /\ pins[p] = 0 /\ st[p] \in {"ACTIVE", "AM"}
    /\ (IF SnapLocked THEN TailLocked(c, p)
        ELSE SetPage(p, "COMPRESSING", prot[p], pend[p]) /\ Go(c, "cg1", p))
    /\ Keep
CompND2(c) == cpc[c] = "cg1" /\ LET p == ctgt[c] IN       \* unlocked mprotect(PROT_READ)
    prot' = [prot EXCEPT ![p] = "RO"] /\ Go(c, "cg2", p) /\ UNCHANGED << st, pend >> /\ Keep
CompND3(c) == cpc[c] = "cg2" /\ LET p == ctgt[c] IN       \* relock, state check
    /\ (IF st[p] # "COMPRESSING" THEN SetPage(p, st[p], "RW", pend[p]) /\ Idle(c)
        ELSE TailLocked(c, p))
    /\ Keep
D2(c) == cpc[c] = "d2" /\ LET p == ctgt[c] IN             \* unlocked state check
    /\ (IF st[p] = "COMPRESSED" THEN Go(c, "d3", p) ELSE Idle(c))
    /\ UNCHANGED << st, prot, pend >> /\ Keep
D3(c) == cpc[c] = "d3" /\ LET p == ctgt[c] IN             \* unlocked mprotect(PROT_NONE)
    prot' = [prot EXCEPT ![p] = "NONE"] /\ Go(c, "d4", p) /\ UNCHANGED << st, pend >> /\ Keep
D4(c) == cpc[c] = "d4" /\ LET p == ctgt[c] IN             \* pinned: give its access back
    /\ (IF pins[p] > 0 /\ st[p] # "COMPRESSED" THEN SetPage(p, st[p], "RW", pend[p])
        ELSE UNCHANGED << st, prot, pend >>)
    /\ Idle(c) /\ Keep

Sweep(c, p) == cpc[c] = "idle" /\ st[p] = "COMPRESSED" /\ pend[p]
    /\ SetPage(p, "COMPRESSED", "NONE", FALSE) /\ UNCHANGED << cpc, ctgt >> /\ Keep

AppFault(p) == Fault(p) /\ UNCHANGED << pins, kpc, kidx, krnd, cpc, ctgt, lost >>

Done == /\ \A t \in KThreads : kpc[t] = "done"
        /\ UNCHANGED vars

Next ==
    \/ \E t \in KThreads : KPin(t) \/ KTouch(t) \/ KConsume(t) \/ KWrite(t) \/ KUnpin(t) \/ KNext(t)
    \/ \E c \in Comps : \/ P3Flush(c) \/ P3Prot(c) \/ CompND2(c) \/ CompND3(c) \/ D2(c) \/ D3(c) \/ D4(c)
                        \/ \E p \in Pages : P3Cas(c, p) \/ ArmRC(c, p) \/ Esc(c, p) \/ CompD(c, p)
                                            \/ PhaseB(c, p) \/ CompND1(c, p) \/ Sweep(c, p)
    \/ \E p \in Pages : AppFault(p)
    \/ Done
Spec == Init /\ [][Next]_vars

\* ---------------- properties ----------------

TypeOK ==
    /\ st \in [Pages -> States] /\ prot \in [Pages -> Prots]
    /\ pins \in [Pages -> 0..2] /\ pend \in [Pages -> BOOLEAN]
    /\ kpc \in [KThreads -> {"pin", "touch", "ready", "consumed", "unpin", "next", "done"}]
    /\ lost \in BOOLEAN

NoLostMessage == ~lost
\* While a thread is between "kernel consumed" and "kernel wrote", every page
\* it pinned is writable (resident, PROT_RW).
InFlightWritable == \A t \in KThreads : kpc[t] = "consumed" => \A p \in G(t) : prot[p] = "RW"

\* pins[p] = the number of threads holding a pin on p (two threads share p1).
Holds(t, p) ==
    /\ Pin /\ p \in G(t)
    /\ \/ kpc[t] = "pin" /\ Pos(t, p) < kidx[t]
       \/ kpc[t] \in {"touch", "ready", "consumed"}
       \/ kpc[t] = "unpin" /\ Pos(t, p) >= kidx[t]
PinCount == \A p \in Pages : pins[p] = Cardinality({t \in KThreads : Holds(t, p)})
=============================================================================
