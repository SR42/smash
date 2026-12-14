---------------------- MODULE SmashRestoreThirdParty ----------------------
(*
 * SmashRestoreThirdParty -- a restore performed by a THIRD PARTY while the
 * page's owner runs unlocked.
 *
 * SmashRestoreRace models a fault handler restoring a page while readers
 * load from it. Since then smash restores COMPRESSED pages from several
 * threads that are neither the faulting thread nor the page's owner, each
 * holding only the per-page lock:
 *   - adaptive prefetch (prefetchAfterFault -> prefetchPage, tryLock, up to
 *     8 pages/direction, across spans and large-allocation interiors;
 *     compressor_thread.h ~4214-4330),
 *   - the kill-switch drain (makeInert -> restoreCompressedLocked, ~7032-7118),
 *   - drainAllForShutdown (~8966),
 *   - the futex-waiter scan (pinWaitIndex -> settlePinnedLocked, ~10627-10828).
 * The OWNER of data on the page (any app thread) does plain loads/stores and
 * takes no lock; it only enters the handler (and waits for the page lock) if
 * its access faults.
 *
 * All of them funnel through restorePageContents (~5307-5404), whose
 * mechanism is platform-dependent:
 *   Linux uffd page    : UFFDIO_COPY (atomic install of a MISSING page), or
 *                        for a PROT_NONE'd uffd page copy-THEN-mprotect(RW)
 *   Linux classic      : pwrite(/proc/self/mem) while PROT_NONE, THEN mprotect(RW)
 *   Linux fallback /   : commitPages = mprotect(RW) THEN memcpy  ("split")
 *   macOS / non-Linux
 *
 * Variant (constant Restore):
 *   "split"   -- mprotect(RW) then memcpy: the shipped macOS path.
 *   "procmem" -- populate while inaccessible, then mprotect(RW): Linux
 *                /proc/self/mem and the PROT_NONE uffd page; the same
 *                abstraction covers the candidate macOS fix "alias-write"
 *                (write through a second RW mapping of the same memory
 *                object while the user mapping stays PROT_NONE).
 *   "alias"   -- PR #156's exact macOS ordering: writeViaAlias (mach_vm_remap
 *                copy=FALSE alias, memcpy into it, unmap) while the page stays
 *                PROT_NONE, then protectPages(RW); if that mprotect fails the
 *                function returns false and the caller leaves the page
 *                COMPRESSED (blob intact) so the access re-faults. Alias
 *                creation assumed to succeed.
 *   "alias_fallback" -- #156 including its fallback: if mach_vm_remap fails
 *                (nondeterministic here) it warns once and takes the old
 *                commit-then-copy path. Residual risk only.
 *   "swap"    -- build the page in a private buffer, then atomically replace
 *                the inaccessible mapping with it (UFFDIO_COPY; candidate
 *                macOS fix "private-page swap", e.g. mach_vm_remap /
 *                mmap(MAP_FIXED) of a prepared page over the PROT_NONE one).
 *
 * Backing (constant): what a load returns from the inaccessible page's frame
 *   "kept"    -- the frame still holds the compress-time bytes. MEASURED on
 *                macOS 26 / arm64 (16 KiB pages): MADV_FREE_REUSABLE on a
 *                PROT_NONE or PROT_READ page fails with EPERM and the bytes
 *                stay (tmp/formal/macos/madv_probe.c), and Phase B and the
 *                sweeper mprotect(PROT_NONE) BEFORE decommitPages.
 *   "dropped" -- the frame was decommitted (Linux MADV_DONTNEED: zeros).
 *
 * Safety:
 *   NoStaleRead  -- every completed owner load returns the owner's logical
 *                   value (its last store, or the restored value).
 *   NoLostWrite  -- a completed owner store is never overwritten by a restore.
 *)
EXTENDS Integers, TLC

CONSTANTS Restore, Backing, MaxCycles, MaxOwnerOps, Restorers

VARIABLES
    st,        \* "ACTIVE" | "COMPRESSED"
    acc,       \* "RW" | "NONE"
    frame,     \* value a load returns from the page's frame
    logical,   \* the owner's view of the page's value
    blob,      \* compressed copy (value) or -1
    priv,      \* "swap": private staging buffer, -1 = none
    lock,      \* "free" | restorer id | "owner"
    stale,     \* ghost: an owner load returned /= logical
    lostw,     \* ghost: a completed owner store was overwritten by a restore
    wrote,     \* ghost: the owner completed a store since the blob was made
    pc, cycles, oops, nextv

