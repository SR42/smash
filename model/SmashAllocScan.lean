/-
  Lean 4 companion to SmashAllocScan.tla: the compressor's cached-slot scan
  (core/thread_cache.h ThreadCache::markCachedLanes) running concurrently
  with the owner thread's lean malloc / free on the same lane.

  THE QUESTION. The scan loads a lane's count, ORs the stale bit into it, then
  loads the lane's slots and holds their pages for the tick. The owner's lean
  pop / push loads the count, (push) stores a slot, and stores the count, so
  a store after the OR drops the bit; and the scan's slot loads may return an
  old value (arm64: relaxed stores, the count can become visible first).
  Can the scan then treat a cached slot as not cached and let its page be
  compressed, so that a later lean pop hands it out with no settle, and the
  kernel's first write of the block (glibc's pthread_getattr_np) gets EFAULT?

  THE ABSTRACTION. One tracked block s on its own page; every other block is
  abstracted away (s is arbitrary, so this covers every block). The other
  blocks' owner operations appear only through what they do to the lane's
  stale bit: a lean pop / push / drain / refill of another block loads the
  count and stores it later, dropping a bit set in between. The scan's slot
  loads are abstracted per tick:
    - at SL (count load), if s is in the lane with its slot store visible to
      the scan's core, the scan WILL read s's slot this tick (pend), unless s
      leaves the lane first;
    - in SR the scan MAY hold s's page at any time (some slot it reads names
      s, current or stale: an over-approximation);
    - "torn" (a plain store's torn or invented read, which the fix rules
      out): the pending read of s may return a value that is not s.
  Owner operations do not span a Phase 1 pass (Straddle = 0 in the TLA+
  model): they may span every scan step and Phase 2 of a tick. A slot store
  becomes visible to the scan by the next Phase 1 pass at the latest. A free
  puts s in the lane only while s's page tag is warm (the lean free) or, on
  the slow path (SmashHeap::free's re-check, Slab::tapColdSlot), while the
  page is ACTIVE below close now. That is TAP (the default SMASH_AGE_ORDER=3)
  and, since the fix, every order (Cfg.warmTag; before it the other orders
  had no tag and cached any block: notapCfg). Settles (refill batch,
  settleStaleLane) leave the page ACTIVE with a 2- or 3-tick hold (SmashAllocSettle.lean proves that loop).
  Constants: floor 4, close 2 (the default is floor 10, close 5), scan hold
  1, kernel write up to one Phase 1 pass after malloc returns (Window 1).

  RESULT. `fixed_no_kernel_efault`: with untorn slot reads (the fix: every
  slot store atomic), in every reachable state, for UNBOUNDED ticks, no
  kernel write of a block in its window finds its page compressed. The
  invariant is checked by kernel evaluation over every (state, action)
  pair. `torn_violates`: a concrete trace with one torn read.
  `notap_violates`: the non-TAP trace before the fix (no race), and
  `notap_fixed_same_schedule_blocked`: the fix rules it out.
  `latch_violates` / `latch_fixed_same_schedule_blocked`: the same for the
  default order in classic mode, whose slow-path re-check called a page
  warm until some page had been compressed. Axioms: see
  the #print axioms lines at the end.
-/

inductive Cold where
  | c0 | c1 | c2 | c3 | c4
  deriving DecidableEq, Repr

def Cold.inc : Cold → Cold
  | .c0 => .c1 | .c1 => .c2 | .c2 => .c3 | .c3 => .c4 | .c4 => .c4

def Cold.toNat : Cold → Nat
  | .c0 => 0 | .c1 => 1 | .c2 => 2 | .c3 => 3 | .c4 => 4

/-- Floor 4: Phase 2 may compress at cold >= 4. -/
def Cold.atFloor (c : Cold) : Bool := c == .c4
/-- Close 2: the TAP tag is warm when cold < 2. -/
def Cold.warm (c : Cold) : Bool := decide (c.toNat < 2)

inductive Hold where
  | h0 | h1 | h2 | h3
  deriving DecidableEq, Repr

def Hold.dec : Hold → Hold
  | .h0 => .h0 | .h1 => .h0 | .h2 => .h1 | .h3 => .h2

def Hold.pos (h : Hold) : Bool := h != .h0

def Hold.toNat : Hold → Nat
  | .h0 => 0 | .h1 => 1 | .h2 => 2 | .h3 => 3

def Hold.max (a b : Hold) : Hold := if a.toNat < b.toNat then b else a

/-- Where s is. laneV / laneN: in the lane (index < count), its slot store
    visible to the scan's core or not yet. fresh0 / fresh1: malloc returned
    it, the kernel has not written it, 0 or 1 Phase 1 passes since. -/
inductive Loc where
  | slab | app | push1 | push2 | laneV | laneN | fresh0 | fresh1
  deriving DecidableEq, Repr

def Loc.inLane (l : Loc) : Bool := l == .laneV || l == .laneN
def Loc.fresh (l : Loc) : Bool := l == .fresh0 || l == .fresh1

/-- The owner thread's operation in flight (between its count load and its
    count store). popS: a lean pop of s; popO / pushO / drain / refill: of
    other blocks; pushS: a lean free of s. -/
