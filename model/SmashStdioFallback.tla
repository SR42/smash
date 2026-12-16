------------------------- MODULE SmashStdioFallback -------------------------
(*
 * SmashStdioFallback -- fail closed when smash's startup probe of glibc's
 * stream allocation sites (probeStdioAllocSites, src/smash_heap.cpp) does not
 * find them. Companion: SmashStdioFallback.lean.
 *
 * With the sites found, the FILE buffers glibc allocates afterwards come from
 * the system allocator and are never reclaimed. Without them (the probe
 * missed, SMASH_STDIO_SYSTEM_ALLOC=0, or the buffer was allocated before the
 * probe ran) the buffer is smash memory, and a stdio call blocked in glibc's
 * internal read()/write() past the cold timeout gets EFAULT when the kernel
 * copies (clangd: "Transport error: Bad address"). The fallback flag makes
 * every stdio wrapper pin the stream buffer for the call (StreamPin, in
 * src/linux_syscall_wrappers.cpp; allocate first, then pin: the protocol of
 * SmashStdioPin's _pinalloc_fixed).
 *
 * One stream, Rounds calls, one buffer page.
 *   phase  "init" (constructors; the compressor is not running) ->
 *          "decided" (decideStdioFallback set the flag) ->
 *          "running" (the compressor started, at constructor 201)
 *   found  the probe's outcome, chosen at Init (both are explored)
 *   loc    "none" until glibc allocates the buffer; "smash" | "system".
 *          Before the decision the probe has not recorded any site, so an
 *          allocation is smash memory; afterwards it is system memory iff
 *          found.
 *   flag   the fallback flag (InitFlag at start)
 *
 * Decide, by Rule:
 *   "none"      master before the fix: no fallback (flag := FALSE)
 *   "probeonly" flag := ~found
 *   "fixed"     flag := ~found \/ an existing stream's buffer is smash memory
 *               (the _IO_list_all walk)
 *
 * Invariant NoEFault: no kernel copy into a reclaimed buffer.
 *   _nofallback_buggy.cfg  probe missed, no fallback: Alloc (smash), Block,
 *                          Reclaim, Copy: EFAULT
 *   _probeonly_buggy.cfg   probe found, but the buffer was allocated before
 *                          the decision: smash memory, flag off: EFAULT
 *   _lateflag_buggy.cfg    flag starts FALSE: a call that entered before the
 *                          decision is unpinned and still blocked when the
 *                          compressor starts: EFAULT
 *   _fixed.cfg             Rule "fixed", flag starts TRUE: no error
 *)
EXTENDS Naturals

CONSTANTS Rule,      \* "none" | "probeonly" | "fixed"
          InitFlag,  \* the flag's value before the decision
          Rounds     \* calls on the stream

VARIABLES phase, found, loc, prot, flag, pins, pc, held, calls, efault

vars == << phase, found, loc, prot, flag, pins, pc, held, calls, efault >>

Init == /\ phase = "init" /\ found \in BOOLEAN /\ loc = "none" /\ prot = "RW"
        /\ flag = InitFlag /\ pins = 0 /\ pc = "idle" /\ held = FALSE /\ calls = 0 /\ efault = FALSE

\* Where an allocation made now lands.
AllocLoc == IF phase # "init" /\ found THEN "system" ELSE "smash"

Decide == phase = "init" /\ phase' = "decided"
    /\ flag' = (CASE Rule = "none" -> FALSE
                  [] Rule = "probeonly" -> ~found
                  [] Rule = "fixed" -> (~found \/ loc = "smash"))
    /\ UNCHANGED << found, loc, prot, pins, pc, held, calls, efault >>

Start == phase = "decided" /\ phase' = "running"
    /\ UNCHANGED << found, loc, prot, flag, pins, pc, held, calls, efault >>

\* Wrapper entry: with the flag, allocate the buffer if there is none
\* (_IO_doallocbuf), then pin it and settle it to RW (one step, under the
\* page lock).
Entry == pc = "idle" /\ calls < Rounds /\ calls' = calls + 1 /\ pc' = "entered"
    /\ UNCHANGED << phase, found, flag, efault >>
    /\ IF flag
       THEN /\ loc' = (IF loc = "none" THEN AllocLoc ELSE loc)
            /\ pins' = pins + 1 /\ held' = TRUE /\ prot' = "RW"
       ELSE UNCHANGED << loc, prot, pins, held >>

\* glibc allocates the buffer inside the call (no pin). A fresh smash
\* allocation may land on a page that is already reclaimed.
Alloc == pc = "entered" /\ loc = "none" /\ loc' = AllocLoc
    /\ prot' \in (IF AllocLoc = "smash" THEN {"RW", "NONE"} ELSE {"RW"})
    /\ UNCHANGED << phase, found, flag, pins, pc, held, calls, efault >>

Block == pc = "entered" /\ loc # "none" /\ pc' = "blocked"
    /\ UNCHANGED << phase, found, loc, prot, flag, pins, held, calls, efault >>

\* The data (or the pipe space) arrives; the kernel copies; the call returns.
Copy == pc = "blocked" /\ efault' = (efault \/ prot # "RW")
    /\ pc' = "idle" /\ pins' = (IF held THEN pins - 1 ELSE pins) /\ held' = FALSE
    /\ UNCHANGED << phase, found, loc, prot, flag, calls >>

\* The compressor reclaims an unpinned smash page (once it runs).
Reclaim == phase = "running" /\ loc = "smash" /\ pins = 0 /\ prot = "RW" /\ prot' = "NONE"
    /\ UNCHANGED << phase, found, loc, flag, pins, pc, held, calls, efault >>

\* A user-mode access (another thread) restores the page.
Touch == loc = "smash" /\ prot = "NONE" /\ prot' = "RW"
    /\ UNCHANGED << phase, found, loc, flag, pins, pc, held, calls, efault >>

Finished == calls = Rounds /\ pc = "idle" /\ UNCHANGED vars

Next == Decide \/ Start \/ Entry \/ Alloc \/ Block \/ Copy \/ Reclaim \/ Touch \/ Finished
Spec == Init /\ [][Next]_vars

TypeOK == /\ phase \in {"init", "decided", "running"} /\ found \in BOOLEAN
          /\ loc \in {"none", "smash", "system"} /\ prot \in {"RW", "NONE"}
          /\ flag \in BOOLEAN /\ pins \in 0..1 /\ pc \in {"idle", "entered", "blocked"}
          /\ held \in BOOLEAN /\ calls \in 0..Rounds /\ efault \in BOOLEAN
PinCount == pins = IF held THEN 1 ELSE 0
\* System memory is never reclaimed.
SystemResident == loc = "system" => prot = "RW"
BlockedWritable == pc = "blocked" => prot = "RW"
NoEFault == ~efault
=============================================================================