vars == <<st, acc, frame, logical, blob, priv, lock, stale, lostw, wrote,
          pc, cycles, oops, nextv>>
Procs == Restorers \cup {"owner", "comp"}

Init == /\ st = "ACTIVE" /\ acc = "RW" /\ frame = 1 /\ logical = 1
        /\ blob = -1 /\ priv = -1 /\ lock = "free"
        /\ stale = FALSE /\ lostw = FALSE /\ wrote = FALSE
        /\ pc = [p \in Procs |-> IF p = "owner" THEN "OIdle"
                                 ELSE IF p = "comp" THEN "CIdle" ELSE "RIdle"]
        /\ cycles = 0 /\ oops = 0 /\ nextv = 2

\* ----------------------------------------------------------- compressor --
\* Compress-side ordering is assumed correct (SmashShadowReclaim /
\* SmashRestoreRace): blob := logical, PROT_NONE, frame kept or dropped.
Compress == /\ pc["comp"] = "CIdle" /\ cycles < MaxCycles
            /\ st = "ACTIVE" /\ lock = "free"
            /\ blob' = logical /\ st' = "COMPRESSED" /\ acc' = "NONE"
            /\ frame' = IF Backing = "dropped" THEN 0 ELSE frame
            /\ cycles' = cycles + 1 /\ wrote' = FALSE
            /\ UNCHANGED <<logical, priv, lock, stale, lostw, pc, oops, nextv>>

\* ------------------------------------------------------------ restorers --
\* A restorer (prefetch / makeInert / shutdown drain / waiter scan, or
\* another thread's fault handler) restores the page under its lock.
RLock(r) == /\ pc[r] = "RIdle" /\ st = "COMPRESSED" /\ lock = "free"
            /\ lock' = r
            /\ pc' = [pc EXCEPT ![r] = CASE Restore = "split"   -> "RProtect"
                                         [] Restore = "procmem" -> "RWrite"
                                         [] Restore = "swap"    -> "RBuild"
                                         [] Restore \in {"alias", "alias_fallback"} -> "RAlias"]
            /\ UNCHANGED <<st, acc, frame, logical, blob, priv, stale, lostw,
                           wrote, cycles, oops, nextv>>

\* split, step 1: commitPages -> PROT_RW. The page is now accessible.
RProtect(r) == /\ pc[r] = "RProtect"
               /\ acc' = "RW"
               /\ pc' = [pc EXCEPT ![r] = "RCopy"]
               /\ UNCHANGED <<st, frame, logical, blob, priv, lock, stale, lostw,
                              wrote, cycles, oops, nextv>>
\* split, step 2: memcpy(page, decompressed). Overwrites whatever is there.
RCopy(r) == /\ pc[r] = "RCopy"
            /\ lostw' = (lostw \/ wrote)
            /\ frame' = blob
            /\ pc' = [pc EXCEPT ![r] = "RFinish"]
            /\ UNCHANGED <<logical, st, acc, blob, priv, lock, stale, wrote, cycles, oops, nextv>>

\* procmem / alias, step 1: bytes land while the page is still PROT_NONE.
RWrite(r) == /\ pc[r] = "RWrite"
             /\ lostw' = (lostw \/ wrote)
             /\ frame' = blob
             /\ pc' = [pc EXCEPT ![r] = "RUnprot"]
             /\ UNCHANGED <<logical, st, acc, blob, priv, lock, stale, wrote, cycles, oops, nextv>>
\* procmem / alias, step 2: mprotect(RW).
RUnprot(r) == /\ pc[r] = "RUnprot"
              /\ acc' = "RW"
              /\ pc' = [pc EXCEPT ![r] = "RFinish"]
              /\ UNCHANGED <<st, frame, logical, blob, priv, lock, stale, lostw,
                             wrote, cycles, oops, nextv>>

