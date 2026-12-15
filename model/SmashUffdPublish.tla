------------------------- MODULE SmashUffdPublish -------------------------
(***************************************************************************)
(* CompressorThread::uffdInit (src/compress/compressor_thread.h) turning   *)
(* userfaultfd mode on while app threads run (a thread started by a shared *)
(* library's constructor runs before libsmash's constructor starts the     *)
(* compressor).                                                             *)
(*                                                                         *)
(* In a range registered with smash's uffd for MISSING faults, a MISSING   *)
(* page (empty PTE) fails every kernel-mode access with EFAULT. Every such *)
(* page must end up mapped (pte "P": written, or the zero page). A lazily  *)
(* freed page ("L", MADV_FREE) is present until the kernel reclaims it,    *)
(* which it may do at any moment, turning it MISSING.                      *)
(*                                                                         *)
(* Actors (one page each):                                                 *)
(*   W  uffdInit: REGISTER the arena; publish the fd and read the          *)
(*      watermark of committed pages; zero-fill the MISSING arena pages    *)
(*      below it; later (a tick) register the external page and zero-fill  *)
(*      its holes (registerExternalRun).                                   *)
(*   C  a commit (VmRegion::ensureCommitted) of page c, fresh and MISSING: *)
(*      advance the bump pointer, check the fd (zero-fill c if set),       *)
(*      advance committed_pages_.                                          *)
(*   D  a drop (decommitPages + uffdZeroFill) of arena page d: madvise,    *)
(*      check the fd, zero-fill d if set.                                  *)
(*   M  the madvise wrapper on tracked external page e: choose the advice, *)
(*      madvise, refill (zero-fill e if the fd is set and e registered).   *)
(*   K  the kernel: reclaims a lazily freed page at any time.              *)
(*                                                                         *)
(* Constants:                                                              *)
(*   MadvFix  TRUE: MADV_FREE becomes DONTNEED unless smash will never     *)
(*            register (g_uffd_off; never set here: uffd comes on).        *)
(*            FALSE (master): only if the fd is already published.         *)
(*   PubLock  TRUE: the fd store and the watermark read happen under       *)
(*            commit_lock_, which C holds from its fd check to its         *)
(*            committed_pages_ advance; the watermark is committed_pages_. *)
(*            FALSE (master): plain store, then a load of the bump.        *)
(*   Fences   TRUE: seq_cst fences after W's publication and after D's     *)
(*            madvise. FALSE (master): none.                               *)
(*   SB       TRUE: store buffering (x86-TSO, and arm64): a thread's       *)
(*            stores to fd, bump and d's PTE may become visible to others  *)
(*            after its own later loads. A fence, a lock acquire (an RMW)  *)
(*            and a lock release drain the buffer. FALSE: sequential       *)
(*            consistency.                                                 *)
(*                                                                         *)
(* Invariant NoStrayMissing: once every actor is done and every buffer is  *)
(* drained, no registered page is MISSING or lazily freed.                 *)
(***************************************************************************)
EXTENDS Naturals

CONSTANTS MadvFix, PubLock, Fences, SB

Pages == {"c", "d", "e"}
Arena == {"c", "d"}

VARIABLES
    pte,      \* [Pages -> {"P", "M", "L"}], as visible in memory
    reg,      \* [Pages -> BOOLEAN]: registered with smash's uffd (MISSING)
    fd,       \* the fd store, visible
    fdBuf,    \* W's fd store still in W's store buffer
    bump,     \* C's bump store, visible (page c reserved)
    bumpBuf,  \* C's bump store still buffered
    dropBuf,  \* D's PTE clear still buffered
    cAdv,     \* committed_pages_ covers c
    wm,       \* c is below the watermark W's zero-fill pass covers
    lock,     \* commit_lock_: "none" | "W" | "C"
    pcW, pcC, pcD, pcM,
    sawC, sawD, adv

vars == <<pte, reg, fd, fdBuf, bump, bumpBuf, dropBuf, cAdv, wm, lock,
          pcW, pcC, pcD, pcM, sawC, sawD, adv>>

Init ==
    /\ pte = [p \in Pages |-> IF p = "c" THEN "M" ELSE "P"]
    /\ reg = [p \in Pages |-> FALSE]
    /\ fd = FALSE /\ fdBuf = FALSE
    /\ bump = FALSE /\ bumpBuf = FALSE
    /\ dropBuf = FALSE
    /\ cAdv = FALSE /\ wm = FALSE
    /\ lock = "none"
    /\ pcW = "reg" /\ pcC = "bump" /\ pcD = "drop" /\ pcM = "decide"
    /\ sawC = FALSE /\ sawD = FALSE /\ adv = "none"

Fill(p) == IF pte[p] = "M" THEN "P" ELSE pte[p]   \* UFFDIO_ZEROPAGE: present pages skipped

(* ---------------- W: uffdInit, then a tick -------------------------- *)
WReg == /\ pcW = "reg"
        /\ reg' = [p \in Pages |-> IF p \in Arena THEN TRUE ELSE reg[p]]
        /\ pcW' = IF PubLock THEN "lock" ELSE "pub"
        /\ UNCHANGED <<pte, fd, fdBuf, bump, bumpBuf, dropBuf, cAdv, wm, lock, pcC, pcD, pcM, sawC, sawD, adv>>
WLock == /\ pcW = "lock" /\ lock = "none"
         /\ lock' = "W" /\ pcW' = "pub"
         /\ UNCHANGED <<pte, reg, fd, fdBuf, bump, bumpBuf, dropBuf, cAdv, wm, pcC, pcD, pcM, sawC, sawD, adv>>
WPub == /\ pcW = "pub"
        /\ IF SB THEN fdBuf' = TRUE /\ UNCHANGED fd ELSE fd' = TRUE /\ UNCHANGED fdBuf
        /\ pcW' = "snap"
        /\ UNCHANGED <<pte, reg, bump, bumpBuf, dropBuf, cAdv, wm, lock, pcC, pcD, pcM, sawC, sawD, adv>>
\* The watermark load: committed_pages_ under the lock (fixed), else the
\* bump. Without the lock, Fences drains W's buffer first (the fence after
\* the publication); with it, the unlock that follows drains it.
WSnap == /\ pcW = "snap"
         /\ (Fences /\ ~PubLock => ~fdBuf)
         /\ wm' = IF PubLock THEN cAdv ELSE bump
         /\ lock' = IF PubLock THEN "none" ELSE lock
         /\ fd' = IF PubLock THEN fd \/ fdBuf ELSE fd
         /\ fdBuf' = IF PubLock THEN FALSE ELSE fdBuf
         /\ pcW' = IF Fences /\ PubLock THEN "fence" ELSE "scan"
         /\ UNCHANGED <<pte, reg, bump, bumpBuf, dropBuf, cAdv, pcC, pcD, pcM, sawC, sawD, adv>>
\* The fence after the locked publication (uffdInit): nothing buffered by
\* now (the unlock drained it); kept as a step for the code's shape.
WFence == /\ pcW = "fence" /\ ~fdBuf
          /\ pcW' = "scan"
          /\ UNCHANGED <<pte, reg, fd, fdBuf, bump, bumpBuf, dropBuf, cAdv, wm, lock, pcC, pcD, pcM, sawC, sawD, adv>>
WScan == /\ pcW = "scan"
         /\ pte' = [p \in Pages |-> IF p = "d" \/ (p = "c" /\ wm) THEN Fill(p) ELSE pte[p]]
         /\ pcW' = "extreg"
         /\ UNCHANGED <<reg, fd, fdBuf, bump, bumpBuf, dropBuf, cAdv, wm, lock, pcC, pcD, pcM, sawC, sawD, adv>>
\* registerExternalRun: flags + REGISTER (a syscall: W's buffer drains), then the hole scan.
WExtReg == /\ pcW = "extreg"
           /\ reg' = [reg EXCEPT !["e"] = TRUE]
           /\ fd' = (fd \/ fdBuf) /\ fdBuf' = FALSE
           /\ pcW' = "extfill"
           /\ UNCHANGED <<pte, bump, bumpBuf, dropBuf, cAdv, wm, lock, pcC, pcD, pcM, sawC, sawD, adv>>
WExtFill == /\ pcW = "extfill"
            /\ pte' = [pte EXCEPT !["e"] = Fill("e")]
            /\ pcW' = "done"
            /\ UNCHANGED <<reg, fd, fdBuf, bump, bumpBuf, dropBuf, cAdv, wm, lock, pcC, pcD, pcM, sawC, sawD, adv>>
WFlush == /\ fdBuf
          /\ fd' = TRUE /\ fdBuf' = FALSE
          /\ UNCHANGED <<pte, reg, bump, bumpBuf, dropBuf, cAdv, wm, lock, pcW, pcC, pcD, pcM, sawC, sawD, adv>>

(* ---------------- C: ensureCommitted of fresh page c --------------- *)
CBump == /\ pcC = "bump"
         /\ IF SB THEN bumpBuf' = TRUE /\ UNCHANGED bump ELSE bump' = TRUE /\ UNCHANGED bumpBuf
         /\ pcC' = IF PubLock THEN "lock" ELSE "check"
         /\ UNCHANGED <<pte, reg, fd, fdBuf, dropBuf, cAdv, wm, lock, pcW, pcD, pcM, sawC, sawD, adv>>
\* A lock acquire is an RMW: C's buffer drains.
CLock == /\ pcC = "lock" /\ lock = "none"
         /\ lock' = "C" /\ bump' = (bump \/ bumpBuf) /\ bumpBuf' = FALSE
         /\ pcC' = "check"
         /\ UNCHANGED <<pte, reg, fd, fdBuf, dropBuf, cAdv, wm, pcW, pcD, pcM, sawC, sawD, adv>>
CCheck == /\ pcC = "check"
          /\ sawC' = fd
          /\ pcC' = "fill"
          /\ UNCHANGED <<pte, reg, fd, fdBuf, bump, bumpBuf, dropBuf, cAdv, wm, lock, pcW, pcD, pcM, sawD, adv>>
CFill == /\ pcC = "fill"
         /\ pte' = IF sawC THEN [pte EXCEPT !["c"] = Fill("c")] ELSE pte
         /\ pcC' = "adv"
         /\ UNCHANGED <<reg, fd, fdBuf, bump, bumpBuf, dropBuf, cAdv, wm, lock, pcW, pcD, pcM, sawC, sawD, adv>>
\* committed_pages_ store; with the lock, the release drains C's buffer.
CAdv == /\ pcC = "adv"
        /\ cAdv' = TRUE
        /\ lock' = IF PubLock THEN "none" ELSE lock
        /\ pcC' = "done"
        /\ UNCHANGED <<pte, reg, fd, fdBuf, bump, bumpBuf, dropBuf, wm, pcW, pcD, pcM, sawC, sawD, adv>>
CFlush == /\ bumpBuf
          /\ bump' = TRUE /\ bumpBuf' = FALSE
          /\ UNCHANGED <<pte, reg, fd, fdBuf, dropBuf, cAdv, wm, lock, pcW, pcC, pcD, pcM, sawC, sawD, adv>>

(* ---------------- D: decommitPages + uffdZeroFill of page d -------- *)
DDrop == /\ pcD = "drop"
         /\ IF SB THEN dropBuf' = TRUE /\ UNCHANGED pte ELSE pte' = [pte EXCEPT !["d"] = "M"] /\ UNCHANGED dropBuf
         /\ pcD' = "check"
         /\ UNCHANGED <<reg, fd, fdBuf, bump, bumpBuf, cAdv, wm, lock, pcW, pcC, pcM, sawC, sawD, adv>>
DCheck == /\ pcD = "check"
          /\ (Fences => ~dropBuf)
          /\ sawD' = fd
          /\ pcD' = "fill"
          /\ UNCHANGED <<pte, reg, fd, fdBuf, bump, bumpBuf, dropBuf, cAdv, wm, lock, pcW, pcC, pcM, sawC, adv>>
\* The fill is an ioctl on D's own page: D's drop is in place by then.
DFill == /\ pcD = "fill"
         /\ (sawD => ~dropBuf)
         /\ pte' = IF sawD THEN [pte EXCEPT !["d"] = Fill("d")] ELSE pte
         /\ pcD' = "done"
         /\ UNCHANGED <<reg, fd, fdBuf, bump, bumpBuf, dropBuf, cAdv, wm, lock, pcW, pcC, pcM, sawC, sawD, adv>>
DFlush == /\ dropBuf
          /\ pte' = [pte EXCEPT !["d"] = "M"] /\ dropBuf' = FALSE
          /\ UNCHANGED <<reg, fd, fdBuf, bump, bumpBuf, cAdv, wm, lock, pcW, pcC, pcD, pcM, sawC, sawD, adv>>

(* ---------------- M: the madvise(MADV_FREE) wrapper on page e ------ *)
MDecide == /\ pcM = "decide"
           /\ adv' = IF MadvFix \/ fd THEN "DONTNEED" ELSE "FREE"
           /\ pcM' = "madvise"
           /\ UNCHANGED <<pte, reg, fd, fdBuf, bump, bumpBuf, dropBuf, cAdv, wm, lock, pcW, pcC, pcD, sawC, sawD>>
MMadvise == /\ pcM = "madvise"
            /\ pte' = [pte EXCEPT !["e"] = IF adv = "DONTNEED" THEN "M" ELSE "L"]
            /\ pcM' = "refill"
            /\ UNCHANGED <<reg, fd, fdBuf, bump, bumpBuf, dropBuf, cAdv, wm, lock, pcW, pcC, pcD, sawC, sawD, adv>>
\* refillRange: fence, then the fd and the page's registration flags.
MRefill == /\ pcM = "refill"
           /\ pte' = IF fd /\ reg["e"] THEN [pte EXCEPT !["e"] = Fill("e")] ELSE pte
           /\ pcM' = "done"
           /\ UNCHANGED <<reg, fd, fdBuf, bump, bumpBuf, dropBuf, cAdv, wm, lock, pcW, pcC, pcD, sawC, sawD, adv>>

(* ---------------- K: lazy reclaim ---------------------------------- *)
Reclaim(p) == /\ pte[p] = "L"
              /\ pte' = [pte EXCEPT ![p] = "M"]
              /\ UNCHANGED <<reg, fd, fdBuf, bump, bumpBuf, dropBuf, cAdv, wm, lock, pcW, pcC, pcD, pcM, sawC, sawD, adv>>

Next == \/ WReg \/ WLock \/ WPub \/ WSnap \/ WFence \/ WScan \/ WExtReg \/ WExtFill \/ WFlush
        \/ CBump \/ CLock \/ CCheck \/ CFill \/ CAdv \/ CFlush
        \/ DDrop \/ DCheck \/ DFill \/ DFlush
        \/ MDecide \/ MMadvise \/ MRefill
        \/ \E p \in Pages : Reclaim(p)

Spec == Init /\ [][Next]_vars

AllDone == /\ pcW = "done" /\ pcC = "done" /\ pcD = "done" /\ pcM = "done"
           /\ ~fdBuf /\ ~bumpBuf /\ ~dropBuf

NoStrayMissing == AllDone => \A p \in Pages : reg[p] => pte[p] = "P"

TypeOK == /\ pte \in [Pages -> {"P", "M", "L"}]
          /\ lock \in {"none", "W", "C"}
=============================================================================
