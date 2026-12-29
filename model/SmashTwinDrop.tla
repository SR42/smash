---------------------------- MODULE SmashTwinDrop ----------------------------
(*
 * SmashTwinDrop -- how smash frees the frames its reclaim of an external uffd
 * page left in the twin scratch, and what each way costs or breaks.
 * Companion: SmashTwinDrop.lean. Builds on SmashRawDiscard (gate, removed_),
 * SmashRawRemap (twin scratch on ext_uffd_, re-key) and SmashGateRetry
 * (EAGAIN: leave the section and retry).
 *
 * Kernel (Linux 6.12). ext_uffd_ has EVENT_REMOVE, REMAP and UNMAP. A
 * madvise(DONTNEED) of a range registered on it (smash's own twin drop, or
 * an app's raw discard) queues a REMOVE event, mmap_changing++ (every COPY /
 * ZEROPAGE / MOVE on ext_uffd_ fails EAGAIN), and blocks until a read();
 * then mmap_changing--, the range is zapped, the madvise returns. The same
 * madvise of an UNREGISTERED range queues nothing. MOVE needs its
 * destination registered on the issuing uffd (else EINVAL). A raw mremap
 * A -> B queues REMAP the same way; a foreign mapping may then appear at A.
 *
 * smash. One ext page. The compressor (page lock held): snapshot (blob),
 * MOVE the frame out into the twin (gated section, address from the index,
 * EAGAIN -> leave and retry, removed_ -> refused), verify (twin = blob:
 * COMPRESSED, else MOVE back, gated, EAGAIN -> retry), unlock, then free the
 * twin's frame. The reader: gate exclusive from before read() until the
 * events are processed (REMOVE of a page smash holds: removed_; REMAP:
 * re-key). The app: loads / stores while present; a fault on the MISSING
 * page restores it (gated: removed_ -> zero, else COPY, EAGAIN -> retry).
 * One raw DONTNEED of the page while compressed (NDisc), one raw mremap
 * (Remap). The zpend_ window (a discard of a page smash does not hold yet)
 * is SmashRawDiscard's and unchanged here: the discard starts only while the
 * page is compressed.
 *
 * Variant (how the twin's frame is freed):
 *   "event"      master: madvise of the registered twin: a REMOVE event;
 *                the compressor waits for the reader, and ext ioctls fail
 *                EAGAIN meanwhile.
 *   "unreg"      the fix: UNREGISTER the twin range, madvise (no event),
 *                REGISTER it again. With RegFail the REGISTER may fail: the
 *                next MOVE into the twin gets EINVAL, registers it once
 *                (may fail again) and retries, else the shadow is discarded.
 *   "scratch"    unreg, but a MOVE that finds the twin unregistered goes to
 *                the plain scratch on the event-less uffd_ instead
 *                (BUGGY: no EAGAIN during the mremap: the MOVE at the stale
 *                address takes the foreign frame; SmashRawRemap's
 *                scratchmove).
 *   "async"      the frames of a batch are freed by another thread whenever
 *                it gets to them ("drop in large batches" / "recycle the
 *                frames" done out of line) (BUGGY: a frame the verify must
 *                MOVE back is freed first: a write is lost).
 *   "readerskip" event, but the reader, told a twin drop is in flight,
 *                read()s without the gate ("discard twin events cheaply")
 *                (BUGGY: an app's REMOVE read in the same read() is flagged
 *                too late; a restore copies the pre-discard blob).
 *
 * Properties:
 *   NoLostData     a load returns an allowed value (the last store; 0 across
 *                  and after the discard, as in SmashRawDiscard).
 *   NoForeignTheft a MOVE out never takes another mapping's frame.
 *   NoAbort        a MOVE back never fails for good.
 *   NoSelfStall    no app restore meets EAGAIN while every unread event is
 *                  smash's own twin drop (the cost this change removes;
 *                  master violates it).
 *   Deadlock freedom (TLC; only the final state stutters).
 *)
EXTENDS Naturals, Sequences

