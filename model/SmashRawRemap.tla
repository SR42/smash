---------------------------- MODULE SmashRawRemap ----------------------------
(*
 * SmashRawRemap -- a raw mremap (an inline syscall the syscall() interposer
 * does not see) that moves a tracked external uffd VMA whose page smash may
 * hold in custody (COMPRESSED: MISSING + blob; SHADOW; a reclaim MOVEd out),
 * or a raw munmap of it (Unmap = TRUE). Companion: SmashRawRemap.lean.
 * Builds on SmashRawDiscard (gate, removed_ / zpend_).
 *
 * The bug (master): no uffd has UFFD_FEATURE_EVENT_REMAP, so the kernel drops
 * the moved VMA's uffd ctx: a MISSING page at the new address is a plain
 * anonymous none PTE and reads ZERO; smash still tracks the old address.
 *
 * The fix: ext_uffd_ gets UFFD_FEATURE_EVENT_REMAP (and _UNMAP: the same
 * shape, the reader drops the page's tracking). Kernel (one step, under
 * mmap_write_lock, so between smash's ioctls): mmap_changing++, the VMA moves
 * from A to B (PTEs move with it; a none PTE stays none), the registration
 * stays, REMAP{A,B} is queued; the mremap blocks until the reader read()s it,
 * then mmap_changing--, returns. Ext ioctls EAGAIN while mmap_changing > 0
 * (6.10+: the ioctl holds map_changing_lock across its mmap_changing check
 * and the operation, so it completes before the step or fails); an ioctl at
 * an unmapped address fails ENOENT. mremap / munmap drop mmap_write_lock
 * before waiting for the reader, so another thread may map at A meanwhile.
 *   reader   gate EXCLUSIVE and the tracking lock across read() and the
 *            processing; REMAP re-keys the page (index -> B); UNMAP drops
 *            its tracking (index -> no address); REMOVE (a DONTNEED at B)
 *            flags as in SmashRawDiscard. No page lock while exclusive.
 *   effects  every gated ext effect (COPY, ZEROPAGE, MOVE out, MOVE back,
 *            the mincore observation, the snapshot read) computes the
 *            address from the index INSIDE the shared section; an EAGAIN
 *            retry recomputes it. A stale address in a section implies
 *            mmap_changing > 0 (the reader cannot re-key while the section
 *            holds the gate), so the ext ioctl there fails EAGAIN.
 *   stray    a MISSING fault at an address smash does not track zero-fills
 *            only inside a shared section, after re-checking that the
 *            address is still untracked.
 *   wrapper  the libc mmap wrapper's registerRange (and detachRange) first
 *            waits for mmap_changing = 0 (an EAGAIN probe on ext_uffd_),
 *            then takes the tracking lock: it runs after the re-key.
 *
 * The page: kaddr (where the VMA is: "A", "B", or "none" after the munmap), reg (registered with the
 * ext ctx), present, frame; st "ACTIVE" | "SHADOW" | "COMPRESSED"; blob;
 * scratch (reclaim in flight); removed, zpend; addr (smash's index ->
 * address); lock; mmc; the gate gsh / gw / gx; queue (unread events).
 *
 * Actors (and a mapping at A after the move, raw or via the libc wrapper):
 * one app thread (load / store at kaddr; a MISSING fault: the
 * tracked path if kaddr = addr, else the stray path; unregistered: the
 * kernel's zero page), the compressor (snapshot through process_vm_readv
 * at its address, shadow discard, Phase B MOVE out in two hops, post-MOVE
 * verify / commit / MOVE back / drop), the reader, the mremap A -> B (or the
 * munmap of A), optionally one raw DONTNEED at B, the wrapper (tlock,
 * wpc). A mapping at A (fframe) holds a foreign frame; ftheft: it was
 * MOVEd out.
 *
 * Variant:
 *   "fixed"        the protocol above, plus: snapshot via process_vm_readv
 *                  (EFAULT -> skip), kept across EAGAIN and checked by the
 *                  reclaim verify; MOVE out in two hops (page -> ext twin on
 *                  ext_uffd_, EAGAIN-able; twin -> scratch on uffd_); a hop-2
 *                  failure moves the twin back, and on EAGAIN leaves the
 *                  section and takes the gated MOVE-back path; the reader
 *                  holds the tracking lock from read() to the re-key; the
 *                  libc mmap wrapper waits for mmap_changing = 0 before
 *                  registerRange.
 *   "noremap"      master: no REMAP event, the ctx is dropped at the move.
 *   "cachedaddr"   post-MOVE uses the address taken before the MOVE out.
 *   "strayungated" the stray zero-fill decides outside the gate.
 *   "memcpy"       the snapshot is a memcpy (SIGSEGV on an unmapped address).
 *   "commitcheck"  MOVE out on the scratch ctx plus a commit-time
 *                  pageAddress == snapshot-address check (false aborts).
 *   "scratchmove"  MOVE out on the scratch ctx, no check (steals a foreign
 *                  frame at the stale address).
 *   "twinabort"    the hop-2 twin-back abort()s on EAGAIN (as implemented).
 *   "noregwait"    the wrapper registers without waiting: a stale index at A
 *                  is reused and set ACTIVE.
 *   "notracklock"  the reader does not hold the tracking lock to the re-key.
 *   "nounmapev"    no UFFD_FEATURE_EVENT_UNMAP (with Unmap = TRUE).
 *
 * Code vs. this model (src/compress/compressor_thread.h at the PR head):
 *   - The code has no hop 2: an ext page reclaims straight into its twin
 *     (ext_twin_, on ext_uffd_), which then serves as the scratch (verify,
 *     MOVE back, drop by madvise outside any section). That is the model's
 *     hop 2 always succeeding with the twin as the scratch: a subset of the
 *     behaviors checked here.
 *   - The snapshot is a memcpy under vm::SnapGuard: a SIGSEGV in it (the
 *     address is unmapped) lands back in snapRead, which skips the page:
 *     the same outcome as process_vm_readv's EFAULT here. A MISSING page
 *     raises SIGBUS instead and takes the existing fault path (zero-fill in
 *     a section, the address from the index), not a skip; the snapshot
 *     then reads zero, which the reclaim verify compares like any other.
 *
 * Properties:
 *   NoLostData   a load returns an allowed value (the last store, or 0 if
 *                none, or 0 / the store across the DONTNEED's interval:
 *                the SmashRawDiscard spec).
 *   NoStrayZero  the stray path never zero-fills while smash holds custody.
 *   NoAbort      a MOVE back never fails (restoreScratchLocked aborts).
 *   NoSmashFault the compressor never reads an unmapped address.
 *   NoForeignTheft a MOVE out never takes a frame of another mapping.
 *   NoStaleRegister registerRange never reuses a stale index in custody.
 *   Deadlock freedom (TLC), only the final state stutters.
 *)
EXTENDS Naturals, Sequences

CONSTANTS Variant, NDisc, MaxW, MaxR, MaxComp, Foreign, Unmap

\* CHECK-DEADLOCK
NONE == 99
FV == 77   \* the contents of a foreign mapping that appears at A
AP == 1    \* lock holders
CP == 11
RD == 12

Remap     == Variant # "noremap"
Cached    == Variant = "cachedaddr"
StrayGate == Variant # "strayungated"
SnapRead  == Variant # "memcpy"
CommitChk == Variant = "commitcheck"
ExtMove   == Variant \notin {"commitcheck", "scratchmove"}
TwinAbort == Variant = "twinabort"
RegWait   == Variant # "noregwait"
UnmapEv   == Variant # "nounmapev"
TrackLock == Variant # "notracklock"

VARIABLES
  kaddr, reg, present, frame, st, blob, scratch, removed, zpend, addr,
  lock, mmc, gsh, gw, gx, queue, tlock,
  apc, adec, aaddr,           \* app
  cpc, cop, cdec, caddr, comps,
  rpc, rbuf,
  mpc, dpc,
  snapA, fframe, ftheft, wpc,
  ver, nr, allowed, dBegin, maxRet, badLoad, strayBad, aborted, smashFault, staleReg

pageV == << kaddr, reg, present, frame, st, blob, scratch, removed, zpend, addr >>
syncV == << lock, mmc, gsh, gw, gx, queue, tlock >>
appV  == << apc, adec, aaddr >>
cV    == << cpc, cop, cdec, caddr, comps, snapA >>
rdV   == << rpc, rbuf >>
kV    == << mpc, dpc, fframe, ftheft, wpc >>
ghostV == << ver, nr, allowed, dBegin, maxRet, badLoad, strayBad, aborted, smashFault, staleReg >>
vars == << pageV, syncV, appV, cV, rdV, kV, ghostV >>

Init ==
  /\ kaddr = "A" /\ reg = TRUE /\ present = TRUE /\ frame = 0 /\ st = "ACTIVE"
  /\ blob = NONE /\ scratch = NONE /\ removed = FALSE /\ zpend = FALSE /\ addr = "A"
  /\ lock = 0 /\ mmc = 0 /\ gsh = 0 /\ gw = FALSE /\ gx = FALSE /\ queue = << >> /\ tlock = FALSE
  /\ apc = "idle" /\ adec = "none" /\ aaddr = "A"
  /\ cpc = "idle" /\ cop = "none" /\ cdec = "none" /\ caddr = "A" /\ comps = 0
  /\ snapA = "A" /\ fframe = NONE /\ ftheft = FALSE /\ wpc = "idle"
  /\ rpc = "idle" /\ rbuf = << >>
  /\ mpc = "idle" /\ dpc = IF NDisc > 0 THEN "idle" ELSE "done"
  /\ ver = 0 /\ nr = 0 /\ allowed = {0} /\ dBegin = 0 /\ maxRet = 0
  /\ badLoad = FALSE /\ strayBad = FALSE /\ aborted = FALSE /\ smashFault = FALSE
  /\ staleReg = FALSE

Custody  == st \in {"COMPRESSED", "SHADOW"} \/ cpc \in {"hop2", "pcheck", "peff", "pretry"}
DInFlight == dpc \notin {"idle", "done"}

\* ------------------------------------------------------------------ gate --
CanEnter == ~gw /\ ~gx
Enter == gsh' = gsh + 1
Leave == gsh' = gsh - 1

\* An ioctl at address x with the ext page as dst: EAGAIN, ENOENT, or ok.
EAgain == mmc > 0
NoEnt(x) == ~(x = kaddr /\ kaddr # "none")

\* The custody exit of SmashRawDiscard: removed_ cleared; a present frame
\* (its zap may still come) gets zpend_.
ExitFlags(pres) == /\ removed' = FALSE /\ zpend' = (zpend \/ (removed /\ pres))

\* Page updates (page lock held). Unlisted page variables unchanged.
ApplyPg(dec) ==
  CASE dec = "copy" ->
         /\ present' = TRUE /\ frame' = blob /\ blob' = NONE /\ st' = "ACTIVE"
         /\ UNCHANGED << scratch, removed, zpend >>
    [] dec = "zeroc" ->
         /\ blob' = NONE /\ st' = "ACTIVE" /\ removed' = FALSE
         /\ UNCHANGED << present, frame, scratch, zpend >>
    [] dec = "zf" ->
         /\ present' = TRUE /\ frame' = (IF present THEN frame ELSE 0)
         /\ blob' = (IF st = "SHADOW" THEN NONE ELSE blob)
         /\ st' = (IF st = "SHADOW" THEN "ACTIVE" ELSE st)
         /\ removed' = (removed /\ st = "COMPRESSED") /\ zpend' = FALSE
         /\ UNCHANGED scratch
    [] dec = "snap" ->
         /\ present' = TRUE /\ frame' = (IF present THEN frame ELSE 0)
         /\ blob' = (IF present THEN frame ELSE 0) /\ st' = "SHADOW"
         /\ UNCHANGED << scratch, removed, zpend >>
    [] dec = "snapz" ->
         /\ present' = TRUE /\ frame' = 0 /\ blob' = 0 /\ st' = "SHADOW"
         /\ zpend' = FALSE /\ UNCHANGED << scratch, removed >>
    [] dec = "sdrop" ->
         /\ blob' = NONE /\ st' = "ACTIVE" /\ ExitFlags(present)
         /\ UNCHANGED << present, frame, scratch >>
    [] dec = "refused" ->
         /\ blob' = NONE /\ st' = "ACTIVE" /\ ExitFlags(present)
         /\ UNCHANGED << present, frame, scratch >>
    [] dec = "rsdrop" ->
         /\ present' = FALSE /\ blob' = NONE /\ st' = "ACTIVE" /\ removed' = FALSE
         /\ UNCHANGED << frame, scratch, zpend >>
    [] dec = "pdrop" ->
         /\ scratch' = NONE /\ blob' = NONE /\ st' = "ACTIVE" /\ removed' = FALSE
         /\ UNCHANGED << present, frame, zpend >>
    [] dec = "commit" ->
         /\ scratch' = NONE /\ st' = "COMPRESSED"
         /\ UNCHANGED << present, frame, blob, removed, zpend >>
    [] dec = "back" ->
         /\ present' = TRUE /\ frame' = scratch /\ scratch' = NONE
         /\ blob' = NONE /\ st' = "ACTIVE" /\ UNCHANGED << removed, zpend >>
    [] OTHER -> UNCHANGED << present, frame, st, blob, scratch, removed, zpend >>

\* ------------------------------------------------------------------- app --
Load ==
  /\ apc = "idle" /\ kaddr # "none" /\ present /\ nr < MaxR
  /\ nr' = nr + 1 /\ badLoad' = (badLoad \/ frame \notin allowed)
  /\ UNCHANGED << pageV, syncV, appV, cV, rdV, kV, ver, allowed, dBegin, maxRet,
                  strayBad, aborted, smashFault, staleReg >>
Store ==
  /\ apc = "idle" /\ kaddr # "none" /\ present /\ ver < MaxW
  /\ frame' = ver + 1 /\ ver' = ver + 1
  /\ allowed' = {ver + 1} \cup (IF DInFlight THEN {0} ELSE {})
  /\ UNCHANGED << kaddr, reg, present, st, blob, scratch, removed, zpend, addr,
                  syncV, appV, cV, rdV, kV, nr, dBegin, maxRet, badLoad,
                  strayBad, aborted, smashFault, staleReg >>
\* An access to a MISSING page at kaddr.
Fault ==
  /\ apc = "idle" /\ kaddr # "none" /\ ~present /\ (nr < MaxR \/ ver < MaxW)
  /\ IF ~reg
       THEN /\ present' = TRUE /\ frame' = 0 /\ UNCHANGED apc  \* kernel zero page
            /\ UNCHANGED << kaddr, reg, st, blob, scratch, removed, zpend, addr >>
       ELSE /\ apc' = IF kaddr = addr THEN "lock" ELSE "stray"
            /\ UNCHANGED pageV
  /\ aaddr' = kaddr
  /\ UNCHANGED << syncV, adec, cV, rdV, kV, ghostV >>

\* Tracked path: page lock, section (address from the index), effect.
ALock ==
  /\ apc = "lock" /\ lock = 0 /\ lock' = AP /\ apc' = "check"
  /\ UNCHANGED << pageV, mmc, gsh, gw, gx, queue, adec, aaddr, cV, rdV, kV, ghostV, tlock >>
ACheck ==
  /\ apc = "check" /\ CanEnter /\ Enter
  /\ adec' = CASE ~present /\ st = "COMPRESSED" -> IF removed THEN "zeroc" ELSE "copy"
               [] ~present -> "zf"
               [] OTHER -> "none"
  /\ aaddr' = addr /\ apc' = "eff"
  /\ UNCHANGED << pageV, lock, mmc, gw, gx, queue, cV, rdV, kV, ghostV, tlock >>
AEff ==
  /\ apc = "eff" /\ Leave
  /\ IF adec \in {"copy", "zf"} /\ ~present /\ EAgain
       THEN /\ apc' = "retry" /\ UNCHANGED << pageV, lock >>
       ELSE IF adec \in {"copy", "zf"} /\ ~present /\ NoEnt(aaddr)
         THEN /\ apc' = "idle" /\ lock' = 0 /\ UNCHANGED pageV       \* re-faults
         ELSE /\ ApplyPg(adec) /\ UNCHANGED << kaddr, reg, addr >>
              /\ lock' = 0 /\ apc' = "idle"
  /\ UNCHANGED << mmc, gw, gx, queue, adec, aaddr, cV, rdV, kV, ghostV, tlock >>
ARetry ==
  /\ apc = "retry" /\ mmc = 0 /\ apc' = "check"
  /\ UNCHANGED << pageV, syncV, adec, aaddr, cV, rdV, kV, ghostV >>

\* Stray path (no page lock): in a section, re-check, then ZEROPAGE.
SCheck ==
  /\ apc = "stray" /\ (~StrayGate \/ CanEnter)
  /\ IF StrayGate THEN Enter ELSE UNCHANGED gsh
  /\ IF kaddr = addr
       THEN /\ apc' = "sleave"      \* tracked now: leave, take the tracked path
       ELSE /\ apc' = "seff"
  /\ UNCHANGED << pageV, lock, mmc, gw, gx, queue, adec, aaddr, cV, rdV, kV, ghostV, tlock >>
SLeave ==
  /\ apc = "sleave" /\ (IF StrayGate THEN Leave ELSE UNCHANGED gsh) /\ apc' = "lock"
  /\ UNCHANGED << pageV, lock, mmc, gw, gx, queue, adec, aaddr, cV, rdV, kV, ghostV, tlock >>
SEff ==
  /\ apc = "seff" /\ (IF StrayGate THEN Leave ELSE UNCHANGED gsh)
  /\ IF ~present /\ EAgain
       THEN /\ apc' = "sretry" /\ UNCHANGED << pageV, strayBad >>
       ELSE /\ present' = TRUE /\ frame' = (IF present THEN frame ELSE 0)
            /\ strayBad' = (strayBad \/ (~present /\ Custody))
            /\ apc' = "idle"
            /\ UNCHANGED << kaddr, reg, st, blob, scratch, removed, zpend, addr >>
  /\ UNCHANGED << lock, mmc, gw, gx, queue, adec, aaddr, cV, rdV, kV, ver, nr,
                  allowed, dBegin, maxRet, badLoad, aborted, smashFault, tlock, staleReg >>
SRetry ==
  /\ apc = "sretry" /\ mmc = 0 /\ apc' = "stray"
  /\ UNCHANGED << pageV, syncV, adec, aaddr, cV, rdV, kV, ghostV >>

\* ------------------------------------------------------------ compressor --
CTry(op) ==
  /\ cpc = "idle" /\ lock = 0
  /\ \/ op = "snap" /\ st = "ACTIVE" /\ comps < MaxComp
     \/ op \in {"drop", "move"} /\ st = "SHADOW"
  /\ lock' = CP /\ cpc' = "check" /\ cop' = op
  /\ comps' = (IF op = "snap" THEN comps + 1 ELSE comps)
  /\ UNCHANGED << pageV, mmc, gsh, gw, gx, queue, appV, cdec, caddr, snapA, rdV, kV, ghostV, tlock >>
\* Gated check: the address from the index.
CCheck ==
  /\ cpc = "check" /\ CanEnter /\ Enter
  /\ caddr' = addr
  /\ snapA' = IF cop = "snap" THEN addr ELSE snapA
  /\ cdec' = CASE cop = "snap" -> "snap"
               [] cop = "drop" -> "sdrop"
               [] OTHER -> IF zpend THEN "none" ELSE "move"
  /\ cpc' = "eff"
  /\ UNCHANGED << pageV, lock, mmc, gw, gx, queue, appV, cop, comps, rdV, kV, ghostV, tlock >>

\* What lives at address x now: our page, the foreign mapping, or nothing.
Ours(x)    == x = kaddr /\ kaddr # "none"
IsForeign(x) == x = "A" /\ kaddr # "A" /\ fframe # NONE
Skip == /\ lock' = 0 /\ cpc' = "idle"
        /\ UNCHANGED << pageV, smashFault, fframe, ftheft, wpc, staleReg >>

\* The snapshot read at caddr (the kernel's move may have happened since the
\* check: it does not wait for smash's gate).
\*   memcpy:  unmapped -> SIGSEGV; a MISSING page of ours -> the self-fault
\*            ZEROPAGE (EAGAIN-able).
\*   snapread (process_vm_readv): unmapped or MISSING -> EFAULT -> skip.
\* zpend_ set: mincore() at caddr; resident -> skip; not resident (ours,
\* MISSING) -> clear zpend_ (and memcpy then zero-fills and snapshots).
SnapEff ==
  CASE Ours(caddr) /\ zpend /\ present -> Skip
    [] Ours(caddr) /\ ~present /\ ~SnapRead /\ EAgain ->
         /\ cpc' = "retry" /\ UNCHANGED << pageV, lock, smashFault, fframe, ftheft, wpc, staleReg >>
    [] Ours(caddr) /\ ~present /\ ~SnapRead ->
         /\ ApplyPg(IF zpend THEN "snapz" ELSE "snap") /\ UNCHANGED << kaddr, reg, addr >>
         /\ lock' = 0 /\ cpc' = "idle" /\ UNCHANGED << smashFault, fframe, ftheft, wpc, staleReg >>
    [] Ours(caddr) /\ ~present ->       \* EFAULT; mincore saw it not resident
         /\ zpend' = FALSE /\ lock' = 0 /\ cpc' = "idle"
         /\ UNCHANGED << kaddr, reg, present, frame, st, blob, scratch, removed, addr,
                         smashFault, fframe, ftheft, wpc, staleReg >>
    [] Ours(caddr) ->
         /\ ApplyPg("snap") /\ UNCHANGED << kaddr, reg, addr >>
         /\ lock' = 0 /\ cpc' = "idle" /\ UNCHANGED << smashFault, fframe, ftheft, wpc, staleReg >>
    [] IsForeign(caddr) /\ zpend -> Skip
    [] IsForeign(caddr) ->                \* reads the foreign page
         /\ blob' = FV /\ st' = "SHADOW"
         /\ UNCHANGED << kaddr, reg, present, frame, scratch, removed, zpend, addr >>
         /\ lock' = 0 /\ cpc' = "idle" /\ UNCHANGED << smashFault, fframe, ftheft, wpc, staleReg >>
    [] ~SnapRead ->                     \* memcpy of an unmapped address
         /\ smashFault' = TRUE /\ lock' = 0 /\ cpc' = "idle"
         /\ UNCHANGED << pageV, fframe, ftheft, wpc >>
    [] OTHER -> Skip                    \* EFAULT

\* UFFDIO_MOVE out from caddr (scratch ctx: no EAGAIN). Unmapped: ENOENT ->
\* refused. A foreign page there: its frame is taken.
MoveEff ==
  CASE ExtMove /\ EAgain ->
         /\ cpc' = "retry" /\ UNCHANGED << pageV, lock, smashFault, fframe, ftheft, wpc, staleReg >>
    [] Ours(caddr) /\ present ->
         /\ scratch' = frame /\ present' = FALSE
         /\ cpc' = IF ExtMove THEN "hop2" ELSE "pcheck"
         /\ UNCHANGED << kaddr, reg, frame, st, blob, removed, zpend, addr,
                         lock, smashFault, fframe, ftheft, wpc, staleReg >>
    [] IsForeign(caddr) ->
         /\ scratch' = fframe /\ fframe' = NONE /\ ftheft' = TRUE /\ cpc' = "pcheck"
         /\ UNCHANGED << kaddr, reg, present, frame, st, blob, removed, zpend, addr,
                         lock, smashFault, staleReg >>
    [] OTHER ->
         /\ ApplyPg("refused") /\ UNCHANGED << kaddr, reg, addr, smashFault, fframe, ftheft, wpc, staleReg >>
         /\ lock' = 0 /\ cpc' = "idle"

CEff ==
  /\ cpc = "eff"
  /\ IF cdec = "move" /\ ExtMove /\ ~EAgain /\ Ours(caddr) /\ present
       THEN UNCHANGED gsh ELSE Leave
  /\ CASE cdec = "snap" -> SnapEff
       [] cdec = "move" -> MoveEff
       [] OTHER ->
            /\ ApplyPg(cdec) /\ UNCHANGED << kaddr, reg, addr, smashFault, fframe, ftheft, wpc, staleReg >>
            /\ lock' = 0 /\ cpc' = "idle"
  /\ UNCHANGED << mmc, gw, gx, queue, appV, cop, cdec, caddr, comps, snapA, rdV, mpc, dpc,
                  ver, nr, allowed, dBegin, maxRet, badLoad, strayBad, aborted, tlock, wpc, staleReg >>
\* Hop 2 (still in hop 1's section): twin -> regular scratch on uffd_ (never
\* EAGAIN). It may fail (nondeterministic). Fixed: leave the section with
\* the frame in the twin and run restoreScratchLocked (the gated MOVE back:
\* address from the index in each section, EAGAIN -> retry, removed_ or no
\* address -> drop). "twinabort" (as first implemented): MOVE the twin back
\* at caddr in the same section, abort() on EAGAIN.
CHop2 ==
  /\ cpc = "hop2" /\ Leave
  /\ \/ /\ cpc' = "pcheck"
        /\ UNCHANGED << pageV, lock, cop, aborted >>
     \/ /\ ~TwinAbort
        /\ cpc' = "pcheck" /\ cop' = "twin" /\ UNCHANGED << pageV, lock, aborted >>
     \/ /\ TwinAbort /\ ~EAgain
        /\ present' = TRUE /\ frame' = scratch /\ scratch' = NONE
        /\ blob' = NONE /\ st' = "ACTIVE" /\ ExitFlags(TRUE)
        /\ UNCHANGED << kaddr, reg, addr, cop, aborted >>
        /\ lock' = 0 /\ cpc' = "idle"
     \/ /\ EAgain /\ TwinAbort
        /\ aborted' = TRUE /\ cpc' = "aborted" /\ UNCHANGED << pageV, lock, cop >>
  /\ UNCHANGED << mmc, gw, gx, queue, tlock, appV, cdec, caddr, comps, snapA, rdV, kV,
                  ver, nr, allowed, dBegin, maxRet, badLoad, strayBad, smashFault, staleReg >>
CRetry ==
  /\ cpc \in {"retry", "pretry"} /\ mmc = 0
  /\ cpc' = IF cpc = "retry" THEN "check" ELSE "pcheck"
  /\ UNCHANGED << pageV, syncV, appV, cop, cdec, caddr, comps, snapA, rdV, kV, ghostV >>
\* Post-MOVE, gated. No address (the mapping is gone): drop the frame. The
\* reclaim verify (scratch = blob) commits; else MOVE back. "commitcheck":
\* also require that the index still maps to the snapshot's address, else
\* abort.
CPCheck ==
  /\ cpc = "pcheck" /\ CanEnter /\ Enter
  /\ caddr' = IF Cached THEN caddr ELSE addr
  /\ cdec' = IF removed \/ addr = "none" THEN "pdrop"
             ELSE IF cop = "twin" THEN "back"
             ELSE IF scratch = blob
               THEN (IF CommitChk /\ addr # snapA THEN "abortc" ELSE "commit")
               ELSE "back"
  /\ cpc' = "peff"
  /\ UNCHANGED << pageV, lock, mmc, gw, gx, queue, appV, cop, comps, snapA, rdV, kV, ghostV, tlock >>
\* MOVE back at caddr: EAGAIN -> retry; ENOENT (unmapped, or a foreign
\* mapping not registered on the ext ctx) -> restoreScratchLocked's chain
\* fails at that address too and abort()s.
CPEff ==
  /\ cpc = "peff" /\ Leave
  /\ IF cdec = "back" /\ EAgain
       THEN /\ cpc' = "pretry" /\ UNCHANGED << pageV, lock, aborted >>
       ELSE IF cdec = "abortc" \/ (cdec = "back" /\ NoEnt(caddr))
         THEN /\ aborted' = TRUE /\ cpc' = "aborted" /\ UNCHANGED << pageV, lock >>
         ELSE /\ ApplyPg(cdec) /\ UNCHANGED << kaddr, reg, addr, aborted >>
              /\ lock' = 0 /\ cpc' = "idle"
  /\ UNCHANGED << mmc, gw, gx, queue, appV, cop, cdec, caddr, comps, snapA, rdV, kV,
                  ver, nr, allowed, dBegin, maxRet, badLoad, strayBad, smashFault, tlock, staleReg >>

\* An unrelated mmap at A after the move (another thread, while the mremap
\* waits for the reader or later).
\* Raw (wpc' = "done") or through the libc wrapper, whose registerRange
\* then runs trackExternalPage(A) under the tracking lock: an index still
\* keyed at A is taken as the new page's and set ACTIVE (staleReg). Fixed:
\* the wrapper first waits for mmap_changing = 0 on ext_uffd_ (an EAGAIN
\* probe), and the reader holds the tracking lock from before read() until
\* the re-key is done.
FMap ==
  /\ Foreign /\ kaddr # "A" /\ fframe = NONE /\ ~ftheft /\ wpc = "idle"
  /\ fframe' = FV /\ wpc' \in {"mapped", "done"}
  /\ UNCHANGED << pageV, syncV, appV, cV, rdV, mpc, dpc, ftheft, ghostV >>
WReg ==
  /\ wpc = "mapped" /\ ~tlock /\ (RegWait => mmc = 0)
  /\ staleReg' = (staleReg \/ (addr = "A" /\ Custody)) /\ wpc' = "done"
  /\ st' = (IF addr = "A" THEN "ACTIVE" ELSE st)
  /\ UNCHANGED << kaddr, reg, present, frame, blob, scratch, removed, zpend, addr, syncV, appV, cV, rdV, mpc, dpc, fframe, ftheft,
                  ver, nr, allowed, dBegin, maxRet, badLoad, strayBad, aborted, smashFault >>

\* ---------------------------------------------------------------- reader --
RWant ==
  /\ rpc = "idle" /\ queue # << >> /\ gw' = TRUE /\ rpc' = "want"
  /\ UNCHANGED << pageV, lock, mmc, gsh, gx, queue, appV, cV, rbuf, kV, ghostV, tlock >>
\* Gate exclusive; read() takes every queued event and releases its issuer.
RRead ==
  /\ rpc = "want" /\ gsh = 0
  /\ gx' = TRUE /\ gw' = FALSE /\ rbuf' = queue /\ queue' = << >>
  /\ tlock' = TrackLock
  /\ mpc' = IF mpc = "queued" THEN "released" ELSE mpc
  /\ dpc' = IF dpc = "queued" THEN "released" ELSE dpc
  /\ rpc' = "proc"
  /\ UNCHANGED << pageV, lock, mmc, gsh, appV, cV, fframe, ftheft, ghostV, wpc >>
\* Still exclusive: process the events in order, release the gate.
Proc(ev, s) ==   \* s = << addr, removed, zpend >>
  IF ev = "remap" THEN << "B", s[2], s[3] >>
  ELSE IF ev = "unmap" THEN << "none", s[2], s[3] >>
  ELSE IF s[1] = "B" THEN << s[1], s[2] \/ Custody, TRUE >> ELSE s
RECURSIVE Fold(_, _)
Fold(q, s) == IF q = << >> THEN s ELSE Fold(Tail(q), Proc(Head(q), s))
RProc ==
  /\ rpc = "proc"
  /\ LET r == Fold(rbuf, << addr, removed, zpend >>)
     IN /\ addr' = r[1] /\ removed' = r[2] /\ zpend' = r[3]
        /\ rpc' = IF r[2] THEN "slock" ELSE "idle"
  /\ gx' = FALSE /\ rbuf' = << >> /\ tlock' = FALSE
  /\ UNCHANGED << kaddr, reg, present, frame, st, blob, scratch, lock, mmc, gsh, gw,
                  queue, appV, cV, kV, ghostV >>
\* Settle with tryLock: a busy page is skipped.
RSkip ==
  /\ rpc = "slock" /\ lock # 0 /\ rpc' = "idle"
  /\ UNCHANGED << pageV, syncV, appV, cV, rbuf, kV, ghostV >>
RSettle ==
  /\ rpc = "slock" /\ lock = 0 /\ CanEnter
  /\ ApplyPg(CASE removed /\ st = "COMPRESSED" -> "zeroc"
               [] removed /\ st = "SHADOW" -> "rsdrop"
               [] OTHER -> "none")
  /\ UNCHANGED << kaddr, reg, addr >> /\ rpc' = "idle"
  /\ UNCHANGED << syncV, appV, cV, rbuf, kV, ghostV >>

\* ------------------------------------------------------------- the kernel --
\* mremap A -> B under mmap_write_lock (between smash's ioctls).
MMove ==
  /\ mpc = "idle" /\ ~Unmap /\ kaddr' = "B"
  /\ IF Remap
       THEN /\ mmc' = mmc + 1 /\ queue' = Append(queue, "remap") /\ mpc' = "queued"
            /\ UNCHANGED reg
       ELSE /\ reg' = FALSE /\ mpc' = "done" /\ UNCHANGED << mmc, queue >>
  /\ UNCHANGED << present, frame, st, blob, scratch, removed, zpend, addr, lock,
                  gsh, gw, gx, appV, cV, rdV, dpc, fframe, ftheft, ghostV, tlock, wpc >>
\* A raw munmap of A (instead of the mremap): with UFFD_FEATURE_EVENT_UNMAP
\* the same blocking-event shape (mmap_changing++, UNMAP queued, released
\* by read()); the reader drops the page's tracking (index -> no address).
MUnmap ==
  /\ mpc = "idle" /\ Unmap /\ kaddr' = "none"
  /\ IF UnmapEv
       THEN /\ mmc' = mmc + 1 /\ queue' = Append(queue, "unmap") /\ mpc' = "queued"
       ELSE /\ mpc' = "done" /\ UNCHANGED << mmc, queue >>
  /\ UNCHANGED << reg, present, frame, st, blob, scratch, removed, zpend, addr, lock,
                  gsh, gw, gx, appV, cV, rdV, dpc, fframe, ftheft, ghostV, tlock, wpc >>
MWake ==
  /\ mpc = "released" /\ mmc' = mmc - 1 /\ mpc' = "done"
  /\ UNCHANGED << pageV, lock, gsh, gw, gx, queue, appV, cV, rdV, dpc, fframe, ftheft, ghostV, tlock, wpc >>

\* A raw DONTNEED at B after the move (SmashRawDiscard's kernel steps).
DBegin ==
  /\ dpc = "idle" /\ kaddr = "B"
  /\ dBegin' = ver /\ allowed' = allowed \cup {0}
  /\ IF reg
       THEN /\ mmc' = mmc + 1 /\ queue' = Append(queue, "remove") /\ dpc' = "queued"
       ELSE /\ dpc' = "woke" /\ UNCHANGED << mmc, queue >>
  /\ UNCHANGED << pageV, lock, gsh, gw, gx, appV, cV, rdV, mpc, fframe, ftheft,
                  ver, nr, maxRet, badLoad, strayBad, aborted, smashFault, tlock, wpc, staleReg >>
DWake ==
  /\ dpc = "released" /\ mmc' = mmc - 1 /\ dpc' = "woke"
  /\ UNCHANGED << pageV, lock, gsh, gw, gx, queue, appV, cV, rdV, mpc, fframe, ftheft, ghostV, tlock, wpc >>
DZap ==
  /\ dpc = "woke" /\ present' = FALSE /\ dpc' = "ret"
  /\ UNCHANGED << kaddr, reg, frame, st, blob, scratch, removed, zpend, addr,
                  syncV, appV, cV, rdV, mpc, fframe, ftheft, ghostV, wpc >>
DRet ==
  /\ dpc = "ret"
  /\ allowed' = {x \in allowed : x = 0 \/ x > dBegin}
  /\ maxRet' = IF dBegin > maxRet THEN dBegin ELSE maxRet
  /\ dpc' = "done"
  /\ UNCHANGED << pageV, syncV, appV, cV, rdV, mpc, fframe, ftheft, ver, nr, dBegin, badLoad,
                  strayBad, aborted, smashFault, wpc, staleReg >>

\* --------------------------------------------------------------------------
Final == /\ mpc = "done" /\ dpc = "done" /\ rpc = "idle" /\ apc = "idle"
         /\ cpc \in {"idle", "aborted"} /\ wpc # "mapped"
Finished == Final /\ UNCHANGED vars

Next ==
  \/ Load \/ Store \/ Fault \/ ALock \/ ACheck \/ AEff \/ ARetry
  \/ SCheck \/ SLeave \/ SEff \/ SRetry
  \/ \E op \in {"snap", "drop", "move"} : CTry(op)
  \/ CCheck \/ CEff \/ CRetry \/ CPCheck \/ CPEff
  \/ RWant \/ RRead \/ RProc \/ RSkip \/ RSettle
  \/ CHop2 \/ WReg
  \/ MMove \/ MUnmap \/ MWake \/ DBegin \/ DWake \/ DZap \/ DRet \/ FMap
  \/ Finished

Spec == Init /\ [][Next]_vars

NoLostData   == ~badLoad
NoStrayZero  == ~strayBad
NoAbort      == ~aborted
NoSmashFault == ~smashFault
NoForeignTheft == ~ftheft
NoStaleRegister == ~staleReg
=============================================================================