inductive APC where
  | idle | popS | popO | pushS | pushO | drain | refill
  deriving DecidableEq, Repr

/-- Compressor: p1 (Phase 1), sl (count load), so (OR), sr (slot loads),
    p2 (Phase 2), endt. -/
inductive CPC where
  | p1 | sl | so | sr | p2 | endt
  deriving DecidableEq, Repr

structure Cfg where
  torn    : Bool   -- a slot load may return a value no store wrote
  warmTag : Bool   -- a free caches s only while its page is warm
  latch   : Bool   -- master's re-check: warm while no page was compressed

structure State where
  x     : Bool   -- s's page compressed (PROT_NONE / uffd MISSING)
  cold  : Cold
  hold  : Hold
  acc   : Bool   -- accessed since the last Phase 1 pass
  tag   : Bool   -- TAP tag warm (as of the last Phase 1 pass)
  loc   : Loc
  sbit  : Bool   -- the lane's stale bit
  apc   : APC
  cpc   : CPC
  pend  : Bool   -- the scan will read s's slot this tick
  ef    : Bool   -- ghost: a kernel write found the page compressed
  deriving DecidableEq, Repr

def initOf (x : Bool) (cold : Cold) (loc : Loc) : State :=
  { x, cold, hold := .h0, acc := false, tag := (!x && cold.warm), loc, sbit := false,
    apc := .idle, cpc := .p1, pend := false, ef := false }

def Init (s : State) : Prop :=
  ∃ x cold, (s = initOf x cold .slab ∨ s = initOf x cold .app)

inductive Act where
  -- compressor
  | p1 | slSkip | slGo | so | srHold (restore : Bool) | srMiss | srEnd | p2c | p2s | endt
  -- owner: pops (malloc)
  | popStaleS (h3 : Bool) | popStaleO (h3 : Bool) | popLoadS | popLoadO | popStore
  | refillLoad | refillFresh (h3 : Bool) | refillLane (h3 : Bool) | refillOther
  -- owner: pushes (free)
  | pushStale (h3 : Bool) | pushLoadS | pushSlotS | pushStoreS | pushLoadO | pushStoreO
  | drainLoad | drainKeep | drainOut | freeDirect
  -- any thread / kernel / memory
  | touch | kwrite | flush
  deriving DecidableEq, Repr

def leanInFlight (a : APC) : Bool :=
  a == .popS || a == .popO || a == .pushS || a == .pushO || a == .drain || a == .refill