CONSTANTS Variant, NDisc, Remap, RegFail, MaxW, MaxComp

\* CHECK-DEADLOCK
NONE == 99
FV == 77
AP == 1
CP == 2

Unreg == Variant \in {"unreg", "scratch"}

VARIABLES
  present, frame, st, blob, removed, twin, treg,
  kaddr, addr, fframe, ftheft,
  lock, mmc, gsh, gw, gx, queue, skipf,
  apc, cpc, caddr, rereg, pend, xpc, rpc, rbuf, dpc, mpc,
  ver, allowed, dBegin, comps, badLoad, aborted, selfStall

pgV  == << present, frame, st, blob, removed, twin, treg >>
kmV  == << kaddr, addr, fframe, ftheft >>
syV  == << lock, mmc, gsh, gw, gx, queue, skipf >>
apV  == << apc >>
cV   == << cpc, caddr, rereg, pend, xpc >>
rV   == << rpc, rbuf >>
kV   == << dpc, mpc >>
ghV  == << ver, allowed, dBegin, comps, badLoad, aborted, selfStall >>
vars == << pgV, kmV, syV, apV, cV, rV, kV, ghV >>

Init ==
  /\ present = TRUE /\ frame = 0 /\ st = "ACTIVE" /\ blob = NONE /\ removed = FALSE
  /\ twin = NONE /\ treg = TRUE
  /\ kaddr = "A" /\ addr = "A" /\ fframe = NONE /\ ftheft = FALSE
  /\ lock = 0 /\ mmc = 0 /\ gsh = 0 /\ gw = FALSE /\ gx = FALSE /\ queue = << >> /\ skipf = FALSE
  /\ apc = "idle" /\ cpc = "idle" /\ caddr = "A" /\ rereg = FALSE /\ pend = FALSE /\ xpc = "idle"
  /\ rpc = "idle" /\ rbuf = << >>
  /\ dpc = IF NDisc > 0 THEN "idle" ELSE "done"
  /\ mpc = IF Remap THEN "idle" ELSE "done"
  /\ ver = 0 /\ allowed = {0} /\ dBegin = 0 /\ comps = 0
  /\ badLoad = FALSE /\ aborted = FALSE /\ selfStall = FALSE

CanEnter == ~gw /\ ~gx
DInFlight == dpc \notin {"idle", "done"}
\* Every unread event is smash's own twin drop.
TwinEv == cpc \in {"dwait", "dreleased"}
DiscEv == dpc \in {"queued", "released"}
MoveEv == mpc \in {"queued", "released"}
OnlyTwin == TwinEv /\ ~DiscEv /\ ~MoveEv

\* ------------------------------------------------------------------ app --
Load ==
  /\ apc = "idle" /\ present
  /\ badLoad' = (badLoad \/ frame \notin allowed)
  /\ UNCHANGED << pgV, kmV, syV, apV, cV, rV, kV, ver, allowed, dBegin, comps, aborted, selfStall >>
Store ==
  /\ apc = "idle" /\ present /\ ver < MaxW
  /\ frame' = ver + 1 /\ ver' = ver + 1
  /\ allowed' = {ver + 1} \cup (IF DInFlight THEN {0} ELSE {})
  /\ UNCHANGED << present, st, blob, removed, twin, treg, kmV, syV, apV, cV, rV, kV,
                  dBegin, comps, badLoad, aborted, selfStall >>
\* A fault on the MISSING page (tracked at its address: the stray path of
\* SmashRawRemap is not modelled; the fault waits for the re-key).
Fault ==
  /\ apc = "idle" /\ ~present /\ addr = kaddr /\ lock = 0
  /\ lock' = AP /\ apc' = "check"
  /\ UNCHANGED << pgV, kmV, mmc, gsh, gw, gx, queue, skipf, cV, rV, kV, ghV >>
ACheck ==
  /\ apc = "check" /\ CanEnter /\ gsh' = gsh + 1 /\ apc' = "eff"
  /\ UNCHANGED << pgV, kmV, lock, mmc, gw, gx, queue, skipf, cV, rV, kV, ghV >>
