--------------------------- MODULE SmashGateRetry ---------------------------
(*
 * SmashGateRetry -- what an effect on an external uffd page does when its
 * ioctl fails EAGAIN. Companion: SmashGateRetry.lean.
 *
 * Kernel (Linux 6.12): while an event on ext_uffd_ is unread (a raw
 * madvise(DONTNEED) / munmap / mremap of a registered range, or smash's own
 * drop of its twin scratch, blocks until smash's reader has read it),
 * ctx->mmap_changing > 0 and every UFFDIO_COPY / ZEROPAGE / MOVE on that
 * uffd fails EAGAIN (fs/userfaultfd.c userfaultfd_copy, mm/userfaultfd.c
 * mfill_atomic: "copy" = -EAGAIN). The read ends it.
 *
 * smash (compressor_thread.h, uffdCopy / uffdMove / zeroFillObservedLocked):
 * each effect runs in a shared section of rm_gate_ (writer-preferring; the
 * reader holds it exclusively around its read()). EAGAIN: leave the section
 * and retry, unless this thread was already in a section when the effect
 * began (then the reader cannot get the gate while we wait: give up).
 *   master: the "already in a section?" test is gateNested(), asked INSIDE
 *           the effect's own section, where it is always true: every EAGAIN
 *           gives up at once.
 *   fixed:  the test is taken before the section.
 * What a give-up costs depends on the caller:
 *   restore COPY (fault path): the page stays COMPRESSED with its blob, the
 *           access re-faults and tries again. Benign ("[smash] UFFDIO_COPY
 *           failed" printed once, uffd_copy_fail_ counted).
 *   MOVE back (reclaim verify mismatch, restoreScratchLocked): the frame in
 *           the scratch is the only copy of the page; the fallback makes
 *           MaxRound rounds of UFFDIO_COPY (same EAGAIN) and /proc/self/mem
 *           (cannot fill a MISSING uffd page), then abort()s.
 *
 * Actors: NDisc discards (begin: mmc++, queue the event, block; the read
 * wakes them; mmc--, return), the reader (want the gate exclusively, read
 * every queued event, release), an app fault restoring a compressed page,
 * the compressor's MOVE back (page lock held), and optionally (Nested) a
 * thread whose effect runs inside an outer section of its own. An actor
 * that retries an EAGAIN waits for mmc = 0 (spinning changes nothing), so a
 * retry that can never end is a TLC deadlock.
 *
 * Variant:
 *   "master"  the nested test inside the section (BUGGY: NoAbort violated:
 *             the reader is slower than MaxRound fallback rounds).
 *   "fixed"   the nested test before the section.
 *   "nonest"  no nested test at all (always retry): the nested thread
 *             waits for the reader while it keeps the reader out
 *             (BUGGY: deadlock). Why the test must stay.
 *
 * NoAbort:  the MOVE back never gives up (abort()).
 * AppData:  a restored page holds the blob (1), never zero: in every
 *           variant, also master (the fault-path give-up is benign).
 *)
EXTENDS Naturals

CONSTANTS Variant, NDisc, MaxRound, Nested

Discs == 1..NDisc

VARIABLES mmc, gsh, gw, dpc, rpc, apc, aval, mpc, mround, npc, ndepth

vars == << mmc, gsh, gw, dpc, rpc, apc, aval, mpc, mround, npc, ndepth >>

Init ==
  /\ mmc = 0 /\ gsh = 0 /\ gw = FALSE
  /\ dpc = [d \in Discs |-> "idle"]
  /\ rpc = "idle"
  /\ apc = "enter" /\ aval = 0
  /\ mpc = "enter" /\ mround = 0
  /\ npc = IF Nested THEN "outer" ELSE "done"
  /\ ndepth = 0

\* EAGAIN in a section: does the effect give up? `before` = this thread was
\* in a section before the effect entered its own.
GiveUp(before) == CASE Variant = "master" -> TRUE        \* gateNested() inside: always TRUE
                    [] Variant = "fixed"  -> before
                    [] OTHER              -> FALSE       \* "nonest"

\* ------------------------------------------------------------ discards --
DBegin(d) ==
  /\ dpc[d] = "idle" /\ dpc' = [dpc EXCEPT ![d] = "queued"] /\ mmc' = mmc + 1
  /\ UNCHANGED << gsh, gw, rpc, apc, aval, mpc, mround, npc, ndepth >>
DReturn(d) ==
  /\ dpc[d] = "woken" /\ dpc' = [dpc EXCEPT ![d] = "done"] /\ mmc' = mmc - 1
  /\ UNCHANGED << gsh, gw, rpc, apc, aval, mpc, mround, npc, ndepth >>

\* -------------------------------------------------------------- reader --
RWant ==
  /\ rpc = "idle" /\ \E d \in Discs : dpc[d] = "queued"
  /\ rpc' = "want" /\ gw' = TRUE
  /\ UNCHANGED << mmc, gsh, dpc, apc, aval, mpc, mround, npc, ndepth >>
RRead ==   \* gate exclusive (no shared holder), read(), release
  /\ rpc = "want" /\ gsh = 0
  /\ dpc' = [d \in Discs |-> IF dpc[d] = "queued" THEN "woken" ELSE dpc[d]]
  /\ rpc' = "idle" /\ gw' = FALSE
  /\ UNCHANGED << mmc, gsh, apc, aval, mpc, mround, npc, ndepth >>

\* ------------------------------------------- app fault: restore COPY ----
AEnter ==
  /\ apc = "enter" /\ ~gw /\ gsh' = gsh + 1 /\ apc' = "eff"
  /\ UNCHANGED << mmc, gw, dpc, rpc, aval, mpc, mround, npc, ndepth >>
AEff ==
  /\ apc = "eff" /\ gsh' = gsh - 1
  /\ IF mmc = 0
       THEN apc' = "done" /\ aval' = 1                     \* COPY of the blob
       ELSE apc' = (IF GiveUp(FALSE) THEN "enter" ELSE "wait") /\ UNCHANGED aval
            \* give up: still COMPRESSED, blob kept; the access re-faults
  /\ UNCHANGED << mmc, gw, dpc, rpc, mpc, mround, npc, ndepth >>
AWait ==
  /\ apc = "wait" /\ mmc = 0 /\ apc' = "enter"
  /\ UNCHANGED << mmc, gsh, gw, dpc, rpc, aval, mpc, mround, npc, ndepth >>

\* ---------------------------------------- compressor: MOVE back -------
MEnter ==
  /\ mpc = "enter" /\ ~gw /\ gsh' = gsh + 1 /\ mpc' = "eff"
  /\ UNCHANGED << mmc, gw, dpc, rpc, apc, aval, mround, npc, ndepth >>
MEff ==
  /\ mpc = "eff" /\ gsh' = gsh - 1
  /\ IF mmc = 0
       THEN mpc' = "done"
       ELSE mpc' = (IF GiveUp(FALSE) THEN "fbenter" ELSE "wait")
  /\ UNCHANGED << mmc, gw, dpc, rpc, apc, aval, mround, npc, ndepth >>
MWait ==
  /\ mpc = "wait" /\ mmc = 0 /\ mpc' = "enter"
  /\ UNCHANGED << mmc, gsh, gw, dpc, rpc, apc, aval, mround, npc, ndepth >>
\* restoreScratchLocked's rounds: UFFDIO_COPY (gives up as above), then
\* /proc/self/mem, which cannot fill a MISSING uffd page; abort after the last.
MFbEnter ==
  /\ mpc = "fbenter" /\ ~gw /\ gsh' = gsh + 1 /\ mpc' = "fbeff"
  /\ UNCHANGED << mmc, gw, dpc, rpc, apc, aval, mround, npc, ndepth >>
MFbEff ==
  /\ mpc = "fbeff" /\ gsh' = gsh - 1
  /\ IF mmc = 0
       THEN mpc' = "done" /\ UNCHANGED mround
       ELSE IF mround + 1 >= MaxRound
              THEN mpc' = "aborted" /\ mround' = mround + 1
              ELSE mpc' = "fbenter" /\ mround' = mround + 1
  /\ UNCHANGED << mmc, gw, dpc, rpc, apc, aval, npc, ndepth >>

\* ------------------------------- a thread already in a section --------
NOuter ==
  /\ npc = "outer" /\ ~gw /\ gsh' = gsh + 1 /\ ndepth' = 1 /\ npc' = "inner"
  /\ UNCHANGED << mmc, gw, dpc, rpc, apc, aval, mpc, mround >>
NInner ==  \* the nested effect's own section: re-entrant (no gate change)
  /\ npc = "inner"
  /\ IF mmc = 0
       THEN npc' = "leave"
       ELSE npc' = (IF GiveUp(ndepth > 0) THEN "leave" ELSE "nwait")
  /\ UNCHANGED << mmc, gsh, gw, dpc, rpc, apc, aval, mpc, mround, ndepth >>
NWait ==
  /\ npc = "nwait" /\ mmc = 0 /\ npc' = "inner"
  /\ UNCHANGED << mmc, gsh, gw, dpc, rpc, apc, aval, mpc, mround, ndepth >>
NLeave ==
  /\ npc = "leave" /\ gsh' = gsh - 1 /\ ndepth' = 0 /\ npc' = "done"
  /\ UNCHANGED << mmc, gw, dpc, rpc, apc, aval, mpc, mround >>

Final ==
  /\ \A d \in Discs : dpc[d] = "done"
  /\ apc = "done" /\ mpc \in {"done", "aborted"} /\ npc = "done"
Done == Final /\ UNCHANGED vars   \* the only stuttering state

Next ==
  \/ \E d \in Discs : DBegin(d) \/ DReturn(d)
  \/ RWant \/ RRead
  \/ AEnter \/ AEff \/ AWait
  \/ MEnter \/ MEff \/ MWait \/ MFbEnter \/ MFbEff
  \/ NOuter \/ NInner \/ NWait \/ NLeave
  \/ Done

Spec == Init /\ [][Next]_vars

TypeOK ==
  /\ mmc \in 0..NDisc /\ gsh \in 0..3 /\ gw \in BOOLEAN
  /\ mround \in 0..MaxRound /\ ndepth \in 0..1 /\ aval \in {0, 1}

NoAbort == mpc # "aborted"
AppData == apc = "done" => aval = 1
=============================================================================