/-- Guards. -/
def enabled (c : Cfg) (s : State) : Act → Bool
  | .p1         => s.cpc == .p1 && s.apc == .idle && !s.ef
  | .slSkip     => s.cpc == .sl && (s.sbit || !s.loc.inLane)
  | .slGo       => s.cpc == .sl && !s.sbit
  | .so         => s.cpc == .so
  | .srHold _   => s.cpc == .sr
  | .srMiss     => s.cpc == .sr && s.pend && c.torn
  | .srEnd      => s.cpc == .sr && !s.pend
  | .p2c        => s.cpc == .p2 && !s.x && s.cold.atFloor && !s.hold.pos
  | .p2s        => s.cpc == .p2
  | .endt       => s.cpc == .endt
  | .popStaleS _ => s.apc == .idle && !s.ef && !s.loc.fresh && s.sbit && s.loc.inLane
  | .popStaleO _ => s.apc == .idle && !s.ef && !s.loc.fresh && s.sbit
  | .popLoadS   => s.apc == .idle && !s.ef && !s.loc.fresh && !s.sbit && s.loc.inLane
  | .popLoadO   => s.apc == .idle && !s.ef && !s.loc.fresh && !s.sbit
  | .popStore   => s.apc == .popS || s.apc == .popO
  | .refillLoad => s.apc == .idle && !s.ef && !s.loc.fresh && !s.sbit && !s.loc.inLane
  | .refillFresh _ => s.apc == .refill && s.loc == .slab
  | .refillLane _  => s.apc == .refill && s.loc == .slab
  | .refillOther   => s.apc == .refill
  | .pushStale _   => s.apc == .idle && !s.ef && s.sbit
  | .pushLoadS  => s.apc == .idle && !s.ef && !s.sbit && s.loc == .app &&
                   (!c.warmTag || s.tag || c.latch || (!s.x && s.cold.warm))
  | .pushSlotS  => s.apc == .pushS && s.loc == .push1
  | .pushStoreS => s.apc == .pushS && s.loc == .push2
  | .pushLoadO  => s.apc == .idle && !s.ef && !s.sbit
  | .pushStoreO => s.apc == .pushO
  | .drainLoad  => s.apc == .idle && !s.ef && !s.sbit
  | .drainKeep  => s.apc == .drain
  | .drainOut   => s.apc == .drain && s.loc.inLane
  | .freeDirect => s.apc == .idle && !s.ef && s.loc == .app
  | .touch      => !s.ef
  | .kwrite     => s.loc.fresh && !s.ef
  | .flush      => s.loc == .laneN

def holdOf (h3 : Bool) : Hold := if h3 then .h3 else .h2

/-- Settle s's page (refill batch / settleStaleLane): ACTIVE, the hold, the
    user-mode touch. -/
def settle (s : State) (h3 : Bool) : State :=
  { s with x := false, hold := s.hold.max (holdOf h3), acc := true }

/-- settleStaleLane settles every slot of the lane: s too if it is in it. -/
def settleLane (s : State) (h3 : Bool) : State :=
  if s.loc.inLane then settle s h3 else s

def p1Cold (s : State) : Cold :=
  if s.hold.pos then .c0 else if !s.x && s.acc then .c0 else s.cold.inc

def p1Loc : Loc → Loc
  | .fresh0 => .fresh1
  | .fresh1 => .app      -- past the window: out of scope from here on
  | .laneN  => .laneV    -- a store is visible by the next Phase 1 pass
  | .slab => .slab | .app => .app | .push1 => .push1 | .push2 => .push2 | .laneV => .laneV