AEff ==
  /\ apc = "eff" /\ gsh' = gsh - 1
  /\ IF removed /\ st = "COMPRESSED"
       THEN \* discarded: the zero page (ZEROPAGE; EAGAIN leaves it MISSING)
            /\ st' = "ACTIVE" /\ blob' = NONE /\ removed' = FALSE
            /\ present' = (mmc = 0) /\ frame' = 0
            /\ lock' = 0 /\ apc' = "idle"
            /\ UNCHANGED << twin, treg, selfStall >>
       ELSE IF mmc > 0
         THEN /\ apc' = "retry" /\ selfStall' = (selfStall \/ OnlyTwin)
              /\ UNCHANGED << present, frame, st, blob, removed, twin, treg, lock >>
         ELSE /\ present' = TRUE
              /\ frame' = (IF st = "COMPRESSED" THEN blob ELSE 0)
              /\ st' = "ACTIVE" /\ blob' = NONE
              /\ lock' = 0 /\ apc' = "idle"
              /\ UNCHANGED << removed, twin, treg, selfStall >>
  /\ UNCHANGED << kmV, mmc, gw, gx, queue, skipf, cV, rV, kV, ver, allowed, dBegin, comps, badLoad, aborted >>
ARetry ==
  /\ apc = "retry" /\ mmc = 0 /\ apc' = "check"
  /\ UNCHANGED << pgV, kmV, syV, cV, rV, kV, ghV >>

\* ----------------------------------------------------------- compressor --
\* Snapshot (page lock; no discard in flight: see the header).
CSnap ==
  /\ cpc = "idle" /\ lock = 0 /\ st = "ACTIVE" /\ present /\ addr = kaddr
  /\ comps < MaxComp /\ ~DInFlight /\ twin = NONE /\ ~pend
  /\ blob' = frame /\ st' = "SHADOW" /\ comps' = comps + 1
  /\ lock' = CP /\ cpc' = "move" /\ rereg' = FALSE
  /\ UNCHANGED << present, frame, removed, twin, treg, kmV, mmc, gsh, gw, gx, queue, skipf,
                  apV, caddr, pend, xpc, rV, kV, ver, allowed, dBegin, badLoad, aborted, selfStall >>
CMoveEnter ==
  /\ cpc = "move" /\ CanEnter /\ gsh' = gsh + 1 /\ caddr' = addr /\ cpc' = "moveff"
  /\ UNCHANGED << pgV, kmV, lock, mmc, gw, gx, queue, skipf, apV, rereg, pend, xpc, rV, kV, ghV >>
\* Shadow discarded: the page stays live (present, ACTIVE).
Refuse == /\ st' = "ACTIVE" /\ blob' = NONE /\ removed' = FALSE /\ lock' = 0 /\ cpc' = "idle"
Here(x) == x = kaddr
Foreign(x) == x = "A" /\ kaddr # "A" /\ fframe # NONE
\* The MOVE out at caddr into the twin (ext_uffd_) or, for "scratch" with
\* the twin unregistered, into the plain scratch on uffd_ (no EAGAIN).
CMoveEff ==
  /\ cpc = "moveff" /\ gsh' = gsh - 1
  /\ LET plain == Variant = "scratch" /\ ~treg
     IN CASE removed ->
              /\ Refuse /\ UNCHANGED << present, frame, twin, treg, fframe, ftheft, rereg, pend >>
          [] ~plain /\ mmc > 0 ->
              /\ cpc' = "mretry" /\ UNCHANGED << present, frame, st, blob, removed, twin, treg, lock, fframe, ftheft, rereg, pend >>
          [] ~plain /\ ~treg /\ Unreg /\ ~rereg ->
              /\ cpc' = "rereg" /\ UNCHANGED << present, frame, st, blob, removed, twin, treg, lock, fframe, ftheft, rereg, pend >>
          [] ~plain /\ ~treg ->
              /\ Refuse /\ UNCHANGED << present, frame, twin, treg, fframe, ftheft, rereg, pend >>
          [] Here(caddr) /\ present ->
              /\ twin' = frame /\ present' = FALSE /\ cpc' = "verify"
              /\ pend' = (Variant = "async")
              /\ UNCHANGED << frame, st, blob, removed, treg, lock, fframe, ftheft, rereg >>
          [] Foreign(caddr) ->
              /\ twin' = fframe /\ fframe' = NONE /\ ftheft' = TRUE /\ cpc' = "verify"
              /\ pend' = (Variant = "async")
              /\ UNCHANGED << present, frame, st, blob, removed, treg, lock, rereg >>
          [] OTHER ->
              /\ Refuse /\ UNCHANGED << present, frame, twin, treg, fframe, ftheft, rereg, pend >>
  /\ UNCHANGED << kaddr, addr, mmc, gw, gx, queue, skipf, apV, caddr, xpc, rV, kV, ghV >>
