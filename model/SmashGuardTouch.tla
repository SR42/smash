---------------------------- MODULE SmashGuardTouch ----------------------------
(*
 * SmashGuardTouch -- how the syscall guard touches a pinned page whose settle
 * failed, racing free + decommit. Companion: SmashGuardTouch.lean.
 * Extends SmashGuardEmpty.tla (#189) with a PROT_READ state and separate
 * read / write accessibility.
 *
 * Guard::pinPage pins a page (pinWaitIndex: atomic { pins++; settle }), then
 * asks the `settled` hook (ACTIVE or EMPTY since #189) whether it needs a
 * touch, a user-mode access that makes smash's fault handler restore the
 * page before the kernel gets to it. Settle can fail (VMA cap) and leave the
 * page protected. #189 left a window (SmashGuardEmpty_settlefail): the page
 * is checked unsettled, then freed and decommitted, then the touch WRITES it:
 * the zero page becomes a private frame the allocator believes released.
 *
 * Mode:
 *   "checkwrite"  #189: check, then write-touch.
 *   "readfirst"   the fix: check; read-touch (an inaccessible page faults
 *                 and is restored, an EMPTY one is declined, a decommitted
 *                 one reads the zero page: no frame); check again; write-touch
 *                 only a page still unsettled (PROT_READ: settle failed on a
 *                 MONITOR page, which a read does not fault).
 *   "readonly"    read-touch only, never a write (shows the write is needed).
 *   "resettle"    the fix for what readfirst leaves: read, check again, and
 *                 for a page still unsettled, decide and settle under the page
 *                 lock (CompressorThread::resettlePinnedPage): leave an EMPTY
 *                 page, settle any other (restore / mprotect RW, no write);
 *                 a settle that fails again is retried.
 *
 * Per page: st (EMPTY / ACTIVE / COMPRESSED / MONITOR), racc / wacc (a user
 * or kernel read / write does not fault: mapped readable / writable, frame or
 * zero page), frame (a private frame: RSS), rel (decommitted, not handed out
 * since), owner, pins. MONITOR is PROT_READ (ACTIVE_MONITORING armed for
 * write tracking, or COMPRESSED_SHADOW): readable, not writable, with its
 * frame. "b" is the caller's buffer (the kernel WRITES it, the harder case);
 * "f" is only in the guard's over-approximated range; thread A allocates,
 * writes and frees f; the allocator decommits a freed page; the compressor
 * compresses or arms (Monitor) an unpinned ACTIVE page. Decommit is either
 * VmRegion's (mprotect RW, then MADV_DONTNEED: the zero page, writable) or a
 * slab span's (MADV_DONTNEED only: the protection stays).
 *)
EXTENDS Naturals, Sequences

CONSTANTS Mode, SettleFail, Monitor

Pages == {"b", "f"}
Settled(s) == s \in {"ACTIVE", "EMPTY"}

VARIABLES st, racc, wacc, frame, rel, owner, pins,
          gpc, gi, dec, ord, kfault, sfail, sfailMon
vars == << st, racc, wacc, frame, rel, owner, pins, gpc, gi, dec, ord, kfault, sfail, sfailMon >>
pageVars == << st, racc, wacc, frame, rel, owner, pins >>
ghosts == << kfault, sfail, sfailMon >>

Order == IF ord THEN << "b", "f" >> ELSE << "f", "b" >>
States == {"EMPTY", "ACTIVE", "COMPRESSED", "MONITOR"}

TypeOK ==
    /\ st \in [Pages -> States]
    /\ racc \in [Pages -> BOOLEAN] /\ wacc \in [Pages -> BOOLEAN]
    /\ frame \in [Pages -> BOOLEAN] /\ rel \in [Pages -> BOOLEAN]
    /\ owner \in [Pages -> {"G", "A", "none"}] /\ pins \in [Pages -> 0..1]
    /\ gpc \in {"pin", "check", "read", "check2", "write", "resettle", "kernel", "unpin", "done"}
    /\ gi \in 1..3 /\ dec \in BOOLEAN /\ ord \in BOOLEAN /\ kfault \in BOOLEAN
    /\ sfail \in [Pages -> BOOLEAN] /\ sfailMon \in [Pages -> BOOLEAN]

\* << st, racc, wacc, frame, rel, owner >>
FStarts == { << "EMPTY", TRUE, TRUE, FALSE, TRUE, "none" >>,      \* decommitted (zero page)
             << "EMPTY", FALSE, FALSE, FALSE, FALSE, "none" >>,   \* freed while compressed
             << "EMPTY", TRUE, TRUE, TRUE, FALSE, "none" >>,      \* freed, decommit pending
             << "ACTIVE", TRUE, TRUE, TRUE, FALSE, "A" >>,
             << "COMPRESSED", FALSE, FALSE, FALSE, FALSE, "A" >> }
           \cup (IF Monitor THEN { << "MONITOR", TRUE, FALSE, TRUE, FALSE, "A" >> } ELSE {})
BStarts == { << "ACTIVE", TRUE, TRUE, TRUE, FALSE, "G" >>,
             << "COMPRESSED", FALSE, FALSE, FALSE, FALSE, "G" >> }
           \cup (IF Monitor THEN { << "MONITOR", TRUE, FALSE, TRUE, FALSE, "G" >> } ELSE {})

Init ==
    \E bs \in BStarts, fs \in FStarts :
        LET S(p) == IF p = "b" THEN bs ELSE fs IN
        /\ st = [p \in Pages |-> S(p)[1]] /\ racc = [p \in Pages |-> S(p)[2]]
        /\ wacc = [p \in Pages |-> S(p)[3]] /\ frame = [p \in Pages |-> S(p)[4]]
        /\ rel = [p \in Pages |-> S(p)[5]] /\ owner = [p \in Pages |-> S(p)[6]]
        /\ pins = [p \in Pages |-> 0]
        /\ gpc = "pin" /\ gi = 1 /\ dec = FALSE /\ ord \in BOOLEAN
        /\ kfault = FALSE /\ sfail = [p \in Pages |-> FALSE] /\ sfailMon = [p \in Pages |-> FALSE]

Set(p, s, r, w, fr) == /\ st' = [st EXCEPT ![p] = s] /\ racc' = [racc EXCEPT ![p] = r]
                       /\ wacc' = [wacc EXCEPT ![p] = w] /\ frame' = [frame EXCEPT ![p] = fr]
\* the fault handler's restore / settle: plain RW resident ACTIVE
Restore(p) == Set(p, "ACTIVE", TRUE, TRUE, TRUE)

\* ---------------- the guard ----------------

GPin == gpc = "pin" /\
    IF gi > 2 THEN gpc' = "check" /\ gi' = 1 /\ UNCHANGED << pageVars, dec, ord, ghosts >>
    ELSE LET p == Order[gi] IN
         /\ pins' = [pins EXCEPT ![p] = 1] /\ gi' = gi + 1
         /\ \/ /\ st[p] \in {"COMPRESSED", "MONITOR"} /\ Restore(p) /\ UNCHANGED << sfail, sfailMon >>
            \/ /\ st[p] \in {"COMPRESSED", "MONITOR"} /\ SettleFail
               /\ sfail' = [sfail EXCEPT ![p] = TRUE]
               /\ sfailMon' = [sfailMon EXCEPT ![p] = sfailMon[p] \/ st[p] = "MONITOR"]
               /\ UNCHANGED << st, racc, wacc, frame >>
            \/ /\ st[p] \in {"EMPTY", "ACTIVE"} /\ UNCHANGED << st, racc, wacc, frame, sfail, sfailMon >>
         /\ UNCHANGED << rel, owner, gpc, dec, ord, kfault >>

Next1(pc) == IF Mode \in {"readfirst", "readonly", "resettle"} THEN "read" ELSE "write"

GCheck == gpc = "check" /\
    IF gi > 2 THEN gpc' = "kernel" /\ gi' = 1 /\ UNCHANGED << pageVars, dec, ord, ghosts >>
    ELSE /\ dec' = ~Settled(st[Order[gi]]) /\ gpc' = Next1(gpc)
         /\ UNCHANGED << pageVars, gi, ord, ghosts >>

\* a user-mode access of kind w (TRUE: write) to p, when dec
Access(p, w) ==
    LET ok == IF w THEN wacc[p] ELSE racc[p] IN
    \/ /\ ok /\ w /\ frame' = [frame EXCEPT ![p] = TRUE] /\ UNCHANGED << st, racc, wacc >>
    \/ /\ ok /\ ~w /\ UNCHANGED << st, racc, wacc, frame >>   \* a read: zero page or the frame
    \/ /\ ~ok /\ st[p] # "EMPTY" /\ Restore(p)                  \* handled: restored / made RW
    \/ /\ ~ok /\ st[p] = "EMPTY" /\ UNCHANGED << st, racc, wacc, frame >>  \* declined (probeFixup)

GRead == gpc = "read" /\ LET p == Order[gi] IN
    /\ IF dec THEN Access(p, FALSE) ELSE UNCHANGED << st, racc, wacc, frame >>
    /\ gpc' = IF Mode = "readonly" THEN "check" ELSE "check2"
    /\ gi' = IF Mode = "readonly" THEN gi + 1 ELSE gi
    /\ UNCHANGED << rel, owner, pins, dec, ord, ghosts >>

GCheck2 == gpc = "check2" /\ dec' = (dec /\ ~Settled(st[Order[gi]]))
    /\ gpc' = (IF Mode = "resettle" THEN "resettle" ELSE "write")
    /\ UNCHANGED << pageVars, gi, ord, ghosts >>

GWrite == gpc = "write" /\ LET p == Order[gi] IN
    /\ IF dec THEN Access(p, TRUE) ELSE UNCHANGED << st, racc, wacc, frame >>
    /\ gpc' = "check" /\ gi' = gi + 1
    /\ UNCHANGED << rel, owner, pins, dec, ord, ghosts >>

\* resettle: one step under the page lock; the free path's release hook takes
\* the same lock, so the page is EMPTY (freed) or not for the whole step.
GResettle == gpc = "resettle" /\ LET p == Order[gi] IN
    \/ /\ dec /\ st[p] \in {"COMPRESSED", "MONITOR"}
       /\ SettleFail /\ UNCHANGED << st, racc, wacc, frame, gpc, gi >>   \* fails again: retry
    \/ /\ (~dec \/ st[p] \in {"EMPTY", "ACTIVE"} \/ st[p] \in {"COMPRESSED", "MONITOR"})
       /\ IF dec /\ st[p] \in {"COMPRESSED", "MONITOR"} THEN Restore(p)   \* settled (no write)
          ELSE UNCHANGED << st, racc, wacc, frame >>
       /\ gpc' = "check" /\ gi' = gi + 1
    /\ UNCHANGED << rel, owner, pins, dec, ord, ghosts >>

\* the kernel writes the caller's own buffer
GKernel == gpc = "kernel"
    /\ kfault' = (kfault \/ ~wacc["b"])
    /\ frame' = [frame EXCEPT !["b"] = frame["b"] \/ wacc["b"]]
    /\ gpc' = "unpin"
    /\ UNCHANGED << st, racc, wacc, rel, owner, pins, gi, dec, ord, sfail, sfailMon >>

GUnpin == gpc = "unpin" /\ pins' = [p \in Pages |-> 0] /\ gpc' = "done"
    /\ UNCHANGED << st, racc, wacc, frame, rel, owner, gi, dec, ord, ghosts >>

\* ---------------- thread A, the allocator, the compressor ----------------

AAlloc == st["f"] = "EMPTY" /\ owner["f"] = "none"
    /\ st' = [st EXCEPT !["f"] = "ACTIVE"] /\ owner' = [owner EXCEPT !["f"] = "A"]
    /\ rel' = [rel EXCEPT !["f"] = FALSE]
    /\ UNCHANGED << racc, wacc, frame, pins, gpc, gi, dec, ord, ghosts >>

AWrite == owner["f"] = "A"
    /\ \/ wacc["f"] /\ frame' = [frame EXCEPT !["f"] = TRUE] /\ UNCHANGED << st, racc, wacc >>
       \/ ~wacc["f"] /\ Restore("f")
    /\ UNCHANGED << rel, owner, pins, gpc, gi, dec, ord, ghosts >>

AFree == owner["f"] = "A"
    /\ st' = [st EXCEPT !["f"] = "EMPTY"] /\ owner' = [owner EXCEPT !["f"] = "none"]
    /\ UNCHANGED << racc, wacc, frame, rel, pins, gpc, gi, dec, ord, ghosts >>

\* VmRegion: PROT_RW + MADV_DONTNEED of a freed page; it now holds no frame
Decommit == st["f"] = "EMPTY" /\ owner["f"] = "none" /\ ~rel["f"]
    /\ Set("f", "EMPTY", TRUE, TRUE, FALSE) /\ rel' = [rel EXCEPT !["f"] = TRUE]
    /\ UNCHANGED << owner, pins, gpc, gi, dec, ord, ghosts >>

\* a slab span: MADV_DONTNEED only (a PROT_READ / PROT_NONE page keeps its protection)
DecommitSlab == st["f"] = "EMPTY" /\ owner["f"] = "none" /\ ~rel["f"]
    /\ frame' = [frame EXCEPT !["f"] = FALSE] /\ rel' = [rel EXCEPT !["f"] = TRUE]
    /\ UNCHANGED << st, racc, wacc, owner, pins, gpc, gi, dec, ord, ghosts >>

Compress(p) == st[p] = "ACTIVE" /\ pins[p] = 0 /\ wacc[p]
    /\ Set(p, "COMPRESSED", FALSE, FALSE, FALSE)
    /\ UNCHANGED << rel, owner, pins, gpc, gi, dec, ord, ghosts >>

Arm(p) == Monitor /\ st[p] = "ACTIVE" /\ pins[p] = 0 /\ wacc[p]
    /\ Set(p, "MONITOR", TRUE, FALSE, frame[p])
    /\ UNCHANGED << rel, owner, pins, gpc, gi, dec, ord, ghosts >>

Next == GPin \/ GCheck \/ GRead \/ GCheck2 \/ GWrite \/ GResettle \/ GKernel \/ GUnpin
        \/ AAlloc \/ AWrite \/ AFree \/ Decommit \/ DecommitSlab \/ \E p \in Pages : Compress(p) \/ Arm(p)
Spec == Init /\ [][Next]_vars

\* ---------------- properties ----------------

\* The kernel never meets an unwritable page of the caller's buffer (EFAULT).
KernelSafe == ~kfault

\* No private frame on a page the allocator believes it released.
NoHiddenFrame == \A p \in Pages : ~(st[p] = "EMPTY" /\ rel[p] /\ frame[p])

\* What is left with "readfirst" when PROT_READ pages exist: a hidden frame
\* only on a page whose settle failed while it was PROT_READ (MONITOR).
HiddenOnlyAfterReadOnlySettleFail ==
    \A p \in Pages : (st[p] = "EMPTY" /\ rel[p] /\ frame[p]) => sfailMon[p]
=============================================================================
