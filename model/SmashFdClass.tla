----------------------------- MODULE SmashFdClass -----------------------------
(*
 * SmashFdClass -- deciding which syscall variants apply to an fd, against the
 * app rebinding the fd number. Companion: SmashFdClass.lean.
 *
 * write(fd, data) has a generic variant (the kernel reads [data, +count)) and
 * device variants (an ALSA sequencer reads events out of data, each with a
 * pointer the kernel follows). The guard must apply the device variant when
 * fd is that device (else it under-pins: the kernel meets a reclaimed page,
 * EFAULT, events lost) and should not when fd is a plain file (else it pins
 * and restores the range a pointer-shaped word in the data names).
 *
 * One fd number, bound to "file", "dev" or "none". The app rebinds it by
 * close + open through smash's wrappers ("seen") or through calls smash does
 * not interpose (glibc's internal __close / __open in fclose / fopen:
 * "unseen"). One thread issues write(fd) through the guard:
 *   start -> decide -> kernel (the kernel resolves fd and acts) -> done.
 *
 * Mode:
 *   "merged"   master: every variant applies to every fd.
 *   "cache"    a per-fd-number cache of the classification, filled by fstat,
 *              invalidated by seen close / open.
 *   "percall"  the fix: fstat in decide, every call (lazily: only when a
 *              device variant would pin new memory; that changes when, not
 *              what, so it is not modeled).
 * Race: another thread rebinds the fd while the call is in flight (between
 * decide and the kernel's fd lookup). The program is then racing its own
 * write: the data goes to whichever object the number names at lookup.
 *)
EXTENDS Naturals

CONSTANTS Mode, Race

Objs == {"file", "dev", "none"}

VARIABLES bound,     \* what the fd number names
          cache,     \* "cache" mode: "file", "dev", or "unknown"
          pc,        \* the write: "idle", "decide", "kernel"
          applyDev,  \* the device variant applies to this call
          under,     \* ghost: the kernel acted on a device without the device variant
          garbage    \* ghost: the device variant was applied to a plain file
vars == << bound, cache, pc, applyDev, under, garbage >>

TypeOK == bound \in Objs /\ cache \in {"file", "dev", "unknown"} /\ pc \in {"idle", "decide", "kernel"}
          /\ applyDev \in BOOLEAN /\ under \in BOOLEAN /\ garbage \in BOOLEAN

Init == bound \in Objs /\ cache = "unknown" /\ pc = "idle" /\ applyDev = FALSE
        /\ under = FALSE /\ garbage = FALSE

\* The app rebinds the number. Not during its own call unless Race.
CanRebind == pc = "idle" \/ (Race /\ pc = "kernel")
SeenRebind == CanRebind /\ \E o \in Objs : bound' = o /\ cache' = "unknown"
              /\ UNCHANGED << pc, applyDev, under, garbage >>
UnseenRebind == CanRebind /\ \E o \in Objs : bound' = o
              /\ UNCHANGED << cache, pc, applyDev, under, garbage >>

Start == pc = "idle" /\ bound # "none" /\ pc' = "decide" /\ UNCHANGED << bound, cache, applyDev, under, garbage >>

\* fstat(fd) tells a device ("dev": S_IFCHR / S_IFBLK) from a file.
Decide == pc = "decide" /\ pc' = "kernel"
    /\ (CASE Mode = "merged" -> applyDev' = TRUE /\ UNCHANGED cache
          [] Mode = "cache" -> IF cache = "unknown"
                               THEN applyDev' = (bound = "dev") /\ cache' = bound
                               ELSE applyDev' = (cache = "dev") /\ UNCHANGED cache
          [] OTHER -> applyDev' = (bound = "dev") /\ UNCHANGED cache)
    /\ UNCHANGED << bound, under, garbage >>

Kernel == pc = "kernel" /\ pc' = "idle"
    /\ under' = (under \/ (bound = "dev" /\ ~applyDev))
    /\ garbage' = (garbage \/ (bound = "file" /\ applyDev))
    /\ UNCHANGED << bound, cache, applyDev >>

Next == SeenRebind \/ UnseenRebind \/ Start \/ Decide \/ Kernel
Spec == Init /\ [][Next]_vars

\* Never under-pin a real device buffer.
NoUnderPin == ~under
\* An ordinary write never gets the device variant (no garbage ranges).
NoGarbagePin == ~garbage
=============================================================================