CMoveRetry ==
  /\ cpc = "mretry" /\ mmc = 0 /\ cpc' = "move"
  /\ UNCHANGED << pgV, kmV, syV, apV, caddr, rereg, pend, xpc, rV, kV, ghV >>
\* EINVAL (twin unregistered): REGISTER it outside the section, once.
CReReg ==
  /\ cpc = "rereg" /\ rereg' = TRUE /\ cpc' = "move"
  /\ treg' \in (IF RegFail THEN {TRUE, FALSE} ELSE {TRUE})
  /\ UNCHANGED << present, frame, st, blob, removed, twin, kmV, syV, apV, caddr, pend, xpc, rV, kV, ghV >>
\* Verify, page lock held: commit, or MOVE back.
CVerify ==
  /\ cpc = "verify"
  /\ IF twin = blob
       THEN /\ st' = "COMPRESSED" /\ lock' = 0 /\ cpc' = "drop"
       ELSE /\ cpc' = "back" /\ UNCHANGED << st, lock >>
  /\ UNCHANGED << present, frame, blob, removed, twin, treg, kmV, mmc, gsh, gw, gx, queue, skipf,
                  apV, caddr, rereg, pend, xpc, rV, kV, ghV >>
CBackEnter ==
  /\ cpc = "back" /\ CanEnter /\ gsh' = gsh + 1 /\ caddr' = addr /\ cpc' = "backeff"
  /\ UNCHANGED << pgV, kmV, lock, mmc, gw, gx, queue, skipf, apV, rereg, pend, xpc, rV, kV, ghV >>
\* MOVE back (EAGAIN: retry). removed_: drop the frame (the page reads
\* zero). The frame already freed (async): MOVE fails, the fallback copies
\* what the twin now holds (zero) into the page.
CBackEff ==
  /\ cpc = "backeff" /\ gsh' = gsh - 1
  /\ CASE mmc > 0 ->
          /\ cpc' = "bretry" /\ UNCHANGED << present, frame, st, blob, removed, twin, lock, aborted >>
       [] removed ->
          /\ st' = "ACTIVE" /\ blob' = NONE /\ removed' = FALSE /\ lock' = 0 /\ cpc' = "drop"
          /\ UNCHANGED << present, frame, twin, aborted >>
       [] ~Here(caddr) ->
          /\ aborted' = TRUE /\ cpc' = "aborted"
          /\ UNCHANGED << present, frame, st, blob, removed, twin, lock >>
       [] OTHER ->
          /\ present' = TRUE /\ frame' = (IF twin = NONE THEN 0 ELSE twin) /\ twin' = NONE
          /\ st' = "ACTIVE" /\ blob' = NONE /\ lock' = 0 /\ cpc' = "drop"
          /\ UNCHANGED << removed, aborted >>
  /\ UNCHANGED << treg, kmV, mmc, gw, gx, queue, skipf, apV, caddr, rereg, pend, xpc, rV, kV,
                  ver, allowed, dBegin, comps, badLoad, selfStall >>
