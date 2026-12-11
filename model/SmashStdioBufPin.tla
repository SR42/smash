--------------------------- MODULE SmashStdioBufPin ---------------------------
(*
 * SmashStdioBufPin -- the pin smash holds on an application buffer given to
 * setvbuf / setbuf / setbuffer (BufPins, src/linux_syscall_wrappers.cpp),
 * and its release when the stream stops using it, racing the compressor and
 * a new stream that reuses the FILE address. Companion: SmashStdioBufPin.lean.
 *
 * glibc's stdio hands a stream's buffer to the kernel from any entry point
 * (exit's flush included), so an application buffer must stay pinned for as
 * long as the stream may use it. fclose / freopen flush from it before they
 * return, so the pin may only go after they return; and the FILE* address is
 * free once fclose returns, so a new stream may get it and set up its own
 * pin, keyed by the same address, before the old fclose's wrapper releases.
 *
 * Streams: A (open, with buffer a pinned) is closed; B then reuses A's FILE
 * address, pins its buffer b, and does I/O. The pin table maps the address to
 * one slot. A kernel copy into a buffer that is not writable loses data.
 *
 * Mode (fclose wrapper):
 *   "early"    release A's pin, then call fclose: the final flush races
 *              the compressor.                          _early_buggy.cfg
 *   "lookup"   call fclose, then release "the pin of this address": it may
 *              be B's by then.                          _lookup_buggy.cfg
 *   "detach"   take A's slot out of the table, call fclose, release that
 *              slot (the code).                         _detach_fixed.cfg
 *)
EXTENDS Naturals

CONSTANTS Mode   \* "early" | "lookup" | "detach"

VARIABLES pinA, pinB,     \* pins on buffers a and b
          protA, protB,   \* "RW" | "NONE"
          owner,          \* the table entry for the FILE address: "none" | "A" | "B"
          held,           \* the slot A's wrapper detached: "none" | "A"
          pcA,            \* "open" | "closing" | "closed" | "done"
          pcB,            \* "idle" | "open" | "done"
          lost            \* ghost: a kernel copy hit a reclaimed buffer

vars == << pinA, pinB, protA, protB, owner, held, pcA, pcB, lost >>

Init == pinA = 1 /\ pinB = 0 /\ protA = "RW" /\ protB = "RW" /\ owner = "A" /\ held = "none"
        /\ pcA = "open" /\ pcB = "idle" /\ lost = FALSE

\* A's fclose wrapper, before calling fclose.
AClose == pcA = "open" /\ pcA' = "closing"
    /\ (CASE Mode = "early"  -> pinA' = 0 /\ owner' = "none" /\ UNCHANGED held
          [] Mode = "lookup" -> UNCHANGED << pinA, owner, held >>
          [] Mode = "detach" -> held' = owner /\ owner' = "none" /\ UNCHANGED pinA)
    /\ UNCHANGED << pinB, protA, protB, pcB, lost >>

\* fclose flushes from a (the kernel reads it), frees the FILE, returns.
AFlush == pcA = "closing" /\ lost' = (lost \/ protA # "RW") /\ pcA' = "closed"
    /\ UNCHANGED << pinA, pinB, protA, protB, owner, held, pcB >>

\* A's wrapper, after fclose returned.
ARelease == pcA = "closed" /\ pcA' = "done"
    /\ (CASE Mode = "early"  -> UNCHANGED << pinA, pinB, owner, held >>
          [] Mode = "lookup" ->
               \/ owner = "A" /\ pinA' = 0 /\ owner' = "none" /\ UNCHANGED << pinB, held >>
               \/ owner = "B" /\ pinB' = 0 /\ owner' = "none" /\ UNCHANGED << pinA, held >>
               \/ owner = "none" /\ UNCHANGED << pinA, pinB, owner, held >>
          [] Mode = "detach" -> pinA' = 0 /\ held' = "none" /\ UNCHANGED << pinB, owner >>)
    /\ UNCHANGED << protA, protB, pcB, lost >>

\* B gets the freed FILE address and pins its setvbuf buffer.
\* (pinning settles the page: resident and writable, as pinWaitIndex).
BOpen == pcB = "idle" /\ pcA \in {"closed", "done"} /\ pcB' = "open" /\ pinB' = 1 /\ owner' = "B"
    /\ protB' = "RW" /\ UNCHANGED << pinA, protA, held, pcA, lost >>

\* B's I/O: the kernel copies into b.
BUse == pcB = "open" /\ lost' = (lost \/ protB # "RW") /\ pcB' = "done"
    /\ UNCHANGED << pinA, pinB, protA, protB, owner, held, pcA >>

\* The compressor reclaims an unpinned buffer.
ReclaimA == pinA = 0 /\ protA = "RW" /\ protA' = "NONE" /\ UNCHANGED << pinA, pinB, protB, owner, held, pcA, pcB, lost >>
ReclaimB == pinB = 0 /\ protB = "RW" /\ protB' = "NONE" /\ UNCHANGED << pinA, pinB, protA, owner, held, pcA, pcB, lost >>

Finished == pcA = "done" /\ pcB = "done" /\ UNCHANGED vars

Next == AClose \/ AFlush \/ ARelease \/ BOpen \/ BUse \/ ReclaimA \/ ReclaimB \/ Finished
Spec == Init /\ [][Next]_vars

TypeOK == pinA \in 0..1 /\ pinB \in 0..1 /\ protA \in {"RW", "NONE"} /\ protB \in {"RW", "NONE"}
          /\ owner \in {"none", "A", "B"} /\ held \in {"none", "A", "B"}
          /\ pcA \in {"open", "closing", "closed", "done"} /\ pcB \in {"idle", "open", "done"}
          /\ lost \in BOOLEAN
NoLostIo == ~lost
=============================================================================
