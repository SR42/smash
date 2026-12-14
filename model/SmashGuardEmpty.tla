--------------------------- MODULE SmashGuardEmpty ---------------------------
(*
 * SmashGuardEmpty -- which pages the syscall guard write-touches, racing the
 * allocator (allocate, free, decommit) and the compressor.
 * Companion: SmashGuardEmpty.lean (any number of pages).
 *
 * Before a syscall the guard (src/sysguard, Guard::pinPage) pins each smash
 * page of the ranges it derived from the call's description, then, unless
 * the page is "settled", writes one byte of it (smash_sg_touchw, an atomic
 * OR of 0) so a protected / reclaimed page is restored in user mode before
 * the kernel gets to it. The ranges over-approximate: write() has 30 merged
 * variant descriptions and the guard applies all of them, so a pointer-
 * shaped word in ordinary write() data names memory the kernel never
 * touches, often freed memory. "Settled" was state = ACTIVE only, so a
 * freed (EMPTY) page was touched: its zero-page mapping became a private
 * frame the allocator believes it released (it decommitted the page) and
 * the compressor never looks at (it skips EMPTY pages). clangd: 0.6-2.6 GB.
 * The fix (smash_heap.h, the guard's `settled` hook): ACTIVE or EMPTY.
 *
 * Pages: "b" is in the calling thread's own buffer, the memory the kernel
 * will access; "f" is only in the guard's over-approximated range. Another
 * thread A allocates f, writes it, frees it; the allocator decommits a freed
 * page (VmRegion decommit thread / Slab::purgeResidentEmpty: MADV_DONTNEED
 * then zero-fill, after which it believes the page holds no frame); the
 * compressor compresses an unpinned ACTIVE page (reclaim: the page becomes
 * inaccessible, PROT_NONE or uffd-MISSING).
 *
 * Per page: st (EMPTY / ACTIVE / COMPRESSED), acc (a user or kernel access
 * does not fault: a frame or the zero page is mapped RW), frame (a private
 * frame is mapped: RSS), rel (the allocator decommitted the page and has not
 * handed it out since), owner, pins.
 *
 * Guard over Order (both pages, either order), one syscall:
 *   pin     pinWaitIndex: atomic { pins++; settlePinnedLocked } -- a
 *           COMPRESSED page is restored (ACTIVE, accessible, a frame), or,
 *           when SettleFail, the restore may fail (VMA cap) and leave it.
 *   check   the `settled` hook reads the state; decides whether to touch.
 *   touch   a user-mode write: accessible -> a frame (copy-on-write of the
 *           zero page); else it faults: handleFault restores a COMPRESSED
 *           page, zero-fills an inaccessible ACTIVE one, declines an EMPTY
 *           one (probeFixup: the touch fails, nothing changes).
 *   kernel  the kernel accesses the caller's own page b.
 *   unpin
 *
 * Abstractions: each step is atomic (the paths that change a page hold its
 * lock; the guard's check is a lock-free read, a step of its own). The
 * caller owns b for the whole syscall (it is the buffer it passed), so b is
 * never freed meanwhile. b starts ACTIVE and accessible or COMPRESSED; an
 * ACTIVE but inaccessible own page (a recycled uffd page never touched) is a
 * separate question this model does not cover (the touch decision for it is
 * the same before and after the fix). f starts EMPTY and decommitted, EMPTY
 * and still inaccessible (freed while compressed, not yet decommitted),
 * EMPTY with its frame (freed, decommit pending), or allocated by A.
 *)
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS
    Mode,        \* "master": settled = ACTIVE; "fix": ACTIVE or EMPTY;
                 \* "notouch": settled = always (no touch at all)
    SettleFail   \* settlePinnedLocked may fail and leave a page COMPRESSED

Pages == {"b", "f"}

Settled(s) == CASE Mode = "master" -> s = "ACTIVE"
                [] Mode = "fix" -> s \in {"ACTIVE", "EMPTY"}
                [] OTHER -> TRUE

VARIABLES st, acc, frame, rel, owner, pins,   \* per page
          gpc, gi, dec,                       \* guard
          ord,                                \* guard order (constant per behavior)
          kfault, settleFailed                \* ghosts
vars == << st, acc, frame, rel, owner, pins, gpc, gi, dec, ord, kfault, settleFailed >>
pageVars == << st, acc, frame, rel, owner, pins >>

\* The guard walks its pages in either order (ord, chosen at Init).
Order == IF ord THEN << "b", "f" >> ELSE << "f", "b" >>

TypeOK ==
    /\ st \in [Pages -> {"EMPTY", "ACTIVE", "COMPRESSED"}]
    /\ acc \in [Pages -> BOOLEAN] /\ frame \in [Pages -> BOOLEAN] /\ rel \in [Pages -> BOOLEAN]
    /\ owner \in [Pages -> {"G", "A", "none"}] /\ pins \in [Pages -> 0..1]
    /\ gpc \in {"pin", "check", "touch", "kernel", "unpin", "done"} /\ gi \in 1..3 /\ dec \in BOOLEAN
    /\ ord \in BOOLEAN /\ kfault \in BOOLEAN /\ settleFailed \in [Pages -> BOOLEAN]

\* (st, acc, frame, rel, owner) of f at the start.
FStarts == { << "EMPTY", TRUE, FALSE, TRUE, "none" >>,      \* decommitted (zero page)
             << "EMPTY", FALSE, FALSE, FALSE, "none" >>,    \* freed while compressed
             << "EMPTY", TRUE, TRUE, FALSE, "none" >>,      \* freed, decommit pending
             << "ACTIVE", TRUE, TRUE, FALSE, "A" >>,
             << "COMPRESSED", FALSE, FALSE, FALSE, "A" >> }
BStarts == { << "ACTIVE", TRUE, TRUE, FALSE, "G" >>, << "COMPRESSED", FALSE, FALSE, FALSE, "G" >> }

Init ==
    \E bs \in BStarts, fs \in FStarts :
        /\ st = [p \in Pages |-> IF p = "b" THEN bs[1] ELSE fs[1]]
        /\ acc = [p \in Pages |-> IF p = "b" THEN bs[2] ELSE fs[2]]
        /\ frame = [p \in Pages |-> IF p = "b" THEN bs[3] ELSE fs[3]]
        /\ rel = [p \in Pages |-> IF p = "b" THEN bs[4] ELSE fs[4]]
        /\ owner = [p \in Pages |-> IF p = "b" THEN bs[5] ELSE fs[5]]
        /\ pins = [p \in Pages |-> 0]
        /\ gpc = "pin" /\ gi = 1 /\ dec = FALSE /\ ord \in BOOLEAN
        /\ kfault = FALSE /\ settleFailed = [p \in Pages |-> FALSE]

Set(p, s, a, fr) == /\ st' = [st EXCEPT ![p] = s] /\ acc' = [acc EXCEPT ![p] = a]
                    /\ frame' = [frame EXCEPT ![p] = fr]
\* Restore of a compressed page / zero-fill of an inaccessible active one.
Restore(p) == Set(p, "ACTIVE", TRUE, TRUE)

\* ---------------- the guard ----------------

GPin == gpc = "pin" /\
    IF gi > Len(Order) THEN gpc' = "check" /\ gi' = 1 /\ UNCHANGED << pageVars, dec, kfault, settleFailed, ord >>
    ELSE LET p == Order[gi] IN
         /\ pins' = [pins EXCEPT ![p] = 1]
         /\ gi' = gi + 1
         /\ \/ /\ st[p] = "COMPRESSED" /\ Restore(p) /\ UNCHANGED settleFailed
            \/ /\ st[p] = "COMPRESSED" /\ SettleFail
               /\ settleFailed' = [settleFailed EXCEPT ![p] = TRUE] /\ UNCHANGED << st, acc, frame >>
            \/ /\ st[p] # "COMPRESSED" /\ UNCHANGED << st, acc, frame, settleFailed, ord >>
         /\ UNCHANGED << rel, owner, gpc, dec, kfault, ord >>

\* check and touch alternate per page: check page gi, then touch it.
GCheck == gpc = "check" /\
    IF gi > Len(Order) THEN gpc' = "kernel" /\ gi' = 1 /\ UNCHANGED << pageVars, dec, kfault, settleFailed, ord >>
    ELSE /\ dec' = ~Settled(st[Order[gi]]) /\ gpc' = "touch"
         /\ UNCHANGED << pageVars, gi, kfault, settleFailed, ord >>

GTouch == gpc = "touch" /\
    LET p == Order[gi] IN
    /\ \/ /\ ~dec /\ UNCHANGED << st, acc, frame >>
       \/ /\ dec /\ acc[p] /\ frame' = [frame EXCEPT ![p] = TRUE] /\ UNCHANGED << st, acc >>
       \/ /\ dec /\ ~acc[p] /\ st[p] \in {"COMPRESSED", "ACTIVE"} /\ Restore(p)
       \/ /\ dec /\ ~acc[p] /\ st[p] = "EMPTY" /\ UNCHANGED << st, acc, frame >>  \* declined
    /\ gpc' = "check" /\ gi' = gi + 1
    /\ UNCHANGED << rel, owner, pins, dec, kfault, settleFailed, ord >>

GKernel == gpc = "kernel"
    /\ kfault' = (kfault \/ ~acc["b"])
    /\ frame' = [frame EXCEPT !["b"] = frame["b"] \/ acc["b"]]   \* a kernel write
    /\ gpc' = "unpin"
    /\ UNCHANGED << st, acc, rel, owner, pins, gi, dec, settleFailed, ord >>

GUnpin == gpc = "unpin" /\ pins' = [p \in Pages |-> 0] /\ gpc' = "done"
    /\ UNCHANGED << st, acc, frame, rel, owner, gi, dec, kfault, settleFailed, ord >>

\* ---------------- thread A, the allocator, the compressor (page f) ----------------

AAlloc == st["f"] = "EMPTY" /\ owner["f"] = "none"
    /\ st' = [st EXCEPT !["f"] = "ACTIVE"] /\ owner' = [owner EXCEPT !["f"] = "A"]
    /\ rel' = [rel EXCEPT !["f"] = FALSE]
    /\ UNCHANGED << acc, frame, pins, gpc, gi, dec, kfault, settleFailed, ord >>

AWrite == owner["f"] = "A"
    /\ \/ acc["f"] /\ frame' = [frame EXCEPT !["f"] = TRUE] /\ UNCHANGED << st, acc >>
       \/ ~acc["f"] /\ Restore("f")
    /\ UNCHANGED << rel, owner, pins, gpc, gi, dec, kfault, settleFailed, ord >>

\* free (the release hook: a compressed page's blob goes, the page stays as it is)
AFree == owner["f"] = "A"
    /\ st' = [st EXCEPT !["f"] = "EMPTY"] /\ owner' = [owner EXCEPT !["f"] = "none"]
    /\ UNCHANGED << acc, frame, rel, pins, gpc, gi, dec, kfault, settleFailed, ord >>

\* MADV_DONTNEED + zero-fill of a freed page; the allocator now believes it released
Decommit == st["f"] = "EMPTY" /\ owner["f"] = "none" /\ ~rel["f"]
    /\ Set("f", "EMPTY", TRUE, FALSE) /\ rel' = [rel EXCEPT !["f"] = TRUE]
    /\ UNCHANGED << owner, pins, gpc, gi, dec, kfault, settleFailed, ord >>

\* compress + reclaim an unpinned ACTIVE page (either page)
Compress(p) == st[p] = "ACTIVE" /\ pins[p] = 0 /\ acc[p]
    /\ Set(p, "COMPRESSED", FALSE, FALSE)
    /\ UNCHANGED << rel, owner, pins, gpc, gi, dec, kfault, settleFailed, ord >>

Next == GPin \/ GCheck \/ GTouch \/ GKernel \/ GUnpin
        \/ AAlloc \/ AWrite \/ AFree \/ Decommit \/ \E p \in Pages : Compress(p)
Spec == Init /\ [][Next]_vars

\* ---------------- properties ----------------

\* The kernel never meets an inaccessible page of the caller's buffer
\* (EFAULT: a lost read, a consumed message gone).
KernelSafe == ~kfault

\* No private frame on a page the allocator believes it released: such a
\* frame is RSS nothing will free until the page is handed out again.
NoHiddenFrame == \A p \in Pages : ~(st[p] = "EMPTY" /\ rel[p] /\ frame[p])

\* With settle failures: a hidden frame only on a page whose settle failed
\* (it was COMPRESSED when checked, freed and decommitted before the touch).
HiddenOnlyAfterSettleFail ==
    \A p \in Pages : (st[p] = "EMPTY" /\ rel[p] /\ frame[p]) => settleFailed[p]
=============================================================================