CBackRetry ==
  /\ cpc = "bretry" /\ mmc = 0 /\ cpc' = "back"
  /\ UNCHANGED << pgV, kmV, syV, apV, caddr, rereg, pend, xpc, rV, kV, ghV >>
\* Free the twin's frame (page lock released).
CDrop ==
  /\ cpc = "drop"
  /\ CASE Variant = "async" ->
          /\ cpc' = "idle" /\ UNCHANGED << twin, treg, mmc, queue, skipf >>
       [] Unreg ->
          /\ treg' = FALSE /\ twin' = NONE /\ cpc' = "rereg2"
          /\ UNCHANGED << mmc, queue, skipf >>
       [] OTHER ->     \* event, readerskip: madvise of the registered twin
          /\ mmc' = mmc + 1 /\ queue' = Append(queue, "twin") /\ cpc' = "dwait"
          /\ skipf' = (Variant = "readerskip") /\ UNCHANGED << twin, treg >>
  /\ UNCHANGED << present, frame, st, blob, removed, kmV, lock, gsh, gw, gx, apV, caddr, rereg, pend, xpc, rV, kV, ghV >>
CReg2 ==
  /\ cpc = "rereg2" /\ cpc' = "idle"
  /\ treg' \in (IF RegFail THEN {TRUE, FALSE} ELSE {TRUE})
  /\ UNCHANGED << present, frame, st, blob, removed, twin, kmV, syV, apV, caddr, rereg, pend, xpc, rV, kV, ghV >>
\* The madvise returns after the read: mmap_changing--, the frame is freed.
CDropWake ==
  /\ cpc = "dreleased" /\ mmc' = mmc - 1 /\ twin' = NONE /\ cpc' = "idle" /\ skipf' = FALSE
  /\ UNCHANGED << present, frame, st, blob, removed, treg, kmV, lock, gsh, gw, gx, queue, apV, caddr, rereg, pend, xpc, rV, kV, ghV >>
\* async: another thread frees the batch's frames, whenever.
XDrop ==
  /\ pend /\ pend' = FALSE /\ twin' = NONE
  /\ UNCHANGED << present, frame, st, blob, removed, treg, kmV, syV, apV, cpc, caddr, rereg, xpc, rV, kV, ghV >>

\* --------------------------------------------------------------- reader --
RWant ==
  /\ rpc = "idle" /\ queue # << >>
  /\ IF Variant = "readerskip" /\ skipf
       THEN /\ rpc' = "skipread" /\ UNCHANGED gw
       ELSE /\ rpc' = "want" /\ gw' = TRUE
  /\ UNCHANGED << pgV, kmV, lock, mmc, gsh, gx, queue, skipf, apV, cV, rbuf, kV, ghV >>
Release(q) ==
  /\ dpc' = IF dpc = "queued" THEN "released" ELSE dpc
  /\ mpc' = IF mpc = "queued" THEN "released" ELSE mpc
  /\ cpc' = IF cpc = "dwait" THEN "dreleased" ELSE cpc
RRead ==
  /\ \/ rpc = "want" /\ gsh = 0 /\ gx' = TRUE /\ gw' = FALSE
     \/ rpc = "skipread" /\ UNCHANGED << gx, gw >>   \* no gate
  /\ rbuf' = queue /\ queue' = << >> /\ Release(queue) /\ rpc' = "proc"
  /\ UNCHANGED << pgV, kmV, lock, mmc, gsh, skipf, apV, caddr, rereg, pend, xpc, ghV >>
Proc(ev, s) ==   \* s = << addr, removed >>
  IF ev = "remap" THEN << "B", s[2] >>
  ELSE IF ev = "app" THEN << s[1], s[2] \/ st # "ACTIVE" >>
  ELSE s
RECURSIVE Fold(_, _)
Fold(q, s) == IF q = << >> THEN s ELSE Fold(Tail(q), Proc(Head(q), s))
RProc ==
  /\ rpc = "proc"
  /\ LET r == Fold(rbuf, << addr, removed >>) IN addr' = r[1] /\ removed' = r[2]
  /\ gx' = FALSE /\ rbuf' = << >> /\ rpc' = "idle"
  /\ UNCHANGED << present, frame, st, blob, twin, treg, kaddr, fframe, ftheft, lock, mmc, gsh, gw,
                  queue, skipf, apV, cV, kV, ghV >>

