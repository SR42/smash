--------------------------- MODULE SmashPhase3Pin ---------------------------
(*
 * SmashPhase3Pin -- a page pin (CompressorThread::pinWaitPage) racing
 * Phase 3's PROT_READ arm (flushPhase3Run). Companion: SmashPhase3Pin.lean.
 * Task 1 of the PR #175 models; the full compressor is SmashKernelPin.tla.
 *
 * Code (src/compress/compressor_thread.h):
 *   phase3Range     lock-free CAS ACTIVE -> ACTIVE_MONITORING (P3Cas)
 *   flushPhase3Run  lock(k); state != AM -> skip; pinned -> state := ACTIVE,
 *                   skip; else mprotect(PROT_READ); unlock(k)      (P3Flush)
 *     pre-#175: lock(k); checks; unlock(k); mprotect(PROT_READ)    (P3Flush, P3Prot)
 *   pinWaitIndex    lock(i); pins++; settlePinnedLocked: AM -> PROT_RW,
 *                   state := ACTIVE; unlock(i)                      (KPin)
 *   the pinning thread then makes a syscall whose kernel side consumes a
 *   message (KConsume) and later writes the pinned page (KWrite); a write
 *   into a non-writable page fails in the kernel (EFAULT /
 *   MACH_RCV_INVALID_DATA) and the consumed message is lost. Then unpin.
 *   handleFault     an unrelated application access to a protected page
 *                   restores PROT_RW (AppFault).
 *
 * Every step holding the page lock is one atomic step here; the only
 * windows are the explicit program counters (cpc = "gap" is pre-#175's
 * unlocked mprotect).
 *
 * Variant:
 *   Locked = FALSE (pre-#175): CAS, P3Flush (checks pass, unlock), KPin
 *     settles the AM page to RW/ACTIVE, P3Prot lands PROT_READ on the pinned
 *     ACTIVE page, KConsume, KWrite -> lost.  _unlocked_buggy.cfg
 *   Locked = TRUE  (#175): the mprotect is inside the locked step; a pin is
 *     either seen by the check or comes after the PROT_READ and settles it.
 *     _locked_fixed.cfg
 *)
EXTENDS Naturals

CONSTANTS Locked   \* BOOLEAN: mprotect(PROT_READ) under the page lock

VARIABLES st,      \* "ACTIVE" | "AM"
          prot,    \* "RW" | "RO"
          pins,    \* 0..1
          cpc,     \* compressor: "idle" | "cas" (CAS done, flush pending) | "gap"
          kpc,     \* pinning thread: "idle" | "pinned" | "consumed" | "wrote"
          lost     \* ghost: a consumed message was lost

vars == << st, prot, pins, cpc, kpc, lost >>

Init == st = "ACTIVE" /\ prot = "RW" /\ pins = 0 /\ cpc = "idle" /\ kpc = "idle" /\ lost = FALSE

P3Cas == cpc = "idle" /\ st = "ACTIVE" /\ st' = "AM" /\ cpc' = "cas"
         /\ UNCHANGED << prot, pins, kpc, lost >>

P3Flush == cpc = "cas"
    /\ (IF st # "AM" THEN cpc' = "idle" /\ UNCHANGED << st, prot >>
        ELSE IF pins > 0 THEN st' = "ACTIVE" /\ cpc' = "idle" /\ UNCHANGED prot
        ELSE IF Locked THEN prot' = "RO" /\ cpc' = "idle" /\ UNCHANGED st
        ELSE cpc' = "gap" /\ UNCHANGED << st, prot >>)
    /\ UNCHANGED << pins, kpc, lost >>

P3Prot == cpc = "gap" /\ prot' = "RO" /\ cpc' = "idle" /\ UNCHANGED << st, pins, kpc, lost >>

AppFault == prot # "RW" /\ prot' = "RW" /\ st' = "ACTIVE" /\ UNCHANGED << pins, cpc, kpc, lost >>

KPin == kpc = "idle" /\ pins' = pins + 1 /\ kpc' = "pinned"
        /\ (IF st = "AM" THEN st' = "ACTIVE" /\ prot' = "RW" ELSE UNCHANGED << st, prot >>)
        /\ UNCHANGED << cpc, lost >>
KConsume == kpc = "pinned" /\ kpc' = "consumed" /\ UNCHANGED << st, prot, pins, cpc, lost >>
KWrite == kpc = "consumed" /\ kpc' = "wrote" /\ lost' = (lost \/ prot # "RW")
          /\ UNCHANGED << st, prot, pins, cpc >>
KUnpin == kpc = "wrote" /\ kpc' = "idle" /\ pins' = pins - 1 /\ UNCHANGED << st, prot, cpc, lost >>

Next == P3Cas \/ P3Flush \/ P3Prot \/ AppFault \/ KPin \/ KConsume \/ KWrite \/ KUnpin
Spec == Init /\ [][Next]_vars

TypeOK == st \in {"ACTIVE", "AM"} /\ prot \in {"RW", "RO"} /\ pins \in 0..1
          /\ cpc \in {"idle", "cas", "gap"} /\ kpc \in {"idle", "pinned", "consumed", "wrote"}
          /\ lost \in BOOLEAN
NoLostMessage == ~lost
\* Between "kernel consumed" and "kernel wrote" the pinned page is writable.
InFlightWritable == kpc = "consumed" => prot = "RW"
PinCount == pins = IF kpc = "idle" THEN 0 ELSE 1
=============================================================================
