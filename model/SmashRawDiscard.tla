--------------------------- MODULE SmashRawDiscard ---------------------------
(*
 * SmashRawDiscard -- a raw madvise(MADV_DONTNEED) of an external uffd page
 * that smash has compressed (MISSING, contents in a blob), and the
 * UFFD_EVENT_REMOVE protocol that makes such a discard visible to smash.
 * Companion: SmashRawDiscard.lean.
 *
 * The bug (master): smash's libc madvise interposer drops the blob first,
 * but a raw syscall (the Go runtime's scavenger) bypasses it. The zap of a
 * MISSING page is a no-op, and the next access restored the OLD contents
 * where the kernel guarantees zeros.
 *
 * Kernel (Linux 6.12 madvise_dontneed_free -> userfaultfd_remove), per
 * discard on a range registered with UFFD_FEATURE_EVENT_REMOVE:
 *   (a) mmap_changing++, queue the REMOVE event, block;
 *   (b) the reader's read() releases it;
 *   (c) the madvise wakes, mmap_changing--;
 *   (d) zap: a present PTE is freed, a none PTE untouched;
 *   (e) return.
 * While mmap_changing > 0, UFFDIO_COPY / ZEROPAGE / MOVE-back (dst on the
 * ext ctx) fail with EAGAIN. The zap and a MOVE out of the page are atomic
 * with respect to each other (PTE lock): zap first -> the MOVE fails ENOENT.
 * Between (c) and (d) nothing is visible to userspace ("W2").
 *
 * The protocol (fixed):
 *   gate     a writer-preferring rwlock. Every smash effect on an ext page
 *            (restore COPY / ZEROPAGE, prefetch, reclaim MOVE-out,
 *            mismatch MOVE-back, the compressor's self-fault zero-fill) runs
 *            in a SHARED section with its flag check and its custody
 *            transition. EAGAIN: leave the gate, retry from the check.
 *            Order: page lock, then gate.
 *   reader   poll; gate EXCLUSIVE; read() (= (b)); every page in the
 *            range gets zpend_ := 1, and a custody page (COMPRESSED, SHADOW,
 *            or a reclaim in flight) also removed_ := 1; release the
 *            gate; then (page lock, gate shared) settle a flagged custody
 *            page to zero (COMPRESSED: drop the blob; SHADOW: MOVE the frame
 *            out and drop it, drop the blob; ACTIVE + MISSING, clear).
 *   restore  removed_ -> zero (ACTIVE, left MISSING), clear; else COPY. A
 *            missing fault on an ACTIVE / SHADOW page ZEROPAGEs it and
 *            clears both flags (no custody, no old contents left).
 *   reclaim  zpend_ -> no MOVE; else MOVE out (custody) in the section;
 *            post-MOVE (shared section): removed_ -> drop the frame, ACTIVE,
 *            clear; else commit COMPRESSED or MOVE the frame back.
 *   zpend_   "the zap may still come". Cleared only by an observation of
 *            the PTE as none, together with the clear in one gated section:
 *            a missing fault's zero-fill; the compressor's mincore() == 0 on
 *            a page it wants to snapshot (resident + zpend_: skip it); the
 *            libc refill's ZEROPAGE that succeeds (EEXIST leaves it). It
 *            only blocks custody (snapshot, MOVE out).
 *   exit     custody that ends without a settle (MOVE refused, shadow
 *            discard, libc detach) clears removed_; if the frame is still
 *            present (its zap may still come) it sets zpend_ instead.
 *   settle   the reader takes each page lock with tryLock and skips a busy
 *            page (every restore checks removed_ itself).
 * The last two were found by this model in the first version of the gated
 * protocol (the `_noexit_buggy` and `_blocksettle_buggy` cfgs).
 *
 * The page: st "ACTIVE" | "SHADOW" | "COMPRESSED"; present (else MISSING);
 * frame (value; 0 = zero page, k = k-th store); blob; scratch (the frame of
 * a reclaim in flight); removed, zpend; lock (page lock holder, 0 = free);
 * mmc (mmap_changing); gsh (shared holders), gw (the reader waits for
 * EXCLUSIVE: writer preference). A section is two steps: check (enter the
 * gate, decide) and effect (the ioctl and the state change, leave). An
 * actor whose ioctl got EAGAIN waits until mmc = 0 and checks again
 * (spinning on EAGAIN changes nothing else), so a stuck retry is a TLC
 * deadlock, not a livelock.
 *
 * Actors: app threads (store / load a present page; fault on MISSING:
 * blocking page lock, section), one prefetch restorer (tryLock), the
 * compressor (snapshot with the mincore check, shadow discard, Phase B MOVE,
 * post-MOVE), the reader, raw discards, optional libc discards (interposer:
 * detach under the lock, the syscall, refill = ZEROPAGE of the page, if it
 * is ACTIVE and MISSING, under the page lock in a section).
 *
 * Variant:
 *   "fixed"       the protocol above.
 *   "nofix"       master: no REMOVE events, no reader, no flags.
 *   "nozpend"     no zpend_: W2 (the reader sees an ACTIVE page, the
 *                 compressor MOVEs it out before the zap).
 *   "nogate"      the check is not protected by the gate (the reader's read
 *                 and flagging can fall between a check and its effect).
 *   "nopostmove"  the post-MOVE step ignores removed_.
 *   "noexit"      custody exits leave removed_ set (and set no zpend_): the
 *                 flag lands on the next custody and drops a later store.
 *   "blocksettle" the reader's settle waits for the page lock: a lock holder
 *                 retrying an EAGAIN for the next event deadlocks with it.
 *   "noeagain"    as fixed, but no ioctl ever fails with EAGAIN: passes, so
 *                 with the gate the EAGAIN is not needed for these
 *                 invariants (it only makes smash retry).
 *
 * Spec (ghost): `allowed` = the values a load may return now.
 *   store v:          allowed := {v}, plus 0 while a discard is in flight
 *   discard begins:   allowed := allowed + {0}
 *   discard returns:  remove every v <= the version at its begin
 * Loads and stores are atomic (a faulting access retries). A discard
 * linearizes anywhere in [call, return].
 *   NoStaleRead: no load returns a nonzero version stored before a
 *                returned discard began.
 *   NoLostWrite: every other load returns an allowed value.
 *   Deadlock freedom (TLC's check; only the final state stutters), which
 *   covers the gate: NoGateDeadlock.
 *)
EXTENDS Naturals, FiniteSets

CONSTANTS Variant, NA, NRaw, NLibc, MaxW, MaxR, MaxComp, MaxPf

\* CHECK-DEADLOCK
NONE == 99
Apps == 1..NA
Raw  == 1..NRaw
Libc == (NRaw + 1)..(NRaw + NLibc)
Ds   == Raw \cup Libc
PF == 10    \* lock holder ids
CP == 11
RD == 12
LH(d) == 20 + d

Events   == Variant # "nofix"
Gated    == Variant # "nogate"
UseZpend == Variant \notin {"nozpend", "nofix"}
PostMove == Variant # "nopostmove"
\* Custody ends without a settle (shadow discard, MOVE refused, libc detach):
\* removed_ is cleared; if the frame is still present (its zap may still
\* come), it becomes zpend_.
Handoff  == Variant \notin {"noexit", "nofix"}
TrySettle == Variant # "blocksettle"

VARIABLES
  st, present, frame, blob, scratch, removed, zpend,
  lock, mmc, gsh, gw,
  apc, adec,                  \* app threads
  ppc, pdec, npf,             \* prefetch
  cpc, cop, cdec, comps,      \* compressor
  rpc, rdec,                  \* reader
  dpc, ddec,                  \* discards
  ver, nr, allowed, dBegin, maxRet, badStale, badLost

pageV  == << st, present, frame, blob, scratch, removed, zpend >>
appV   == << apc, adec >>
pfV    == << ppc, pdec, npf >>
cV     == << cpc, cop, cdec, comps >>
rdV    == << rpc, rdec >>
dV     == << dpc, ddec >>
ghostV == << ver, nr, allowed, dBegin, maxRet, badStale, badLost >>
vars   == << pageV, lock, mmc, gsh, gw, appV, pfV, cV, rdV, dV, ghostV >>

Init ==
  /\ st = "ACTIVE" /\ present = TRUE /\ frame = 0 /\ blob = NONE /\ scratch = NONE
  /\ removed = FALSE /\ zpend = FALSE
  /\ lock = 0 /\ mmc = 0 /\ gsh = 0 /\ gw = FALSE
  /\ apc = [t \in Apps |-> "idle"] /\ adec = [t \in Apps |-> "none"]
  /\ ppc = "idle" /\ pdec = "none" /\ npf = 0
  /\ cpc = "idle" /\ cop = "none" /\ cdec = "none" /\ comps = 0
  /\ rpc = "idle" /\ rdec = "none"
  /\ dpc = [d \in Ds |-> "idle"] /\ ddec = [d \in Ds |-> "none"]
  /\ ver = 0 /\ nr = 0 /\ allowed = {0} /\ dBegin = [d \in Ds |-> 0]
  /\ maxRet = 0 /\ badStale = FALSE /\ badLost = FALSE

InFlight == {d \in Ds : dpc[d] \notin {"idle", "done"}}
Queued   == {d \in Ds : dpc[d] = "queued"}
\* smash holds the page's contents: a blob, or a reclaim in flight.
Custody  == st \in {"COMPRESSED", "SHADOW"} \/ cpc \in {"pcheck", "peff"}

\* ------------------------------------------------------------ the gate ---
CanEnter == ~Gated \/ ~gw
Enter    == IF Gated THEN gsh' = gsh + 1 ELSE UNCHANGED gsh
Leave    == IF Gated THEN gsh' = gsh - 1 ELSE UNCHANGED gsh

\* ------------------------------------------------------------ effects ----
\* Decisions that issue an ioctl with the ext page as dst (EAGAIN-able).
Ioctl(dec) == \/ dec \in {"copy", "back"}
              \/ dec \in {"zf", "snap", "snapz"} /\ ~present
EAgain(dec) == Variant # "noeagain" /\ mmc > 0 /\ Ioctl(dec)

ExitFlags(pres) ==
  /\ removed' = (removed /\ ~Handoff)
  /\ zpend'   = (zpend \/ (Handoff /\ UseZpend /\ removed /\ pres))

\* The page-variable update of a decision (page lock held).
Apply(dec) ==
  CASE dec = "copy" ->     \* UFFDIO_COPY of the blob
         /\ present' = TRUE /\ frame' = blob /\ blob' = NONE /\ st' = "ACTIVE"
         /\ UNCHANGED << scratch, removed, zpend >>
    [] dec = "zeroc" ->    \* discarded custody page: forget it, ACTIVE + MISSING
         /\ blob' = NONE /\ st' = "ACTIVE" /\ removed' = FALSE
         /\ UNCHANGED << present, frame, scratch, zpend >>
    [] dec = "zf" ->       \* missing fault: ZEROPAGE (a SHADOW loses its blob)
         /\ present' = TRUE /\ frame' = (IF present THEN frame ELSE 0)
         /\ blob' = (IF st = "SHADOW" THEN NONE ELSE blob)
         /\ st' = (IF st = "SHADOW" THEN "ACTIVE" ELSE st)
         /\ removed' = (removed /\ st = "COMPRESSED")
         /\ zpend' = FALSE /\ UNCHANGED scratch
    [] dec = "snap" ->     \* snapshot (a MISSING page: self-fault ZEROPAGE)
         /\ present' = TRUE /\ frame' = (IF present THEN frame ELSE 0)
         /\ blob' = (IF present THEN frame ELSE 0) /\ st' = "SHADOW"
         /\ UNCHANGED << scratch, removed, zpend >>
    [] dec = "snapz" ->    \* as snap, after mincore() == 0 cleared zpend_
         /\ present' = TRUE /\ frame' = 0 /\ blob' = 0 /\ st' = "SHADOW"
         /\ zpend' = FALSE /\ UNCHANGED << scratch, removed >>
    [] dec = "sdrop" ->    \* shadow discarded (write tracking, budget)
         /\ blob' = NONE /\ st' = "ACTIVE" /\ ExitFlags(present)
         /\ UNCHANGED << present, frame, scratch >>
    [] dec = "rsdrop" ->   \* reader settle of a SHADOW: MOVE the frame out, drop it
         /\ present' = FALSE /\ blob' = NONE /\ st' = "ACTIVE" /\ removed' = FALSE
         /\ UNCHANGED << frame, scratch, zpend >>
    [] dec = "pdrop" ->    \* post-MOVE, discarded: drop the frame, ACTIVE + MISSING
         /\ scratch' = NONE /\ blob' = NONE /\ st' = "ACTIVE" /\ removed' = FALSE
         /\ UNCHANGED << present, frame, zpend >>
    [] dec = "commit" ->
         /\ scratch' = NONE /\ st' = "COMPRESSED"
         /\ UNCHANGED << present, frame, blob, removed, zpend >>
    [] dec = "back" ->     \* verify mismatch: MOVE the frame back
         /\ present' = TRUE /\ frame' = scratch /\ scratch' = NONE
         /\ blob' = NONE /\ st' = "ACTIVE" /\ UNCHANGED << removed, zpend >>
    [] dec = "detach" ->   \* libc interposer, kPurge: drop the blob (resetExternalPageMeta)
         /\ blob' = NONE /\ st' = "ACTIVE" /\ removed' = FALSE
         /\ zpend' = (zpend \/ (Handoff /\ UseZpend /\ removed /\ present))
         /\ UNCHANGED << present, frame, scratch >>
    [] OTHER -> UNCHANGED pageV

\* Restore of a page by a fault (missing) or prefetch.
FaultDec == CASE ~present /\ st = "COMPRESSED" -> IF removed THEN "zeroc" ELSE "copy"
              [] ~present -> "zf"
              [] OTHER -> "none"
PfDec == IF ~present /\ st = "COMPRESSED"
           THEN (IF removed THEN "zeroc" ELSE "copy") ELSE "none"

\* ---------------------------------------------------------------- app ----
Load(t) ==
  /\ apc[t] = "idle" /\ present /\ nr < MaxR
  /\ nr' = nr + 1
  /\ badStale' = (badStale \/ (frame # 0 /\ frame <= maxRet))
  /\ badLost'  = (badLost \/ (frame \notin allowed /\ ~(frame # 0 /\ frame <= maxRet)))
  /\ UNCHANGED << pageV, lock, mmc, gsh, gw, appV, pfV, cV, rdV, dV,
                  ver, allowed, dBegin, maxRet >>

Store(t) ==
  /\ apc[t] = "idle" /\ present /\ ver < MaxW
  /\ frame' = ver + 1 /\ ver' = ver + 1
  /\ allowed' = {ver + 1} \cup (IF InFlight # {} THEN {0} ELSE {})
  /\ UNCHANGED << st, present, blob, scratch, removed, zpend, lock, mmc, gsh, gw,
                  appV, pfV, cV, rdV, dV, nr, dBegin, maxRet, badStale, badLost >>

Fault(t) ==
  /\ apc[t] = "idle" /\ ~present /\ (nr < MaxR \/ ver < MaxW)
  /\ apc' = [apc EXCEPT ![t] = "lock"]
  /\ UNCHANGED << pageV, lock, mmc, gsh, gw, adec, pfV, cV, rdV, dV, ghostV >>
ALock(t) ==
  /\ apc[t] = "lock" /\ lock = 0
  /\ lock' = t /\ apc' = [apc EXCEPT ![t] = "check"]
  /\ UNCHANGED << pageV, mmc, gsh, gw, adec, pfV, cV, rdV, dV, ghostV >>
ACheck(t) ==
  /\ apc[t] = "check" /\ CanEnter /\ Enter
  /\ adec' = [adec EXCEPT ![t] = FaultDec] /\ apc' = [apc EXCEPT ![t] = "eff"]
  /\ UNCHANGED << pageV, lock, mmc, gw, pfV, cV, rdV, dV, ghostV >>
AEff(t) ==
  /\ apc[t] = "eff" /\ Leave
  /\ IF EAgain(adec[t])
       THEN /\ apc' = [apc EXCEPT ![t] = "retry"] /\ UNCHANGED << pageV, lock >>
       ELSE /\ Apply(adec[t]) /\ lock' = 0 /\ apc' = [apc EXCEPT ![t] = "idle"]
  /\ UNCHANGED << mmc, gw, adec, pfV, cV, rdV, dV, ghostV >>
ARetry(t) ==
  /\ apc[t] = "retry" /\ mmc = 0 /\ apc' = [apc EXCEPT ![t] = "check"]
  /\ UNCHANGED << pageV, lock, mmc, gsh, gw, adec, pfV, cV, rdV, dV, ghostV >>

\* ----------------------------------------------------------- prefetch ----
PTry ==
  /\ ppc = "idle" /\ npf < MaxPf /\ lock = 0 /\ st = "COMPRESSED"
  /\ lock' = PF /\ npf' = npf + 1 /\ ppc' = "check"
  /\ UNCHANGED << pageV, mmc, gsh, gw, appV, pdec, cV, rdV, dV, ghostV >>
PCheck ==
  /\ ppc = "check" /\ CanEnter /\ Enter /\ pdec' = PfDec /\ ppc' = "eff"
  /\ UNCHANGED << pageV, lock, mmc, gw, appV, npf, cV, rdV, dV, ghostV >>
PEff ==
  /\ ppc = "eff" /\ Leave
  /\ IF EAgain(pdec)
       THEN /\ ppc' = "retry" /\ UNCHANGED << pageV, lock >>
       ELSE /\ Apply(pdec) /\ lock' = 0 /\ ppc' = "idle"
  /\ UNCHANGED << mmc, gw, appV, pdec, npf, cV, rdV, dV, ghostV >>
PRetry ==
  /\ ppc = "retry" /\ mmc = 0 /\ ppc' = "check"
  /\ UNCHANGED << pageV, lock, mmc, gsh, gw, appV, pdec, npf, cV, rdV, dV, ghostV >>

\* --------------------------------------------------------- compressor ----
CTry(op) ==
  /\ cpc = "idle" /\ lock = 0
  /\ \/ op = "snap" /\ st = "ACTIVE" /\ comps < MaxComp
     \/ op \in {"drop", "move"} /\ st = "SHADOW"
  /\ lock' = CP /\ cpc' = "check" /\ cop' = op
  /\ comps' = (IF op = "snap" THEN comps + 1 ELSE comps)
  /\ UNCHANGED << pageV, mmc, gsh, gw, appV, pfV, cdec, rdV, dV, ghostV >>
CCheck ==
  /\ cpc = "check" /\ CanEnter /\ Enter
  \* snapshot: zpend_ and mincore() says resident -> skip; not resident ->
  \* the observation clears zpend_ in this section ("snapz").
  /\ cdec' = CASE cop = "snap" -> (IF UseZpend /\ zpend
                                     THEN (IF present THEN "none" ELSE "snapz")
                                     ELSE "snap")
               [] cop = "drop" -> "sdrop"
               [] OTHER -> IF UseZpend /\ zpend THEN "none" ELSE "move"
  /\ cpc' = "eff"
  /\ UNCHANGED << pageV, lock, mmc, gw, appV, pfV, cop, comps, rdV, dV, ghostV >>
CEff ==
  /\ cpc = "eff" /\ Leave
  /\ IF EAgain(cdec)
       THEN /\ cpc' = "retry" /\ UNCHANGED << pageV, lock >>
       ELSE IF cdec = "move"
         THEN IF present
                THEN /\ scratch' = frame /\ present' = FALSE /\ cpc' = "pcheck"
                     /\ UNCHANGED << st, frame, blob, removed, zpend, lock >>
                ELSE /\ blob' = NONE /\ st' = "ACTIVE" /\ lock' = 0 /\ cpc' = "idle"
                     /\ ExitFlags(FALSE) /\ UNCHANGED << present, frame, scratch >>  \* ENOENT
         ELSE /\ Apply(cdec) /\ lock' = 0 /\ cpc' = "idle"
  /\ UNCHANGED << mmc, gw, appV, pfV, cop, cdec, comps, rdV, dV, ghostV >>
CRetry ==
  /\ cpc \in {"retry", "pretry"} /\ mmc = 0
  /\ cpc' = IF cpc = "retry" THEN "check" ELSE "pcheck"
  /\ UNCHANGED << pageV, lock, mmc, gsh, gw, appV, pfV, cop, cdec, comps, rdV, dV, ghostV >>
CPCheck ==
  /\ cpc = "pcheck" /\ CanEnter /\ Enter
  /\ cdec' = IF PostMove /\ removed THEN "pdrop"
             ELSE IF scratch = blob THEN "commit" ELSE "back"
  /\ cpc' = "peff"
  /\ UNCHANGED << pageV, lock, mmc, gw, appV, pfV, cop, comps, rdV, dV, ghostV >>
CPEff ==
  /\ cpc = "peff" /\ Leave
  /\ IF EAgain(cdec)
       THEN /\ cpc' = "pretry" /\ UNCHANGED << pageV, lock >>
       ELSE /\ Apply(cdec) /\ lock' = 0 /\ cpc' = "idle"
  /\ UNCHANGED << mmc, gw, appV, pfV, cop, cdec, comps, rdV, dV, ghostV >>

\* ------------------------------------------------------------- reader ----
RWant ==
  /\ Events /\ rpc = "idle" /\ Queued # {}
  /\ gw' = Gated /\ rpc' = "want"
  /\ UNCHANGED << pageV, lock, mmc, gsh, appV, pfV, cV, rdec, dV, ghostV >>
\* Gate exclusive: read() every queued event (each madvise is released),
\* flag the page, release the gate.
RRead ==
  /\ rpc = "want" /\ (~Gated \/ gsh = 0)
  /\ dpc' = [d \in Ds |-> IF dpc[d] = "queued" THEN "released" ELSE dpc[d]]
  /\ removed' = (removed \/ Custody)
  /\ zpend' = (zpend \/ UseZpend)          \* every page in the range
  /\ gw' = FALSE
  /\ rpc' = IF removed \/ Custody THEN "slock" ELSE "idle"
  /\ UNCHANGED << st, present, frame, blob, scratch, lock, mmc, gsh, appV, pfV,
                  cV, rdec, ddec, ghostV >>
RLock ==
  /\ rpc = "slock" /\ lock = 0 /\ lock' = RD /\ rpc' = "scheck"
  /\ UNCHANGED << pageV, mmc, gsh, gw, appV, pfV, cV, rdec, dV, ghostV >>
\* The settle takes the page lock with tryLock and skips a busy page
\* (every restore checks removed_ anyway), so the reader never waits for a
\* page lock whose holder may be waiting (EAGAIN) for the next event.
RSkip ==
  /\ TrySettle /\ rpc = "slock" /\ lock # 0 /\ rpc' = "idle"
  /\ UNCHANGED << pageV, lock, mmc, gsh, gw, appV, pfV, cV, rdec, dV, ghostV >>
RSCheck ==
  /\ rpc = "scheck" /\ CanEnter /\ Enter
  /\ rdec' = CASE removed /\ st = "COMPRESSED" -> "zeroc"
               [] removed /\ st = "SHADOW" -> "rsdrop"
               [] OTHER -> "none"
  /\ rpc' = "seff"
  /\ UNCHANGED << pageV, lock, mmc, gw, appV, pfV, cV, dV, ghostV >>
RSEff ==
  /\ rpc = "seff" /\ Leave /\ Apply(rdec) /\ lock' = 0 /\ rpc' = "idle"
  /\ UNCHANGED << mmc, gw, appV, pfV, cV, rdec, dV, ghostV >>

\* ----------------------------------------------------------- discards ----
DBegin(d) ==
  /\ dpc[d] = "idle"
  /\ dBegin' = [dBegin EXCEPT ![d] = ver] /\ allowed' = allowed \cup {0}
  /\ IF d \in Libc
       THEN /\ dpc' = [dpc EXCEPT ![d] = "dlock"] /\ UNCHANGED mmc
       ELSE IF Events
         THEN /\ dpc' = [dpc EXCEPT ![d] = "queued"] /\ mmc' = mmc + 1   \* (a)
         ELSE /\ dpc' = [dpc EXCEPT ![d] = "woke"] /\ UNCHANGED mmc
  /\ UNCHANGED << pageV, lock, gsh, gw, appV, pfV, cV, rdV, ddec,
                  ver, nr, maxRet, badStale, badLost >>
\* libc interposer: detachExternalPage(kPurge) under the page lock (a
\* custody transition: in a section), then the syscall.
LDetach(d) ==
  /\ dpc[d] = "dlock" /\ lock = 0 /\ CanEnter
  /\ Apply("detach")
  /\ IF Events THEN /\ dpc' = [dpc EXCEPT ![d] = "queued"] /\ mmc' = mmc + 1
               ELSE /\ dpc' = [dpc EXCEPT ![d] = "woke"] /\ UNCHANGED mmc
  /\ UNCHANGED << lock, gsh, gw, appV, pfV, cV, rdV, ddec, ghostV >>
DWake(d) ==                                                     \* (c)
  /\ dpc[d] = "released" /\ mmc' = mmc - 1 /\ dpc' = [dpc EXCEPT ![d] = "woke"]
  /\ UNCHANGED << pageV, lock, gsh, gw, appV, pfV, cV, rdV, ddec, ghostV >>
DZap(d) ==                                                      \* (d)
  /\ dpc[d] = "woke" /\ present' = FALSE
  /\ dpc' = [dpc EXCEPT ![d] = IF d \in Libc THEN "rlock" ELSE "ret"]
  /\ UNCHANGED << st, frame, blob, scratch, removed, zpend, lock, mmc, gsh, gw,
                  appV, pfV, cV, rdV, ddec, ghostV >>
\* refillExternalRange: ZEROPAGE the MISSING page (page lock, section).
RfLock(d) ==
  /\ dpc[d] = "rlock" /\ lock = 0 /\ lock' = LH(d)
  /\ dpc' = [dpc EXCEPT ![d] = "rcheck"]
  /\ UNCHANGED << pageV, mmc, gsh, gw, appV, pfV, cV, rdV, ddec, ghostV >>
RfCheck(d) ==
  /\ dpc[d] = "rcheck" /\ CanEnter /\ Enter
  /\ ddec' = [ddec EXCEPT ![d] = IF ~present /\ st = "ACTIVE" THEN "zf" ELSE "none"]
  /\ dpc' = [dpc EXCEPT ![d] = "reff"]
  /\ UNCHANGED << pageV, lock, mmc, gw, appV, pfV, cV, rdV, ghostV >>
RfEff(d) ==
  /\ dpc[d] = "reff" /\ Leave
  /\ IF EAgain(ddec[d])
       THEN /\ dpc' = [dpc EXCEPT ![d] = "rretry"] /\ UNCHANGED << pageV, lock >>
       ELSE /\ Apply(ddec[d]) /\ lock' = 0 /\ dpc' = [dpc EXCEPT ![d] = "ret"]
  /\ UNCHANGED << mmc, gw, appV, pfV, cV, rdV, ddec, ghostV >>
RfRetry(d) ==
  /\ dpc[d] = "rretry" /\ mmc = 0 /\ dpc' = [dpc EXCEPT ![d] = "rcheck"]
  /\ UNCHANGED << pageV, lock, mmc, gsh, gw, appV, pfV, cV, rdV, ddec, ghostV >>
DRet(d) ==                                                      \* (e)
  /\ dpc[d] = "ret"
  /\ allowed' = {x \in allowed : x = 0 \/ x > dBegin[d]}
  /\ maxRet' = IF dBegin[d] > maxRet THEN dBegin[d] ELSE maxRet
  /\ dpc' = [dpc EXCEPT ![d] = "done"]
  /\ UNCHANGED << pageV, lock, mmc, gsh, gw, appV, pfV, cV, rdV, ddec,
                  ver, nr, dBegin, badStale, badLost >>

\* ---------------------------------------------------------------------------
Final == /\ \A d \in Ds : dpc[d] = "done"
         /\ rpc = "idle" /\ cpc = "idle" /\ ppc = "idle"
         /\ \A t \in Apps : apc[t] = "idle"
Finished == Final /\ UNCHANGED vars

Next ==
  \/ \E t \in Apps : Load(t) \/ Store(t) \/ Fault(t) \/ ALock(t) \/ ACheck(t)
                     \/ AEff(t) \/ ARetry(t)
  \/ PTry \/ PCheck \/ PEff \/ PRetry
  \/ \E op \in {"snap", "drop", "move"} : CTry(op)
  \/ CCheck \/ CEff \/ CRetry \/ CPCheck \/ CPEff
  \/ RWant \/ RRead \/ RLock \/ RSkip \/ RSCheck \/ RSEff
  \/ \E d \in Ds : DBegin(d) \/ LDetach(d) \/ DWake(d) \/ DZap(d) \/ RfLock(d)
                   \/ RfCheck(d) \/ RfEff(d) \/ RfRetry(d) \/ DRet(d)
  \/ Finished

Spec == Init /\ [][Next]_vars

NoStaleRead == ~badStale
NoLostWrite == ~badLost
\* The gate: never a shared holder while the reader reads (checked in the
\* gated variants; a reader waiting on it forever is a TLC deadlock).
GateOK == gsh >= 0
=============================================================================