\* --------------------------------------------------------------- kernel --
\* The app's raw DONTNEED of the page while smash holds it compressed.
DBegin ==
  /\ dpc = "idle" /\ st = "COMPRESSED" /\ ~present /\ addr = kaddr
  /\ mmc' = mmc + 1 /\ queue' = Append(queue, "app") /\ dpc' = "queued"
  /\ dBegin' = ver /\ allowed' = allowed \cup {0}
  /\ UNCHANGED << pgV, kmV, lock, gsh, gw, gx, skipf, apV, cV, rV, mpc, ver, comps, badLoad, aborted, selfStall >>
DWake ==
  /\ dpc = "released" /\ mmc' = mmc - 1 /\ dpc' = "zap"
  /\ UNCHANGED << pgV, kmV, lock, gsh, gw, gx, queue, skipf, apV, cV, rV, mpc, ghV >>
DZap ==
  /\ dpc = "zap" /\ present' = FALSE /\ dpc' = "ret"
  /\ UNCHANGED << frame, st, blob, removed, twin, treg, kmV, syV, apV, cV, rV, mpc, ghV >>
DRet ==
  /\ dpc = "ret" /\ dpc' = "done"
  /\ allowed' = {x \in allowed : x = 0 \/ x > dBegin}
  /\ UNCHANGED << pgV, kmV, syV, apV, cV, rV, mpc, ver, dBegin, comps, badLoad, aborted, selfStall >>
\* A raw mremap A -> B; a foreign mapping may appear at A afterwards.
MMove ==
  /\ mpc = "idle" /\ kaddr' = "B" /\ mmc' = mmc + 1 /\ queue' = Append(queue, "remap") /\ mpc' = "queued"
  /\ UNCHANGED << pgV, addr, fframe, ftheft, lock, gsh, gw, gx, skipf, apV, cV, rV, dpc, ghV >>
MWake ==
  /\ mpc = "released" /\ mmc' = mmc - 1 /\ mpc' = "done"
  /\ UNCHANGED << pgV, kmV, lock, gsh, gw, gx, queue, skipf, apV, cV, rV, dpc, ghV >>
FMap ==
  /\ kaddr # "A" /\ fframe = NONE /\ ~ftheft /\ fframe' = FV
  /\ UNCHANGED << pgV, kaddr, addr, ftheft, syV, apV, cV, rV, kV, ghV >>

\* --------------------------------------------------------------------------
Final == /\ apc = "idle" /\ cpc \in {"idle", "aborted"} /\ rpc = "idle" /\ ~pend
         /\ dpc \in {"idle", "done"} /\ mpc \in {"idle", "done"} /\ queue = << >>
Finished == Final /\ UNCHANGED vars

Next ==
  \/ Load \/ Store \/ Fault \/ ACheck \/ AEff \/ ARetry
  \/ CSnap \/ CMoveEnter \/ CMoveEff \/ CMoveRetry \/ CReReg \/ CVerify
  \/ CBackEnter \/ CBackEff \/ CBackRetry \/ CDrop \/ CReg2 \/ CDropWake \/ XDrop
  \/ RWant \/ RRead \/ RProc
  \/ DBegin \/ DWake \/ DZap \/ DRet \/ MMove \/ MWake \/ FMap
  \/ Finished

Spec == Init /\ [][Next]_vars

NoLostData     == ~badLoad
NoForeignTheft == ~ftheft
NoAbort        == ~aborted
NoSelfStall    == ~selfStall
\* mmap_changing counts the blocked madvises / mremaps (sanity).
MmcOK == mmc = (IF TwinEv THEN 1 ELSE 0) + (IF DiscEv THEN 1 ELSE 0) + (IF MoveEv THEN 1 ELSE 0)
=============================================================================