\* alias (#156): writeViaAlias. Success: the bytes land through the alias
\* while the user mapping is still PROT_NONE. Failure (alias_fallback only):
\* fall back to commit-then-copy (split).
RAlias(r) == /\ pc[r] = "RAlias"
             /\ \/ /\ lostw' = (lostw \/ wrote)
                   /\ frame' = blob
                   /\ pc' = [pc EXCEPT ![r] = "RAliasProt"]
                \/ /\ Restore = "alias_fallback"
                   /\ pc' = [pc EXCEPT ![r] = "RProtect"]
                   /\ UNCHANGED <<lostw, frame>>
             /\ UNCHANGED <<logical, st, acc, blob, priv, lock, stale, wrote, cycles, oops, nextv>>
\* alias: protectPages(RW). On failure the page stays PROT_NONE with its
\* bytes in place; restorePageContents returns false and the caller keeps it
\* COMPRESSED with the blob (handleFault: leave COMPRESSED, unlock, re-fault).
RAliasProt(r) == /\ pc[r] = "RAliasProt"
                 /\ \/ /\ acc' = "RW" /\ pc' = [pc EXCEPT ![r] = "RFinish"] /\ lock' = lock
                    \/ /\ acc' = acc /\ lock' = "free" /\ pc' = [pc EXCEPT ![r] = "RIdle"]
                 /\ UNCHANGED <<st, frame, logical, blob, priv, stale, lostw, wrote, cycles, oops, nextv>>

\* swap, step 1: decompress into a private page (no effect on the user page).
RBuild(r) == /\ pc[r] = "RBuild"
             /\ priv' = blob
             /\ pc' = [pc EXCEPT ![r] = "RInstall"]
             /\ UNCHANGED <<st, acc, frame, logical, blob, lock, stale, lostw,
                            wrote, cycles, oops, nextv>>
\* swap, step 2: atomically replace the inaccessible mapping.
RInstall(r) == /\ pc[r] = "RInstall"
               /\ lostw' = (lostw \/ wrote)
               /\ frame' = priv /\ acc' = "RW" /\ priv' = -1
               /\ pc' = [pc EXCEPT ![r] = "RFinish"]
               /\ UNCHANGED <<logical, st, blob, lock, stale, wrote, cycles, oops, nextv>>

\* Release the blob, publish ACTIVE, unlock.
RFinish(r) == /\ pc[r] = "RFinish"
              /\ st' = "ACTIVE" /\ blob' = -1 /\ lock' = "free"
              /\ pc' = [pc EXCEPT ![r] = "RIdle"]
              /\ UNCHANGED <<acc, frame, logical, priv, stale, lostw, wrote,
                             cycles, oops, nextv>>

Restorer(r) == RLock(r) \/ RProtect(r) \/ RCopy(r) \/ RWrite(r) \/ RUnprot(r)
               \/ RBuild(r) \/ RInstall(r) \/ RFinish(r) \/ RAlias(r) \/ RAliasProt(r)

\* ---------------------------------------------------------------- owner --
\* Plain load/store, no lock. On an inaccessible page it faults: waits for
\* the page lock, restores the page itself if still COMPRESSED (same
\* mechanism; modeled atomic here -- its own window is the restorers'), and
\* retries.
OStore == /\ pc["owner"] = "OIdle" /\ oops < MaxOwnerOps /\ acc = "RW"
          /\ frame' = nextv /\ logical' = nextv /\ nextv' = nextv + 1
          /\ wrote' = TRUE
          /\ oops' = oops + 1
          /\ UNCHANGED <<st, acc, blob, priv, lock, stale, lostw, pc, cycles>>
OLoad == /\ pc["owner"] = "OIdle" /\ oops < MaxOwnerOps /\ acc = "RW"
         /\ stale' = (stale \/ frame /= logical)
         /\ oops' = oops + 1
         /\ UNCHANGED <<st, acc, frame, logical, blob, priv, lock, lostw, wrote,
                        pc, cycles, nextv>>
OFault == /\ pc["owner"] = "OIdle" /\ oops < MaxOwnerOps /\ acc = "NONE"
          /\ lock = "free"
          /\ lock' = "owner"
          /\ pc' = [pc EXCEPT !["owner"] = "OHandle"]
          /\ UNCHANGED <<st, acc, frame, logical, blob, priv, stale, lostw, wrote,
                         cycles, oops, nextv>>
OHandle == /\ pc["owner"] = "OHandle"
           /\ IF st = "COMPRESSED"
                THEN /\ frame' = blob /\ acc' = "RW"
                     /\ st' = "ACTIVE" /\ blob' = -1
                ELSE /\ acc' = "RW" /\ UNCHANGED <<frame, st, blob>>
           /\ lock' = "free"
           /\ pc' = [pc EXCEPT !["owner"] = "OIdle"]
           /\ UNCHANGED <<logical, priv, stale, lostw, wrote, cycles, oops, nextv>>
Owner == OStore \/ OLoad \/ OFault \/ OHandle

Next == \/ Compress \/ Owner \/ (\E r \in Restorers : Restorer(r))
Spec == Init /\ [][Next]_vars

NoStaleRead == ~stale
NoLostWrite == ~lostw
\* Inductive core for the fixed variants (SmashRestoreThirdParty.lean):
\* an accessible page's frame is the logical value.
AccessibleCoherent == acc = "RW" => frame = logical
=============================================================================