/-- Effects. -/
def eff (s : State) : Act → State
  | .p1 => { s with cold := p1Cold s, hold := s.hold.dec, tag := (!s.x && (p1Cold s).warm),
                    acc := false, loc := p1Loc s.loc, pend := false, cpc := .sl }
  | .slSkip     => { s with cpc := .p2 }
  | .slGo       => { s with pend := (s.loc == .laneV), cpc := .so }
  | .so         => { s with sbit := true, cpc := .sr }
  | .srHold r   => { s with hold := s.hold.max .h1, x := (if r then false else s.x),
                            pend := false }
  | .srMiss     => { s with pend := false }
  | .srEnd      => { s with cpc := .p2 }
  | .p2c        => { s with x := true, cpc := .endt }
  | .p2s        => { s with cpc := .endt }
  | .endt       => { s with cpc := .p1 }
  | .popStaleS h3 => { settle s h3 with loc := .fresh0, pend := false, sbit := false }
  | .popStaleO h3 => { settleLane s h3 with sbit := false }
  | .popLoadS   => { s with apc := .popS }
  | .popLoadO   => { s with apc := .popO }
  | .popStore   => if s.apc == .popS then { s with loc := .fresh0, pend := false, sbit := false, apc := .idle }
                   else { s with sbit := false, apc := .idle }
  | .refillLoad => { s with apc := .refill }
  | .refillFresh h3 => { settle s h3 with loc := .fresh0, sbit := false, apc := .idle }
  | .refillLane h3  => { settle s h3 with loc := .laneN, sbit := false, apc := .idle }
  | .refillOther    => { s with sbit := false, apc := .idle }
  | .pushStale h3   => { settleLane s h3 with sbit := false }
  | .pushLoadS  => { s with loc := .push1, apc := .pushS }
  | .pushSlotS  => { s with loc := .push2 }
  | .pushStoreS => { s with loc := .laneN, sbit := false, apc := .idle }
  | .pushLoadO  => { s with apc := .pushO }
  | .pushStoreO => { s with sbit := false, apc := .idle }
  | .drainLoad  => { s with apc := .drain }
  | .drainKeep  => { s with sbit := false, apc := .idle }
  | .drainOut   => { s with loc := .slab, pend := false, sbit := false, apc := .idle }
  | .freeDirect => { s with loc := .slab }
  | .touch      => { s with x := false, acc := true }
  | .kwrite     => { s with ef := s.x, loc := .app, acc := true }
  | .flush      => { s with loc := .laneV }

