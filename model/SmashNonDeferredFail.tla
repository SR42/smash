----------------------- MODULE SmashNonDeferredFail -----------------------
(*
 * compressPage, NON-deferred standard path (SMASH_DEFERRED_RECLAIM=0, not
 * the default), the three exits that give up on a page after the snapshot
 * (compressor_thread.h at 84f0bb9):
 *   ratio gate   3548-3592:  if (!deferred) { if (!protectPages(RW))
 *                              remapPages(RW); memcpy(page, page_buf); }
 *   store full   3614-3624:  same write-back
 *   FixAv        3739-3748:  protectPages(NONE) fails AND remapPages(NONE)
 *                            fails -> same write-back
 * Before them: unlock; mprotect(PROT_READ); lock; (membarrier); memcpy
 * snapshot; verify; zeroFreeSlots(page_buf) (bitmap read, no slab lock).
 * The page lock is held from the relock to the exit's unlock, so a FAULTING
 * app access waits; but once the exit makes the page PROT_RW, a store from
 * any thread lands without faulting -- and the write-back memcpy then
 * overwrites it with the snapshot. The slab's takeSlot runs under the slab
 * lock only (span.h:394), so a slot can be handed out after zeroFreeSlots
 * read it as free; its new owner's first store in the window is zeroed.
 * remapPages (MAP_FIXED anonymous) is destructive: a fresh zero page.
 *
 * Variant:
 *   "writeback" -- the code: protect RW (or destructive remap RW), then
 *                  memcpy the snapshot.                         (BUGGY)
 *   "handback167" -- MERGED fix (#167, 44f55add, handBackSnapshotPage):
 *                  protectPages(RW) and nothing else; if that mprotect fails
 *                  the page stays PROT_READ (a store faults and handleFault's
 *                  ACTIVE case retries). No snapshot copy, no remapPages.
 *   "fixed"     -- the audit's proposed fix: the page was never decommitted on these
 *                  paths, so a successful protect RW needs NO copy; only
 *                  after a destructive remap, which is kept PROT_NONE, the
 *                  snapshot is populated while inaccessible (the
 *                  /proc/self/mem path), and only then made RW.
 *
 * Invariants:
 *   AccessibleCoherent -- an accessible page holds every allocated,
 *                         written slot's last stored value;
 *   NoLostWrite        -- ghost: no completed store was later overwritten.
 *)
EXTENDS Integers, FiniteSets

CONSTANTS Slots, Vals, Variant, MaxOps, MaxComp

U == -9
VARIABLES acc, mem, snap, free, logical, cpc, cs, ops, comps, lostw, zeroedNew
vars == <<acc, mem, snap, free, logical, cpc, cs, ops, comps, lostw, zeroedNew>>

NS == Cardinality(Slots)
SlotSeq == CHOOSE f \in [1..NS -> Slots] : \A i, j \in 1..NS : i /= j => f[i] /= f[j]
Zero == [s \in Slots |-> 0]
Def(s) == ~free[s] /\ logical[s] /= U

Init == /\ acc = "RW" /\ mem = Zero /\ snap = Zero
        /\ free = [s \in Slots |-> TRUE] /\ logical = [s \in Slots |-> U]
        /\ cpc = "Idle" /\ cs = 1 /\ ops = 0 /\ comps = 0 /\ lostw = FALSE
        /\ zeroedNew = FALSE

\* ---- app: no page lock ----
Alloc == /\ ops < MaxOps
         /\ \E s \in Slots : free[s] /\ free' = [free EXCEPT ![s] = FALSE]
                           /\ logical' = [logical EXCEPT ![s] = U]
         /\ ops' = ops + 1
         /\ UNCHANGED <<acc, mem, snap, cpc, cs, comps, lostw, zeroedNew>>
Free == /\ ops < MaxOps
        /\ \E s \in Slots : ~free[s] /\ free' = [free EXCEPT ![s] = TRUE]
        /\ ops' = ops + 1
        /\ UNCHANGED <<acc, mem, snap, logical, cpc, cs, comps, lostw, zeroedNew>>
Write == /\ ops < MaxOps /\ acc = "RW"
         /\ \E s \in Slots, v \in Vals :
              /\ ~free[s]
              /\ mem' = [mem EXCEPT ![s] = v] /\ logical' = [logical EXCEPT ![s] = v]
         /\ ops' = ops + 1
         /\ UNCHANGED <<acc, snap, free, cpc, cs, comps, lostw, zeroedNew>>
\* A faulting access waits for the page lock (held while cpc /= "Idle"),
\* then handleFault's ACTIVE case makes the page writable.
Fault == /\ cpc = "Idle" /\ acc /= "RW"
         /\ acc' = "RW"
         /\ UNCHANGED <<mem, snap, free, logical, cpc, cs, ops, comps, lostw, zeroedNew>>

\* ---- compressor ----
CU0 == <<free, logical, ops>>
CU == <<free, logical, ops, zeroedNew>>
CStart == /\ cpc = "Idle" /\ comps < MaxComp /\ acc = "RW"
          /\ acc' = "RO" /\ cpc' = "Snap" /\ comps' = comps + 1
          /\ UNCHANGED <<mem, snap, cs, lostw, CU>>
CSnap == /\ cpc = "Snap" /\ snap' = mem /\ cs' = 1 /\ cpc' = "Zero"
         /\ UNCHANGED <<acc, mem, comps, lostw, CU>>
CZero == /\ cpc = "Zero"
         /\ LET s == SlotSeq[cs] IN snap' = IF free[s] THEN [snap EXCEPT ![s] = 0] ELSE snap
         /\ IF cs < NS THEN cs' = cs + 1 /\ cpc' = cpc
                       ELSE cs' = cs /\ cpc' = "Exit"
         /\ UNCHANGED <<acc, mem, comps, lostw, CU>>
\* Any of the three failure exits (ratio / store / FixAv double failure);
\* from here they are identical. protectPages(RW) may fail (VMA cap).
CExit == /\ cpc = "Exit"
         /\ \/ /\ acc' = "RW" /\ mem' = mem                    \* protect RW ok
               /\ cpc' = IF Variant = "writeback" THEN "Copy" ELSE "Idle"
            \/ /\ Variant = "writeback"                        \* remapPages(RW): zero page, RW
               /\ acc' = "RW" /\ mem' = Zero /\ cpc' = "Copy"
            \/ /\ Variant = "fixed"                            \* remap kept PROT_NONE
               /\ acc' = "NONE" /\ mem' = Zero /\ cpc' = "Populate"
            \/ /\ Variant = "handback167"                      \* #167: mprotect(RW) failed:
               /\ acc' = acc /\ mem' = mem /\ cpc' = "Idle"     \* stays PROT_READ, no copy, no remap
         /\ UNCHANGED <<snap, cs, comps, lostw, CU>>
\* writeback: memcpy(page, page_buf) over a writable page.
CCopy == /\ cpc = "Copy"
         /\ lostw' = (lostw \/ \E s \in Slots : Def(s) /\ mem[s] = logical[s] /\ snap[s] /= logical[s])
         \* the specific sub-case: a slot handed out (takeSlot, no page lock) after
         \* zeroFreeSlots read it as free, then written in the window, is zeroed.
         /\ zeroedNew' = (zeroedNew \/ \E s \in Slots : Def(s) /\ mem[s] = logical[s] /\ snap[s] = 0)
         /\ mem' = snap /\ cpc' = "Idle"
         /\ UNCHANGED <<acc, snap, cs, comps, CU0>>
\* fixed: populate while inaccessible, then unprotect.
CPopulate == /\ cpc = "Populate" /\ mem' = snap /\ cpc' = "Unprot"
             /\ UNCHANGED <<acc, snap, cs, comps, lostw, CU>>
CUnprot == /\ cpc = "Unprot" /\ acc' = "RW" /\ cpc' = "Idle"
           /\ UNCHANGED <<mem, snap, cs, comps, lostw, CU>>

Next == Alloc \/ Free \/ Write \/ Fault \/ CStart \/ CSnap \/ CZero \/ CExit
        \/ CCopy \/ CPopulate \/ CUnprot
Spec == Init /\ [][Next]_vars

AccessibleCoherent == acc \in {"RW", "RO"} => \A s \in Slots : Def(s) => mem[s] = logical[s]
NoLostWrite == ~lostw
NoZeroedNewSlot == ~zeroedNew   \* Vals exclude 0: snap[s] = 0 on a defined slot means it was masked as free
\* While the compressor holds the page after zeroFreeSlots, the snapshot is
\* the data of every defined slot (writes are blocked by PROT_READ).
SnapCoherent == cpc \in {"Exit", "Populate"} => \A s \in Slots : Def(s) => snap[s] = logical[s]
=============================================================================
