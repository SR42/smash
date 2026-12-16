--------------------------- MODULE SmashStdioPin ---------------------------
(*
 * SmashStdioPin -- a stdio call (fgets / fread / getline / fgetc, smash's
 * wrappers in src/linux_syscall_wrappers.cpp) whose glibc-internal read()
 * blocks in the kernel, racing the compressor's reclaim of the FILE buffer.
 * Companion: SmashStdioPin.lean. The pin itself (pinWaitPage vs every
 * compressor path) is SmashKernelPin.tla; here the compressor is one
 * abstract step that makes any unpinned page inaccessible.
 *
 * Found with clangd under smash: its main thread waits in fgets(stdin) for
 * the next LSP request; after ~10 s the FILE buffer was reclaimed under the
 * blocked read(), the request's copy into it failed with EFAULT, and clangd
 * exited ("Transport error: Bad address").
 *
 * One stream, one buffer page, Rounds calls.
 *   buf   "none" until glibc allocates the FILE buffer (lazily, on the first
 *         read), then "page"
 *   prot  "RW" (the kernel can write it) | "NONE" (reclaimed: uffd MISSING
 *         with UFFD_FEATURE_SIGBUS, or PROT_NONE; a kernel access fails)
 *   A fresh buffer lands on a page in any state: malloc may hand out a slot
 *   on a page that is already reclaimed (Alloc picks prot).
 *
 * Reader (one call), by Mode:
 *   "warm"     pre-fix: Entry touches the buffer if there is one (a user-mode
 *              access: the page becomes RW), no pin.
 *   "pinlazy"  pin the buffer if there is one; a lazily allocated buffer is
 *              allocated inside the call and never pinned.
 *   "pinalloc" the fix: allocate the buffer first if there is none
 *              (_IO_doallocbuf), then pin it (pins++ and settle to RW, one
 *              step under the page lock, as pinWaitIndex).
 *   "pinsys"   macOS (#186): nothing at the stdio entry point; the syscall
 *              guard's wrapper of read$NOCANCEL / write$NOCANCEL, which
 *              libsystem_c's __sread / __swrite call, pins the buffer it is
 *              handed (PinSys) before the kernel call, so whatever allocated
 *              the buffer earlier in the call, it is pinned before Block.
 *   Then glibc: allocate if still none (Alloc), enter read() and block
 *   (Block), the data arrives at any later time and the kernel copies it
 *   into the buffer (Copy: fails if prot # "RW"), unpin, return.
 * Compressor: Reclaim any page with no pin (prot := "NONE").
 * App: a user-mode access by another thread restores the page (Touch).
 *
 * Invariant NoEFault: no kernel copy into a non-writable buffer.
 *   _warm_buggy.cfg     Entry touches, Block, Reclaim, Copy: EFAULT
 *   _pinlazy_buggy.cfg  first call: Alloc on a reclaimed page inside the
 *                       call, Block, Copy: EFAULT
 *   _pinalloc_fixed.cfg no error
 *   _pinsys_fixed.cfg   no error (macOS master was _warm_buggy: its stdio
 *                       wrappers and the per-tick warm of stdin / stdout /
 *                       stderr only touched the buffer)
 *)
EXTENDS Naturals

CONSTANTS Mode,    \* "warm" | "pinlazy" | "pinalloc" | "pinsys"
          Rounds   \* calls on the stream

VARIABLES buf,     \* "none" | "page"
          prot,    \* "RW" | "NONE"
          pins,    \* 0..1
          pc,      \* "idle" | "entered" | "blocked" | "done"
          held,    \* this call holds a pin
          calls,   \* calls started
          efault   \* ghost: a kernel copy failed

vars == << buf, prot, pins, pc, held, calls, efault >>

Init == buf = "none" /\ prot = "RW" /\ pins = 0 /\ pc = "idle" /\ held = FALSE /\ calls = 0 /\ efault = FALSE

\* Wrapper entry.
Entry == pc = "idle" /\ calls < Rounds /\ calls' = calls + 1 /\ pc' = "entered"
    /\ UNCHANGED efault
    /\ (CASE Mode = "warm" ->
              /\ prot' = (IF buf = "page" THEN "RW" ELSE prot)
              /\ UNCHANGED << buf, pins, held >>
         [] Mode = "pinlazy" ->
              (IF buf = "page" THEN pins' = pins + 1 /\ prot' = "RW" /\ held' = TRUE /\ UNCHANGED buf
               ELSE UNCHANGED << buf, prot, pins, held >>)
         [] Mode = "pinalloc" ->
              \* allocate (on a page in any state), then pin and settle it
              /\ buf' = "page" /\ pins' = pins + 1 /\ prot' = "RW" /\ held' = TRUE
         [] Mode = "pinsys" -> UNCHANGED << buf, prot, pins, held >>)

\* pinsys: the read$NOCANCEL / write$NOCANCEL wrapper pins the buffer the
\* kernel call is given, then makes the call.
PinSys == Mode = "pinsys" /\ pc = "entered" /\ buf = "page" /\ ~held
    /\ pins' = pins + 1 /\ prot' = "RW" /\ held' = TRUE
    /\ UNCHANGED << buf, pc, calls, efault >>

\* glibc allocates the buffer inside the call (no pin taken).
Alloc == pc = "entered" /\ buf = "none" /\ buf' = "page" /\ prot' \in {"RW", "NONE"}
    /\ UNCHANGED << pins, pc, held, calls, efault >>

Block == pc = "entered" /\ buf = "page" /\ (Mode = "pinsys" => held) /\ pc' = "blocked" /\ UNCHANGED << buf, prot, pins, held, calls, efault >>

\* The data arrives; the kernel copies it into the buffer; the call returns.
Copy == pc = "blocked" /\ efault' = (efault \/ prot # "RW")
    /\ pc' = "idle"
    /\ pins' = (IF held THEN pins - 1 ELSE pins) /\ held' = FALSE
    /\ UNCHANGED << buf, prot, calls >>

Reclaim == buf = "page" /\ pins = 0 /\ prot = "RW" /\ prot' = "NONE"
    /\ UNCHANGED << buf, pins, pc, held, calls, efault >>

Touch == buf = "page" /\ prot = "NONE" /\ prot' = "RW"
    /\ UNCHANGED << buf, pins, pc, held, calls, efault >>

\* Terminal: all calls made (stuttering, so TLC's deadlock check passes).
Finished == calls = Rounds /\ pc = "idle" /\ UNCHANGED vars

Next == Entry \/ Alloc \/ PinSys \/ Block \/ Copy \/ Reclaim \/ Touch \/ Finished
Spec == Init /\ [][Next]_vars

TypeOK == buf \in {"none", "page"} /\ prot \in {"RW", "NONE"} /\ pins \in 0..1
          /\ pc \in {"idle", "entered", "blocked"} /\ held \in BOOLEAN
          /\ calls \in 0..Rounds /\ efault \in BOOLEAN
PinCount == pins = IF held THEN 1 ELSE 0
\* While the kernel may copy into the buffer, it is writable.
BlockedWritable == pc = "blocked" => prot = "RW"
NoEFault == ~efault
=============================================================================
