--------------------------- MODULE SmashAltStackPin ---------------------------
(*
 * Alternate signal stacks in smash's heap (smash_heap.h AltStackPins /
 * sigaltstackPinned; the sigaltstack interposers).
 *
 * The kernel writes the frame of every SA_ONSTACK signal (smash's own fault
 * signal included) onto the thread's registered alternate stack. That write
 * is kernel-mode: on a page smash compressed it fails and the kernel kills
 * the process (SIGSEGV, SI_KERNEL). An app's malloc'd alternate stack (Ruby:
 * one per thread) is smash heap memory and cold until a signal arrives.
 *
 * One thread registers stack A, replaces it by stack B, then disables it.
 * The compressor may compress any unpinned stack at any time (a pin settles
 * the page: resident, not compressed, and keeps it so). A signal may arrive
 * at any time; it is delivered on the registered stack.
 *
 * Variant (the thread's program):
 *   "nopin"      master: register / replace / disable, no pins;
 *   "unpinfirst" pins, but the old stack is unpinned BEFORE the new one is
 *                registered (and the new one pinned after);
 *   "fixed"      pin the new stack, register it, then unpin the old one.
 *
 * TLC (run with -deadlock: the program terminates):
 *   SmashAltStackPin_nopin_buggy.cfg       -> NoFatalSignal violated
 *   SmashAltStackPin_unpinfirst_buggy.cfg  -> NoFatalSignal violated
 *   SmashAltStackPin_fixed.cfg             -> No error
 *)
EXTENDS Naturals, Sequences

CONSTANT Variant

Stacks == {"A", "B"}

\* Ops: <<"pin", s>>, <<"unpin", s>>, <<"reg", s>>, <<"dis", "-">>
Prog ==
  CASE Variant = "nopin" ->
         << <<"reg", "A">>, <<"reg", "B">>, <<"dis", "-">> >>
    [] Variant = "unpinfirst" ->
         << <<"pin", "A">>, <<"reg", "A">>,
            <<"unpin", "A">>, <<"reg", "B">>, <<"pin", "B">>,
            <<"unpin", "B">>, <<"dis", "-">> >>
    [] Variant = "fixed" ->
         << <<"pin", "A">>, <<"reg", "A">>,
            <<"pin", "B">>, <<"reg", "B">>, <<"unpin", "A">>,
            <<"dis", "-">>, <<"unpin", "B">> >>

VARIABLES pc, reg, pins, comp, killed

vars == <<pc, reg, pins, comp, killed>>

Init == /\ pc = 1
        /\ reg = "none"
        /\ pins = [s \in Stacks |-> 0]
        /\ comp \in [Stacks -> BOOLEAN]   \* malloc'd memory may already be cold
        /\ killed = FALSE

Step == /\ ~killed /\ pc <= Len(Prog)
        /\ LET op == Prog[pc][1]
               s  == Prog[pc][2]
           IN CASE op = "pin" ->
                     /\ pins' = [pins EXCEPT ![s] = @ + 1]
                     /\ comp' = [comp EXCEPT ![s] = FALSE]   \* settled
                     /\ UNCHANGED reg
                [] op = "unpin" ->
                     /\ pins' = [pins EXCEPT ![s] = @ - 1]
                     /\ UNCHANGED <<reg, comp>>
                [] op = "reg" ->
                     /\ reg' = s
                     /\ UNCHANGED <<pins, comp>>
                [] op = "dis" ->
                     /\ reg' = "none"
                     /\ UNCHANGED <<pins, comp>>
        /\ pc' = pc + 1
        /\ UNCHANGED killed

\* The compressor never compresses a pinned page.
Compress(s) == /\ ~killed /\ pins[s] = 0 /\ ~comp[s]
               /\ comp' = [comp EXCEPT ![s] = TRUE]
               /\ UNCHANGED <<pc, reg, pins, killed>>

\* Any SA_ONSTACK signal: the kernel writes its frame on the registered stack.
Signal == /\ ~killed /\ reg # "none"
          /\ killed' = comp[reg]
          /\ UNCHANGED <<pc, reg, pins, comp>>

Next == Step \/ (\E s \in Stacks : Compress(s)) \/ Signal

Spec == Init /\ [][Next]_vars

NoFatalSignal == ~killed

\* The registered stack is pinned (and therefore resident).
RegisteredPinned == reg # "none" => pins[reg] > 0 /\ ~comp[reg]

\* Pins are balanced once the program ends.
PinsReleased == pc > Len(Prog) => \A s \in Stacks : pins[s] = 0
=============================================================================