def Next (c : Cfg) (s s' : State) : Prop := ∃ a, enabled c s a = true ∧ s' = eff s a

inductive Reachable (c : Cfg) : State → Prop where
  | init {s} : Init s → Reachable c s
  | step {s s'} : Reachable c s → Next c s s' → Reachable c s'

def NoKernelEfault (s : State) : Prop := s.ef = false

def fixedCfg : Cfg := { torn := false, warmTag := true, latch := false }
def tornCfg  : Cfg := { torn := true, warmTag := true, latch := false }
/-- SMASH_AGE_ORDER other than 3 before the fix: no page tag, no re-check. -/
def notapCfg : Cfg := { torn := false, warmTag := false, latch := false }
/-- SMASH_AGE_ORDER=3 in classic mode before the fix: the slow path's
    re-check (Span::classifySlotPage) called every page warm until some page
    had been COMPRESSED. This abstraction has no "some page was compressed"
    bit, so `latch` lets the re-check pass at any time; the trace below is
    real because its only Phase 2 step is a read-check arm (PROT_NONE,
    ACTIVE_MONITORING), not a compression. -/
def latchCfg : Cfg := { torn := false, warmTag := true, latch := true }

-- ── The invariant ────────────────────────────────────────────────────────

/-- Phase 2 cannot compress the page now. -/
def safeNow (cold : Cold) (hold : Hold) : Bool := hold.pos || !cold.atFloor

/-- ... nor after the next Phase 1 pass (worst case: no access but `acc`). -/
def safeNext (s : State) : Bool := safeNow (p1Cold s) s.hold.dec

def afterP1 (c : CPC) : Bool := c == .sl || c == .so || c == .sr || c == .p2

/-- A block malloc just returned survives every Phase 2 before its window
    ends: fresh0 (0 passes since) sees this tick's Phase 2 if it has not run
    yet, and the next one; fresh1 only this tick's. -/
def freshOK (s : State) : Bool :=
  !s.x &&
  (if s.loc == .fresh0 then
     (if afterP1 s.cpc then safeNow s.cold s.hold && safeNext s else safeNext s)
   else (!afterP1 s.cpc || safeNow s.cold s.hold))

/-- A block in a lane whose bit is clear (or about to be dropped by an
    operation in flight) is never compressed, and is cold enough that a lean
    pop of it now is a safe fresh0. -/
def laneOK (s : State) : Bool :=
  !s.x &&
  (s.hold.pos ||
   match s.cpc with
   | .sl => decide (s.cold.toNat ≤ 2)
   | .so => decide (s.cold.toNat ≤ 1) || (decide (s.cold.toNat ≤ 2) && s.pend)
   | .sr => decide (s.cold.toNat ≤ 1) || (decide (s.cold.toNat ≤ 2) && s.pend)
   | .p1 => decide (s.cold.toNat ≤ 1)
   | .p2 => decide (s.cold.toNat ≤ 1)
   | .endt => decide (s.cold.toNat ≤ 1))

def invB (s : State) : Bool :=
  -- I1 no EFAULT so far
  (s.ef == false) &&
  -- I2 the TAP tag: warm only for an ACTIVE page below close
  (!s.tag || (!s.x && s.cold.warm)) &&
  -- I3 program-counter consistency
  ((s.apc == .pushS) == (s.loc == .push1 || s.loc == .push2)) &&
  (s.apc != .popS || s.loc.inLane) &&
  (!s.pend || (s.loc == .laneV && (s.cpc == .so || s.cpc == .sr))) &&
  -- I4 Straddle 0: an operation in flight loaded the count after this
  --    tick's Phase 1; if the bit is set, the OR came after the load
  (!(leanInFlight s.apc && s.sbit) || s.cpc == .sr || s.cpc == .p2 || s.cpc == .endt ||
   s.cpc == .p1) &&
  -- I5 a free of s in flight: warm (TAP at its load), so ACTIVE below close
  (!(s.loc == .push1 || s.loc == .push2) || (!s.x && decide (s.cold.toNat ≤ 1))) &&
  -- I6 a slot store not yet visible: s entered the lane this tick
  (s.loc != .laneN || s.hold.pos || decide (s.cold.toNat ≤ 1)) &&
  -- I7 the lane
  (!(s.loc.inLane && (!s.sbit || s.apc != .idle)) || laneOK s) &&
  -- I8 a fresh block
  (!s.loc.fresh || freshOK s)

def ScanInv (s : State) : Prop := invB s = true

-- ── Exhaustive check ─────────────────────────────────────────────────────

def stepOK (s : State) (a : Act) : Bool :=
  !(invB s && enabled fixedCfg s a) || invB (eff s a)

def allCold : List Cold := [.c0, .c1, .c2, .c3, .c4]
def allHold : List Hold := [.h0, .h1, .h2, .h3]
def allLoc : List Loc := [.slab, .app, .push1, .push2, .laneV, .laneN, .fresh0, .fresh1]
def allAPC : List APC := [.idle, .popS, .popO, .pushS, .pushO, .drain, .refill]
def allCPC : List CPC := [.p1, .sl, .so, .sr, .p2, .endt]
def allBool : List Bool := [false, true]
def allAct : List Act :=
  [.p1, .slSkip, .slGo, .so, .srHold false, .srHold true, .srMiss, .srEnd, .p2c, .p2s, .endt,
   .popStaleS false, .popStaleS true, .popStaleO false, .popStaleO true, .popLoadS, .popLoadO,
   .popStore, .refillLoad, .refillFresh false, .refillFresh true, .refillLane false,
   .refillLane true, .refillOther, .pushStale false, .pushStale true, .pushLoadS, .pushSlotS,
   .pushStoreS, .pushLoadO, .pushStoreO, .drainLoad, .drainKeep, .drainOut, .freeDirect,
   .touch, .kwrite, .flush]

/-- `allL l f`: f holds on every element of l. -/
def allL {α : Type} : List α → (α → Bool) → Bool
  | [], _ => true
  | a :: as, f => f a && allL as f

theorem and_left {a b : Bool} (h : (a && b) = true) : a = true := by
  cases a <;> cases b <;> first | rfl | cases h
theorem and_right {a b : Bool} (h : (a && b) = true) : b = true := by
  cases a <;> cases b <;> first | rfl | cases h

theorem allL_ok {α : Type} {f : α → Bool} :
    ∀ {l : List α} {x : α}, allL l f = true → List.Mem x l → f x = true
  | _ :: _, _, h, .head _ => and_left h
  | _ :: _, _, h, .tail _ hm => allL_ok (and_right h) hm

macro "mem_tac" : tactic =>
  `(tactic| (repeat (first | exact List.Mem.head _ | apply List.Mem.tail)) <;> done)

theorem mem_bool (b : Bool) : List.Mem b allBool := by cases b <;> mem_tac
theorem mem_cold (c : Cold) : List.Mem c allCold := by cases c <;> mem_tac
theorem mem_hold (h : Hold) : List.Mem h allHold := by cases h <;> mem_tac
theorem mem_loc (l : Loc) : List.Mem l allLoc := by cases l <;> mem_tac
theorem mem_apc (a : APC) : List.Mem a allAPC := by cases a <;> mem_tac
theorem mem_cpc (c : CPC) : List.Mem c allCPC := by cases c <;> mem_tac
theorem mem_act (a : Act) : List.Mem a allAct := by
  cases a <;> first | mem_tac | (rename_i b; cases b <;> mem_tac)

/-- Every state with ef = false and the given owner / compressor program
    counters, and every action: 5120 x 38 cases per part, 42 parts (a state
    with ef = true fails invB). -/
def checkPart (apc : APC) (cpc : CPC) : Bool :=
  allL allBool fun x => allL allCold fun cold => allL allHold fun hold =>
  allL allBool fun acc => allL allBool fun tag => allL allLoc fun loc =>
  allL allBool fun sbit => allL allBool fun pend => allL allAct fun a =>
    stepOK ⟨x, cold, hold, acc, tag, loc, sbit, apc, cpc, pend, false⟩ a

set_option maxHeartbeats 0
theorem part_idle_p1 : checkPart .idle .p1 = true := by decide +kernel
theorem part_idle_sl : checkPart .idle .sl = true := by decide +kernel
theorem part_idle_so : checkPart .idle .so = true := by decide +kernel
theorem part_idle_sr : checkPart .idle .sr = true := by decide +kernel
theorem part_idle_p2 : checkPart .idle .p2 = true := by decide +kernel
theorem part_idle_endt : checkPart .idle .endt = true := by decide +kernel
theorem part_popS_p1 : checkPart .popS .p1 = true := by decide +kernel
theorem part_popS_sl : checkPart .popS .sl = true := by decide +kernel
theorem part_popS_so : checkPart .popS .so = true := by decide +kernel
theorem part_popS_sr : checkPart .popS .sr = true := by decide +kernel
theorem part_popS_p2 : checkPart .popS .p2 = true := by decide +kernel
theorem part_popS_endt : checkPart .popS .endt = true := by decide +kernel
theorem part_popO_p1 : checkPart .popO .p1 = true := by decide +kernel
theorem part_popO_sl : checkPart .popO .sl = true := by decide +kernel
theorem part_popO_so : checkPart .popO .so = true := by decide +kernel
theorem part_popO_sr : checkPart .popO .sr = true := by decide +kernel
theorem part_popO_p2 : checkPart .popO .p2 = true := by decide +kernel
theorem part_popO_endt : checkPart .popO .endt = true := by decide +kernel
theorem part_pushS_p1 : checkPart .pushS .p1 = true := by decide +kernel
theorem part_pushS_sl : checkPart .pushS .sl = true := by decide +kernel
theorem part_pushS_so : checkPart .pushS .so = true := by decide +kernel
theorem part_pushS_sr : checkPart .pushS .sr = true := by decide +kernel
theorem part_pushS_p2 : checkPart .pushS .p2 = true := by decide +kernel
theorem part_pushS_endt : checkPart .pushS .endt = true := by decide +kernel
theorem part_pushO_p1 : checkPart .pushO .p1 = true := by decide +kernel
theorem part_pushO_sl : checkPart .pushO .sl = true := by decide +kernel
theorem part_pushO_so : checkPart .pushO .so = true := by decide +kernel
theorem part_pushO_sr : checkPart .pushO .sr = true := by decide +kernel
theorem part_pushO_p2 : checkPart .pushO .p2 = true := by decide +kernel
theorem part_pushO_endt : checkPart .pushO .endt = true := by decide +kernel
theorem part_drain_p1 : checkPart .drain .p1 = true := by decide +kernel
theorem part_drain_sl : checkPart .drain .sl = true := by decide +kernel
theorem part_drain_so : checkPart .drain .so = true := by decide +kernel
theorem part_drain_sr : checkPart .drain .sr = true := by decide +kernel
theorem part_drain_p2 : checkPart .drain .p2 = true := by decide +kernel
theorem part_drain_endt : checkPart .drain .endt = true := by decide +kernel
theorem part_refill_p1 : checkPart .refill .p1 = true := by decide +kernel
theorem part_refill_sl : checkPart .refill .sl = true := by decide +kernel
theorem part_refill_so : checkPart .refill .so = true := by decide +kernel
theorem part_refill_sr : checkPart .refill .sr = true := by decide +kernel
theorem part_refill_p2 : checkPart .refill .p2 = true := by decide +kernel
theorem part_refill_endt : checkPart .refill .endt = true := by decide +kernel

theorem checkPart_all (apc : APC) (cpc : CPC) : checkPart apc cpc = true := by
  cases apc <;> cases cpc
  · exact part_idle_p1
  · exact part_idle_sl
  · exact part_idle_so
  · exact part_idle_sr
  · exact part_idle_p2
  · exact part_idle_endt
  · exact part_popS_p1
  · exact part_popS_sl
  · exact part_popS_so
  · exact part_popS_sr
  · exact part_popS_p2
  · exact part_popS_endt
  · exact part_popO_p1
  · exact part_popO_sl
  · exact part_popO_so
  · exact part_popO_sr
  · exact part_popO_p2
  · exact part_popO_endt
  · exact part_pushS_p1
  · exact part_pushS_sl
  · exact part_pushS_so
  · exact part_pushS_sr
  · exact part_pushS_p2
  · exact part_pushS_endt
  · exact part_pushO_p1
  · exact part_pushO_sl
  · exact part_pushO_so
  · exact part_pushO_sr
  · exact part_pushO_p2
  · exact part_pushO_endt
  · exact part_drain_p1
  · exact part_drain_sl
  · exact part_drain_so
  · exact part_drain_sr
  · exact part_drain_p2
  · exact part_drain_endt
  · exact part_refill_p1
  · exact part_refill_sl
  · exact part_refill_so
  · exact part_refill_sr
  · exact part_refill_p2
  · exact part_refill_endt

def initOK : Bool :=
  allL allBool fun x => allL allCold fun c => invB (initOf x c .slab) && invB (initOf x c .app)

theorem initOK_true : initOK = true := by decide +kernel

theorem inv_init (s : State) (h : Init s) : ScanInv s := by
  have hp := initOK_true
  unfold initOK at hp
  obtain ⟨x, cold, h | h⟩ := h <;> subst h
  · have h1 := allL_ok hp (mem_bool x)
    have h2 := allL_ok h1 (mem_cold cold)
    exact and_left h2
  · have h1 := allL_ok hp (mem_bool x)
    have h2 := allL_ok h1 (mem_cold cold)
    exact and_right h2

theorem inv_efault (s : State) (h : ScanInv s) : NoKernelEfault s := by
  obtain ⟨x, cold, hold, acc, tag, loc, sbit, apc, cpc, pend, ef⟩ := s
  cases ef
  · rfl
  · exact absurd h (by intro h'; cases h')

theorem inv_step (s s' : State) (h : ScanInv s) (hn : Next fixedCfg s s') : ScanInv s' := by
  obtain ⟨a, hg, rfl⟩ := hn
  obtain ⟨x, cold, hold, acc, tag, loc, sbit, apc, cpc, pend, ef⟩ := s
  cases ef
  · have hp := checkPart_all apc cpc
    unfold checkPart at hp
    have h1 := allL_ok hp (mem_bool x)
    have h2 := allL_ok h1 (mem_cold cold)
    have h3 := allL_ok h2 (mem_hold hold)
    have h4 := allL_ok h3 (mem_bool acc)
    have h5 := allL_ok h4 (mem_bool tag)
    have h6 := allL_ok h5 (mem_loc loc)
    have h7 := allL_ok h6 (mem_bool sbit)
    have h8 := allL_ok h7 (mem_bool pend)
    have hc := allL_ok h8 (mem_act a)
    unfold stepOK at hc
    unfold ScanInv at h ⊢
    rw [h, hg] at hc
    exact hc
  · exact absurd h (by intro h'; cases h')

theorem inv_reachable (s : State) (h : Reachable fixedCfg s) : ScanInv s := by
  induction h with
  | init hi => exact inv_init _ hi
  | step _ hn ih => exact inv_step _ _ ih hn

/-- The fix: with untorn slot reads, no kernel write of a block in its window
    ever finds its page compressed, for unbounded ticks, however the scan's
    steps interleave with the owner's loads and stores. -/
theorem fixed_no_kernel_efault (s : State) (h : Reachable fixedCfg s) : NoKernelEfault s :=
  inv_efault s (inv_reachable s h)

-- ── Counterexample ───────────────────────────────────────────────────────

/-- Run a schedule, checking each guard. `none` if a guard fails. -/
def run (c : Cfg) : State → List Act → Option State
  | s, [] => some s
  | s, a :: as => if enabled c s a then run c (eff s a) as else none

/-- One torn read. Tick 0: s is freed into the lane warm (cold 1). Tick 1
    (cold 2): the scan loads the count (s in it, visible), a free of another
    block loads the count, the scan ORs the bit, its load of s's slot is torn
    (no hold), the free stores the count and drops the bit. Tick 2 (cold 3):
    a lean malloc pops s (the lane is not stale: no settle). Tick 3: cold 4,
    Phase 2 compresses the page, the kernel writes the block: EFAULT. -/
def tornSchedule : List Act :=
  [.p1, .slSkip, .p2s, .endt,
   .pushLoadS, .pushSlotS, .pushStoreS,
   .p1, .slGo, .pushLoadO, .so, .srMiss, .srEnd, .pushStoreO, .p2s, .endt,
   .p1, .popLoadS, .popStore, .slSkip, .p2s, .endt,
   .p1, .slSkip, .p2c, .kwrite]

theorem torn_violates :
    (run tornCfg (initOf false .c0 .app) tornSchedule).map (·.ef) = some true := by
  decide +kernel

/-- The same schedule with untorn reads: the scan's load of s's slot cannot
    miss (srMiss is not enabled), so the schedule is impossible. -/
theorem fixed_same_schedule_blocked :
    (run fixedCfg (initOf false .c0 .app) tornSchedule).isNone = true := by
  decide +kernel

/-- SMASH_AGE_ORDER other than 3 before the fix (no tag, no re-check): s's
    page was compressed while s was live; s is freed into the lane and a
    lean malloc pops it at once (no scan in between, no race); the kernel
    writes the block: EFAULT. -/
def notapSchedule : List Act :=
  [.pushLoadS, .pushSlotS, .pushStoreS, .popLoadS, .popStore, .kwrite]

theorem notap_violates :
    (run notapCfg (initOf true .c4 .app) notapSchedule).map (·.ef) = some true := by
  decide +kernel

/-- With the fix (the warm rule in every order) the free cannot cache s:
    its tag is cold and its page is compressed. -/
theorem notap_fixed_same_schedule_blocked :
    (run fixedCfg (initOf true .c4 .app) notapSchedule).isNone = true := by
  decide +kernel

/-- SMASH_AGE_ORDER=3, classic mode, before the fix: s's page reaches the
    floor and Phase 2 read-check arms it PROT_NONE (the first page to go
    inaccessible: no page has been compressed). s's tag is cold, so the
    lean free takes the slow path, whose re-check calls the page warm
    (latch); s enters the lane and a lean malloc pops it: EFAULT. -/
def latchSchedule : List Act :=
  [.p1, .slSkip, .p2c, .endt,
   .pushLoadS, .pushSlotS, .pushStoreS, .popLoadS, .popStore, .kwrite]

theorem latch_violates :
    (run latchCfg (initOf false .c4 .app) latchSchedule).map (·.ef) = some true := by
  decide +kernel

/-- With the fix (the re-check reads the page state, no short cut) the free
    cannot cache s. -/
theorem latch_fixed_same_schedule_blocked :
    (run fixedCfg (initOf false .c4 .app) latchSchedule).isNone = true := by
  decide +kernel

#print axioms fixed_no_kernel_efault
#print axioms torn_violates
#print axioms fixed_same_schedule_blocked
#print axioms notap_violates
#print axioms notap_fixed_same_schedule_blocked
#print axioms latch_violates
#print axioms latch_fixed_same_schedule_blocked
