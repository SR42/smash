-------------------------- MODULE SmashTrimHandoff --------------------------
(*
 * CompressStore::trim() with the lock dropped between chunks and handed to a
 * waiting store/release (src/compress/compress_store.h, trimShardChunked /
 * trimBinChunked / trimHandOff). Companion: model/SmashTrimHandoff.lean.
 *
 * One region of a shard, three pages, two free-list bins. The free lists are
 * sequences of slots (head first); a slot has a header page (where its
 * FreeNode {size, next} is written) and the pages it covers.
 *
 *   page 1: live blob L, free slot k (bin 1), the header of free slot a
 *   page 2: the tail of a; dead (no live blob)
 *   page 3: free slots c, d (bin 1); dead
 *   a (bin 2) can be split by a store: u (its first part, on page 1) becomes
 *   live and the remainder r, whose header lands exactly at the start of
 *   page 2, is pushed on bin 1.
 *
 * The trim pass (one actor, the compressor thread):
 *   snapshot   cand := the dead pages                        (one hold)
 *   walk       bin 1 then bin 2; each hold looks at ONE node after the
 *              cursor (the last kept node, or the head): a node whose header
 *              is on a candidate page is unlinked, any other becomes the
 *              cursor. Before using the cursor it checks the bin's
 *              generation (here: `dirty`, set when someone else unlinks a
 *              node of that bin while the lock was dropped) and restarts the
 *              bin from the head if it changed; after MaxRestarts restarts it
 *              gives up the region (cand := {}).
 *   decommit   one candidate page per hold.
 * One node per hold has every interleaving of the code's 128 nodes / 16
 * runs per hold, so the code's behaviours are a subset of the model's.
 *
 * Store / release (one client thread): each is one atomic step under the
 * shard lock (lockShard: tryLock, else take a ticket (arrivals++) / lock /
 * served++; `waiters` = arrivals - served). A waiting client may be off a
 * CPU ("waitoff": it yielded in Spinlock::lockSlow, or was preempted); it
 * can only take the lock while on one.
 *   StorePop(s)  a free slot s is taken whole: unlinked (bin_gen++), live;
 *                accountSlot -> clearDead clears cand for its pages.
 *   StoreSplit   a is taken, u is live, r is pushed (pushFree clears cand
 *                for r's header page).
 *   Release(s)   s live -> pushed on its bin (pushFree).
 * Handoff: the trimmer takes the lock only when every ticket it saw is
 * served (waiters = 0), whether or not the waiter is on a CPU.
 *
 * Variant:
 *   "fixed"       the code.
 *   "nocleardead" clearDead does not clear the candidate bit: a slot stored
 *                 on a candidate page after the snapshot is decommitted live.
 *   "nopushclear" pushFree does not clear it: the split remainder's header
 *                 lands on a candidate page of a bin already walked.
 *   "nogen"       no generation check: the walk resumes from a cursor node a
 *                 store has since taken (following a live blob's bytes).
 *   "nohandoff"   the trimmer re-acquires while a release waits.
 *   "spinonly"    the first handoff (PR #195 as opened): the trimmer waited
 *                 only while it spun, so a waiter off a CPU was not waited
 *                 for (the spin ran out) and the trimmer re-acquired.
 *
 * Invariants:
 *   NoLiveOnGone    no live slot covers a decommitted page
 *   NoHeaderOnGone  no free-list node's header is on a decommitted page
 *   NoStaleResume   the walk never resumes from a node not in its bin
 *   WaitBound       a waiting store/release waits for at most one trim hold
 *
 * Not modeled: resetRegion (a region emptied mid-pass; it clears cand and
 * bumps every bin_gen), several regions, and the handoff's time cap
 * (kTrimHandoffMaxNs = 20 ms: after it the trimmer takes the lock anyway, so
 * WaitBound holds only for waiters that get a CPU within 20 ms).
 *
 * TLC (with -deadlock: terminating, Passes passes):
 *   _fixed.cfg            no error
 *   _nocleardead_buggy    NoLiveOnGone violated
 *   _nopushclear_buggy    NoHeaderOnGone violated
 *   _nogen_buggy          NoStaleResume violated
 *   _nohandoff_buggy      WaitBound violated
 *   _spinonly_buggy       WaitBound violated (waiter off CPU, trimmer re-acquires)
 *)
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS Variant, MaxRestarts, Passes

Pages == {1, 2, 3}
Slots == {"L", "k", "c", "d", "a", "u", "r"}
Bins  == {1, 2}
None  == "none"

Hdr == [s \in Slots |-> CASE s = "L" -> 1 [] s = "k" -> 1 [] s = "c" -> 3
                          [] s = "d" -> 3 [] s = "a" -> 1 [] s = "u" -> 1
                          [] s = "r" -> 2]
Cover == [s \in Slots |-> CASE s = "L" -> {1} [] s = "k" -> {1} [] s = "c" -> {3}
                            [] s = "d" -> {3} [] s = "a" -> {1, 2}
                            [] s = "u" -> {1} [] s = "r" -> {2}]
BinOf == [s \in Slots |-> IF s = "a" THEN 2 ELSE 1]

VARIABLES
    status,    \* slot -> "live" | "free" | "absent" | "dropped" (unlinked by trim)
    bins,      \* bin -> sequence of free slots, head first
    dirty,     \* bin -> BOOLEAN: unlinked by someone else since the trimmer's last hold
    gone,      \* decommitted pages
    cand,      \* this pass's candidate pages
    lock,      \* "free" | "trim"
    tpc,       \* "idle" | "snap" | "walk" | "decommit" | "done"
    tb,        \* bin being walked
    cursor,    \* last kept node of bin tb, or None
    restarts,
    passes,
    cpc,       \* client: "idle" | "wait" (on a CPU) | "waitoff" (off one)
    waiters,
    waitHolds, \* trim holds overlapping the current wait
    stale      \* ghost: the walk followed a node no longer in its bin

vars == << status, bins, dirty, gone, cand, lock, tpc, tb, cursor, restarts,
           passes, cpc, waiters, waitHolds, stale >>

InSeq(sq, x) == \E i \in 1..Len(sq) : sq[i] = x
Remove(sq, x) == SelectSeq(sq, LAMBDA y : y # x)
NextAfter(sq, x) ==
    LET i == CHOOSE j \in 1..Len(sq) : sq[j] = x
    IN IF i = Len(sq) THEN None ELSE sq[i + 1]
Push(bs, s) == [bs EXCEPT ![BinOf[s]] = <<s>> \o @]

Init ==
    /\ status = [s \in Slots |-> CASE s = "L" -> "live"
                                   [] s \in {"u", "r"} -> "absent"
                                   [] OTHER -> "free"]
    /\ bins = [b \in Bins |-> IF b = 1 THEN <<"k", "c", "d">> ELSE <<"a">>]
    /\ dirty = [b \in Bins |-> FALSE]
    /\ gone = {}
    /\ cand = {}
    /\ lock = "free"
    /\ tpc = "idle"
    /\ tb = 1
    /\ cursor = None
    /\ restarts = 0
    /\ passes = 0
    /\ cpc = "idle"
    /\ waiters = 0
    /\ waitHolds = 0
    /\ stale = FALSE

\* ---- store / release: one atomic step each, under the lock ----------------

ClearOnLive(ps) == IF Variant = "nocleardead" THEN cand ELSE cand \ ps
ClearOnPush(p)  == IF Variant = "nopushclear" THEN cand ELSE cand \ {p}

StorePop(s) ==
    /\ status[s] = "free" /\ InSeq(bins[BinOf[s]], s)
    /\ status' = [status EXCEPT ![s] = "live"]
    /\ bins' = [bins EXCEPT ![BinOf[s]] = Remove(@, s)]
    /\ dirty' = [dirty EXCEPT ![BinOf[s]] = TRUE]
    /\ gone' = gone \ Cover[s]          \* the store writes the blob (faults zeros in)
    /\ cand' = ClearOnLive(Cover[s])

StoreSplit ==
    /\ status["a"] = "free" /\ InSeq(bins[2], "a")
    /\ status' = [status EXCEPT !["a"] = "absent", !["u"] = "live", !["r"] = "free"]
    /\ bins' = Push([bins EXCEPT ![2] = Remove(@, "a")], "r")
    /\ dirty' = [dirty EXCEPT ![2] = TRUE]
    /\ gone' = (gone \ Cover["u"]) \ {Hdr["r"]}
    /\ cand' = LET c1 == ClearOnLive(Cover["u"])
               IN IF Variant = "nopushclear" THEN c1 ELSE c1 \ {Hdr["r"]}

Release(s) ==
    /\ status[s] = "live"
    /\ status' = [status EXCEPT ![s] = "free"]
    /\ bins' = Push(bins, s)
    /\ gone' = gone \ {Hdr[s]}
    /\ cand' = ClearOnPush(Hdr[s])
    /\ UNCHANGED dirty

Op == \/ \E s \in Slots : StorePop(s)
      \/ StoreSplit
      \/ \E s \in Slots : Release(s)

Arrive ==
    /\ cpc = "idle"
    /\ \/ /\ lock = "free" /\ Op
          /\ UNCHANGED << cpc, waiters, waitHolds >>
       \/ /\ lock = "trim"
          /\ cpc' = "wait" /\ waiters' = 1 /\ waitHolds' = 1
          /\ UNCHANGED << status, bins, dirty, gone, cand >>
    /\ UNCHANGED << lock, tpc, tb, cursor, restarts, passes, stale >>

\* A waiting client loses / regains its CPU (sched_yield, preemption).
OffCpu ==
    /\ cpc = "wait" /\ cpc' = "waitoff"
    /\ UNCHANGED << status, bins, dirty, gone, cand, lock, tpc, tb, cursor, restarts,
                    passes, waiters, waitHolds, stale >>
OnCpu ==
    /\ cpc = "waitoff" /\ cpc' = "wait"
    /\ UNCHANGED << status, bins, dirty, gone, cand, lock, tpc, tb, cursor, restarts,
                    passes, waiters, waitHolds, stale >>

Served ==
    /\ cpc = "wait" /\ lock = "free"
    /\ \/ Op
       \/ UNCHANGED << status, bins, dirty, gone, cand >>
    /\ cpc' = "idle" /\ waiters' = 0 /\ waitHolds' = 0
    /\ UNCHANGED << lock, tpc, tb, cursor, restarts, passes, stale >>

\* ---- the trim pass ---------------------------------------------------------

Dead(p) == p \notin gone /\ \A s \in Slots : status[s] = "live" => p \notin Cover[s]

StartPass ==
    /\ tpc = "idle" /\ passes < Passes
    /\ tpc' = "snap"
    /\ UNCHANGED << status, bins, dirty, gone, cand, lock, tb, cursor, restarts,
                    passes, cpc, waiters, waitHolds, stale >>

Acquire ==
    /\ tpc \in {"snap", "walk", "decommit"} /\ lock = "free"
    /\ \/ Variant = "nohandoff"
       \/ waiters = 0                                  \* trimHandOff: tickets served
       \/ Variant = "spinonly" /\ cpc = "waitoff"      \* the spin ran out
    /\ lock' = "trim"
    /\ waitHolds' = IF cpc \in {"wait", "waitoff"} THEN waitHolds + 1 ELSE waitHolds
    /\ UNCHANGED << status, bins, dirty, gone, cand, tpc, tb, cursor, restarts,
                    passes, cpc, waiters, stale >>

Snap ==
    /\ tpc = "snap"
    /\ cand' = {p \in Pages : Dead(p)}
    /\ tpc' = "walk" /\ tb' = 1 /\ cursor' = None /\ restarts' = 0
    /\ dirty' = [b \in Bins |-> FALSE]
    /\ UNCHANGED << status, bins, gone, stale >>

Walk ==
    /\ tpc = "walk"
    /\ LET changed == dirty[tb] /\ Variant # "nogen"
           cur == IF changed THEN None ELSE cursor
           sq == bins[tb]
       IN
       IF changed /\ restarts >= MaxRestarts THEN
           \* give up the region: nothing is decommitted there this pass
           /\ cand' = {} /\ tpc' = "decommit"
           /\ dirty' = [dirty EXCEPT ![tb] = FALSE]
           /\ UNCHANGED << status, bins, tb, cursor, restarts, stale >>
       ELSE IF cur # None /\ ~InSeq(sq, cur) THEN
           \* the cursor node was taken by a store: its next_offset is now
           \* blob bytes
           /\ stale' = TRUE /\ tpc' = "done"
           /\ UNCHANGED << status, bins, dirty, cand, tb, cursor, restarts >>
       ELSE
           LET node == IF cur = None THEN (IF sq = <<>> THEN None ELSE Head(sq))
                       ELSE NextAfter(sq, cur)
           IN
           /\ restarts' = IF changed THEN restarts + 1 ELSE restarts
           /\ UNCHANGED << cand, stale >>
           /\ IF node = None THEN
                  /\ dirty' = [dirty EXCEPT ![tb] = FALSE,
                                            ![IF tb = 2 THEN 2 ELSE tb + 1] = FALSE]
                  /\ UNCHANGED << status, bins >>
                  /\ IF tb = 2 THEN /\ tpc' = "decommit" /\ UNCHANGED << tb, cursor >>
                     ELSE /\ tb' = tb + 1 /\ cursor' = None /\ UNCHANGED tpc
              ELSE IF Hdr[node] \in cand THEN
                  /\ bins' = [bins EXCEPT ![tb] = Remove(@, node)]
                  /\ status' = [status EXCEPT ![node] = "dropped"]
                  /\ cursor' = cur
                  /\ dirty' = [dirty EXCEPT ![tb] = FALSE]
                  /\ UNCHANGED << tpc, tb >>
              ELSE
                  /\ cursor' = node
                  /\ dirty' = [dirty EXCEPT ![tb] = FALSE]
                  /\ UNCHANGED << status, bins, tpc, tb >>
    /\ UNCHANGED gone

Decommit ==
    /\ tpc = "decommit"
    /\ IF cand = {} THEN /\ tpc' = "done" /\ UNCHANGED << gone, cand >>
       ELSE \E p \in cand : /\ gone' = gone \cup {p} /\ cand' = cand \ {p}
                            /\ UNCHANGED tpc
    /\ UNCHANGED << status, bins, dirty, tb, cursor, restarts, stale >>

\* One trim step while holding the lock, then drop it.
TrimHold ==
    /\ lock = "trim"
    /\ (Snap \/ Walk \/ Decommit)
    /\ lock' = "free"
    /\ UNCHANGED << passes, cpc, waiters, waitHolds >>

EndPass ==
    /\ tpc = "done" /\ lock = "free"
    /\ tpc' = "idle" /\ passes' = passes + 1 /\ cand' = {}
    /\ UNCHANGED << status, bins, dirty, gone, lock, tb, cursor, restarts, cpc,
                    waiters, waitHolds, stale >>

Next == Arrive \/ OffCpu \/ OnCpu \/ Served \/ StartPass \/ Acquire \/ TrimHold \/ EndPass

Spec == Init /\ [][Next]_vars

\* ---- safety ----------------------------------------------------------------

TypeOK ==
    /\ status \in [Slots -> {"live", "free", "absent", "dropped"}]
    /\ gone \subseteq Pages /\ cand \subseteq Pages
    /\ lock \in {"free", "trim"}
    /\ tpc \in {"idle", "snap", "walk", "decommit", "done"}
    /\ tb \in Bins /\ cursor \in Slots \cup {None}
    /\ cpc \in {"idle", "wait", "waitoff"} /\ waiters \in {0, 1}

NoLiveOnGone == \A s \in Slots : status[s] = "live" => Cover[s] \cap gone = {}

NoHeaderOnGone == \A b \in Bins : \A i \in 1..Len(bins[b]) : Hdr[bins[b][i]] \notin gone

NoStaleResume == ~stale

WaitBound == waitHolds <= 1

\* Every free slot is on its bin, exactly once (the free lists stay well formed).
FreeListed == \A s \in Slots : status[s] = "free" <=> InSeq(bins[BinOf[s]], s)
=============================================================================
