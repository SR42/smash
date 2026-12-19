/-
  Lean 4 companion to SmashAllocSettle.tla: a refilled malloc block stays
  kernel-writable (compressor_thread.h settleAllocPage / allocHeld;
  smash_heap.cpp ThreadCache::refill).

  THE BUG: a refill could hand out a slot on a page smash made inaccessible
  (COMPRESSED: PROT_NONE / uffd MISSING; or a monitoring arm), and the first
  write to the block could come from the kernel inside libc (glibc's
  pthread_getattr_np: realloc(NULL, 32) then an internal sched_getaffinity
  into it), which gets EFAULT instead of a fault the handler serves.

  THE FIX, refill half: settleAllocPage stores the page's alloc hold (3
  ticks), write-touches the block in user mode (a fault restores the page),
  then (after a seq_cst fence) loads the page state: not ACTIVE -> settle
  under the page lock and loop; ACTIVE but the hold already used more than
  once -> loop; else return. Phase 1 uses up one tick of the hold; Phase 2
  (compressPage) and Phase 3 (PROT_READ arm) claim only an unheld ACTIVE page
  and, after their CAS and a fence, re-check the hold and back off (Dekker).

  This file proves, for every reachable state of the refill path, that the
  kernel write (at any time before the second Phase 1 pass after malloc
  returns) never hits an inaccessible page, with or without Phase 3. The
  compressor is abstracted MORE freely than in the TLA+ model: Phase 2 may
  claim ANY unheld ACTIVE page (the cold streak is not modeled), so the
  result holds for every cold floor. The cached-slot half (scan) and its
  documented residual windows are covered by TLC only
  (SmashAllocSettle_*.cfg).

  Counterexamples (concrete traces, by evaluation): master (no settle); the
  settle without the compressor's hold re-check; a 2-tick hold under Phase 3.

  The hold (0..3) and the pass count (0..2, saturating) are small enums, so
  every proof step is finite case analysis (no arithmetic decision procedure,
  no classical axioms).
-/

inductive PS where
  | A   -- ACTIVE, plain RW
  | C   -- COMPRESSING (page lock held; RW until the hold re-check passes)
  | M   -- Phase 3 claimed (ACTIVE_MONITORING), not yet protected
  | X   -- inaccessible (compressed or armed)
  deriving DecidableEq, Repr

/-- Compressor program counter (one tick: p1 -> p2 -> [cas -> chk -> fin]
    -> p3 -> [p3chk] -> endt -> p1). -/
inductive CPC where
  | p1 | p2 | cas | chk | fin | p3 | p3chk | endt
  deriving DecidableEq, Repr

/-- Application program counter (the settle loop in settleAllocPage). -/
inductive APC where
  | idle | sethold | touch | check | settle
  deriving DecidableEq, Repr

/-- Hold ticks left, 0..3. -/
inductive Hold where
  | h0 | h1 | h2 | h3
  deriving DecidableEq, Repr

def Hold.dec : Hold → Hold
  | .h0 => .h0 | .h1 => .h0 | .h2 => .h1 | .h3 => .h2

def Hold.pos : Hold → Bool
  | .h0 => false | .h1 => true | .h2 => true | .h3 => true

def Hold.toNat : Hold → Nat
  | .h0 => 0 | .h1 => 1 | .h2 => 2 | .h3 => 3

/-- Phase 1 passes since the block was returned: 0, 1, 2 or more. -/
inductive Pass where
  | p0 | p1 | p2
  deriving DecidableEq, Repr

def Pass.inc : Pass → Pass
  | .p0 => .p1 | .p1 => .p2 | .p2 => .p2

def Pass.late : Pass → Bool
  | .p0 => false | .p1 => false | .p2 => true

def Pass.toNat : Pass → Nat
  | .p0 => 0 | .p1 => 1 | .p2 => 2

/-- The settle loop returns iff Phase 1 used the hold at most once since it
    was stored: hold + 1 >= H. -/
def holdFresh (H h : Hold) : Bool := decide (H.toNat ≤ h.toNat + 1)

/-- The fresh block's hold outlives the window: hold + passes >= 2. -/
def covers (h : Hold) (p : Pass) : Bool := decide (2 ≤ h.toNat + p.toNat)

structure Cfg where
  settle : Bool   -- the refill settle runs (false: master)
  H      : Hold   -- kAllocHoldTicks
  dekker : Bool   -- compressor re-checks the hold after its CAS
  phase3 : Bool   -- Phase 3 PROT_READ arms run

structure State where
  st     : PS
  hold   : Hold
  cpc    : CPC
  apc    : APC
  fresh  : Bool   -- the app holds a block the kernel has not written yet
  p1s    : Pass   -- Phase 1 passes since malloc returned it
  efault : Bool   -- ghost: a kernel write hit an inaccessible page
  deriving DecidableEq, Repr

def initOf (st : PS) : State :=
  { st, hold := .h0, cpc := .p1, apc := .idle, fresh := false, p1s := .p0, efault := false }

def Init (s : State) : Prop := s = initOf PS.A ∨ s = initOf PS.X

inductive Act where
  | p1 | p2go | p2skip | cas | chk | fin | p3 | p3chk | endt
  | refill | sethold | touch | check | lsettle | kwrite | expire
  deriving DecidableEq, Repr

/-- Guard of each action. Phase 2 may pick any unheld ACTIVE page. -/
def enabled (s : State) : Act → Bool
  | .p1      => s.cpc = .p1
  | .p2go    => s.cpc = .p2 && s.st = .A && !s.hold.pos
  | .p2skip  => s.cpc = .p2
  | .cas     => s.cpc = .cas
  | .chk     => s.cpc = .chk
  | .fin     => s.cpc = .fin
  | .p3      => s.cpc = .p3
  | .p3chk   => s.cpc = .p3chk
  | .endt    => s.cpc = .endt
  | .refill  => s.apc = .idle && !s.fresh && !s.efault
  | .sethold => s.apc = .sethold
  | .touch   => s.apc = .touch && !(s.st = .C && s.cpc = .fin)
  | .check   => s.apc = .check
  | .lsettle => s.apc = .settle && s.cpc != .chk && s.cpc != .fin
  | .kwrite  => s.fresh && !s.p1s.late
  | .expire  => s.fresh && s.p1s.late

/-- Effect of each action. -/
def eff (c : Cfg) (s : State) : Act → State
  | .p1      => { s with hold := s.hold.dec, cpc := .p2,
                         p1s := if s.fresh then s.p1s.inc else s.p1s }
  | .p2go    => { s with cpc := .cas }
  | .p2skip  => { s with cpc := .p3 }
  | .cas     => if s.st = .A then { s with st := .C, cpc := .chk } else { s with cpc := .p3 }
  | .chk     => if c.dekker && s.hold.pos then { s with st := .A, cpc := .p3 }
                else { s with cpc := .fin }
  | .fin     => { s with st := .X, cpc := .p3 }
  | .p3      => if c.phase3 && s.st = .A && !s.hold.pos then { s with st := .M, cpc := .p3chk }
                else { s with cpc := .endt }
  | .p3chk   => { s with st := (if s.st = .M then (if c.dekker && s.hold.pos then .A else .X)
                                else s.st),
                         cpc := .endt }
  | .endt    => { s with cpc := .p1 }
  | .refill  => if c.settle then { s with apc := .sethold } else { s with fresh := true, p1s := .p0 }
  | .sethold => { s with hold := c.H, apc := .touch }
  | .touch   => { s with st := (if s.st = .X then .A else s.st), apc := .check }
  | .check   => if s.st = .A && holdFresh c.H s.hold then
                  { s with fresh := true, p1s := .p0, apc := .idle }
                else if s.st = .A then { s with apc := .sethold }
                else { s with apc := .settle }
  | .lsettle => { s with st := (if s.st = .X || s.st = .M then .A else s.st), apc := .sethold }
  | .kwrite  => { s with efault := (s.st = .X || (s.st = .C && s.cpc = .fin)), fresh := false }
  | .expire  => { s with fresh := false }

def Next (c : Cfg) (s s' : State) : Prop := ∃ a, enabled s a = true ∧ s' = eff c s a

inductive Reachable (c : Cfg) : State → Prop where
  | init {s} : Init s → Reachable c s
  | step {s s'} : Reachable c s → Next c s s' → Reachable c s'

def NoKernelEfault (s : State) : Prop := s.efault = false

/-- The fixed configuration: settle on, 3-tick hold, Dekker re-checks; with or
    without Phase 3. -/
def fixedCfg (phase3 : Bool) : Cfg := { settle := true, H := .h3, dekker := true, phase3 }

/-- The inductive invariant, as a Bool so it can be checked by evaluation.
    I1 no EFAULT so far.
    I2 compressPage between its CAS and its unlock: the page is COMPRESSING.
    I3 a fresh block is never in the middle of the settle loop.
    I4 a fresh block before its second Phase 1 pass: the hold outlives the
       window, and its page is ACTIVE or held by a compressor transition that
       will re-check the hold and back off. -/
def invB (s : State) : Bool :=
  (s.efault == false) &&
  (!(s.cpc == .chk || s.cpc == .fin) || s.st == .C) &&
  (!s.fresh || s.apc == .idle) &&
  (!s.fresh || s.p1s.late ||
     (covers s.hold s.p1s &&
      (s.st == .A || (s.st == .C && s.cpc == .chk) || (s.st == .M && s.cpc == .p3chk))))

def SettleInv (s : State) : Prop := invB s = true

theorem inv_init (s : State) (h : Init s) : SettleInv s := by
  rcases h with rfl | rfl <;> rfl

theorem inv_efault (s : State) (h : SettleInv s) : NoKernelEfault s := by
  obtain ⟨st, hold, cpc, apc, fresh, p1s, efault⟩ := s
  cases efault
  · rfl
  · exact absurd h (by intro h'; cases h')

-- Exhaustive checks over each finite field (each `forallX f = true` gives
-- `f x = true` for every x).
def forallBool (f : Bool → Bool) : Bool := f false && f true
def forallPS (f : PS → Bool) : Bool := f .A && f .C && f .M && f .X
def forallHold (f : Hold → Bool) : Bool := f .h0 && f .h1 && f .h2 && f .h3
def forallCPC (f : CPC → Bool) : Bool :=
  f .p1 && f .p2 && f .cas && f .chk && f .fin && f .p3 && f .p3chk && f .endt
def forallAPC (f : APC → Bool) : Bool := f .idle && f .sethold && f .touch && f .check && f .settle
def forallPass (f : Pass → Bool) : Bool := f .p0 && f .p1 && f .p2
def forallAct (f : Act → Bool) : Bool :=
  f .p1 && f .p2go && f .p2skip && f .cas && f .chk && f .fin && f .p3 && f .p3chk && f .endt &&
  f .refill && f .sethold && f .touch && f .check && f .lsettle && f .kwrite && f .expire

theorem and_left {a b : Bool} (h : (a && b) = true) : a = true := by
  cases a <;> cases b <;> first | rfl | cases h
theorem and_right {a b : Bool} (h : (a && b) = true) : b = true := by
  cases a <;> cases b <;> first | rfl | cases h

theorem forallBool_ok {f} (h : forallBool f = true) (x : Bool) : f x = true := by
  unfold forallBool at h
  cases x
  · exact and_left h
  · exact and_right h
theorem forallPS_ok {f} (h : forallPS f = true) (x : PS) : f x = true := by
  unfold forallPS at h
  cases x
  · exact and_left (and_left (and_left h))
  · exact and_right (and_left (and_left h))
  · exact and_right (and_left h)
  · exact and_right h
theorem forallHold_ok {f} (h : forallHold f = true) (x : Hold) : f x = true := by
  unfold forallHold at h
  cases x
  · exact and_left (and_left (and_left h))
  · exact and_right (and_left (and_left h))
  · exact and_right (and_left h)
  · exact and_right h
theorem forallCPC_ok {f} (h : forallCPC f = true) (x : CPC) : f x = true := by
  unfold forallCPC at h
  cases x
  · exact and_left (and_left (and_left (and_left (and_left (and_left (and_left h))))))
  · exact and_right (and_left (and_left (and_left (and_left (and_left (and_left h))))))
  · exact and_right (and_left (and_left (and_left (and_left (and_left h)))))
  · exact and_right (and_left (and_left (and_left (and_left h))))
  · exact and_right (and_left (and_left (and_left h)))
  · exact and_right (and_left (and_left h))
  · exact and_right (and_left h)
  · exact and_right h
theorem forallAPC_ok {f} (h : forallAPC f = true) (x : APC) : f x = true := by
  unfold forallAPC at h
  cases x
  · exact and_left (and_left (and_left (and_left h)))
  · exact and_right (and_left (and_left (and_left h)))
  · exact and_right (and_left (and_left h))
  · exact and_right (and_left h)
  · exact and_right h
theorem forallPass_ok {f} (h : forallPass f = true) (x : Pass) : f x = true := by
  unfold forallPass at h
  cases x
  · exact and_left (and_left h)
  · exact and_right (and_left h)
  · exact and_right h
theorem forallAct_ok {f} (h : forallAct f = true) (x : Act) : f x = true := by
  unfold forallAct at h
  cases x
  · exact and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left h))))))))))))))
  · exact and_right (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left h))))))))))))))
  · exact and_right (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left h)))))))))))))
  · exact and_right (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left h))))))))))))
  · exact and_right (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left h)))))))))))
  · exact and_right (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left h))))))))))
  · exact and_right (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left h)))))))))
  · exact and_right (and_left (and_left (and_left (and_left (and_left (and_left (and_left (and_left h))))))))
  · exact and_right (and_left (and_left (and_left (and_left (and_left (and_left (and_left h)))))))
  · exact and_right (and_left (and_left (and_left (and_left (and_left (and_left h))))))
  · exact and_right (and_left (and_left (and_left (and_left (and_left h)))))
  · exact and_right (and_left (and_left (and_left (and_left h))))
  · exact and_right (and_left (and_left (and_left h)))
  · exact and_right (and_left (and_left h))
  · exact and_right (and_left h)
  · exact and_right h

/-- One step from an invariant state keeps the invariant. -/
def stepOK (p3 : Bool) (s : State) (a : Act) : Bool :=
  !(invB s && enabled s a) || invB (eff (fixedCfg p3) s a)

/-- Every (Phase 3 setting, state, action): 2 x 7680 x 16 cases. -/
def checkAll : Bool :=
  forallBool fun p3 => forallPS fun st => forallHold fun hold => forallCPC fun cpc =>
  forallAPC fun apc => forallBool fun fresh => forallPass fun p1s => forallBool fun efault =>
  forallAct fun a => stepOK p3 ⟨st, hold, cpc, apc, fresh, p1s, efault⟩ a

theorem checkAll_true : checkAll = true := by decide +kernel

theorem inv_step (p3 : Bool) (s s' : State) (h : SettleInv s) (hn : Next (fixedCfg p3) s s') :
    SettleInv s' := by
  obtain ⟨a, hg, rfl⟩ := hn
  obtain ⟨st, hold, cpc, apc, fresh, p1s, efault⟩ := s
  have hc := forallAct_ok (forallBool_ok (forallPass_ok (forallBool_ok (forallAPC_ok
    (forallCPC_ok (forallHold_ok (forallPS_ok (forallBool_ok checkAll_true p3) st) hold) cpc)
    apc) fresh) p1s) efault) a
  unfold stepOK at hc
  unfold SettleInv at h ⊢
  rw [h, hg] at hc
  exact hc

theorem inv_reachable (p3 : Bool) (s : State) (h : Reachable (fixedCfg p3) s) : SettleInv s := by
  induction h with
  | init hi => exact inv_init _ hi
  | step _ hn ih => exact inv_step p3 _ _ ih hn

/-- The fix: on the refill path no kernel write before the second Phase 1
    pass after malloc returns ever gets EFAULT, with or without Phase 3, for
    every cold floor. -/
theorem fixed_no_kernel_efault (p3 : Bool) (s : State) (h : Reachable (fixedCfg p3) s) :
    NoKernelEfault s :=
  inv_efault s (inv_reachable p3 s h)

-- ── Counterexamples ──────────────────────────────────────────────────────

/-- Run a schedule, checking each guard. `none` if a guard fails. -/
def run (c : Cfg) : State → List Act → Option State
  | s, [] => some s
  | s, a :: as => if enabled s a then run c (eff c s a) as else none

def masterCfg : Cfg := { settle := false, H := .h0, dekker := false, phase3 := false }
def noDekkerCfg : Cfg := { settle := true, H := .h3, dekker := false, phase3 := false }
def hold2Phase3Cfg : Cfg := { settle := true, H := .h2, dekker := true, phase3 := true }

/-- master: the refill hands out a slot on a compressed page; the kernel
    writes it. -/
theorem master_violates :
    (run masterCfg (initOf .X) [.refill, .kwrite]).map (·.efault) = some true := by rfl

/-- Settle without the compressor's re-check: Phase 2 picked the page before
    the hold was stored, the CAS lands after the settle returned. -/
theorem nodekker_violates :
    (run noDekkerCfg (initOf .A)
      [.p1, .p2go, .refill, .sethold, .touch, .check, .cas, .chk, .kwrite]).map (·.efault)
      = some true := by rfl

/-- A 2-tick hold under Phase 3: a Phase 1 pass between the hold store and the
    return uses one tick, the next uses the other, and Phase 3 arms the page
    (it ignores coldness) before the second Phase 1 pass after the return. -/
theorem hold2_phase3_violates :
    (run hold2Phase3Cfg (initOf .X)
      [.refill, .sethold, .p1, .touch, .check, .p2skip, .p3, .endt,
       .p1, .p2skip, .p3, .p3chk, .kwrite]).map (·.efault) = some true := by rfl

/-- The same schedule with the 3-tick hold: the hold is still positive at the
    second Phase 3, which therefore skips the page (no p3chk step to take). -/
theorem hold3_same_schedule_blocked :
    run (fixedCfg true) (initOf .X)
      [.refill, .sethold, .p1, .touch, .check, .p2skip, .p3, .endt,
       .p1, .p2skip, .p3, .p3chk, .kwrite] = none := by rfl

#print axioms fixed_no_kernel_efault
#print axioms master_violates
#print axioms nodekker_violates
#print axioms hold2_phase3_violates
#print axioms hold3_same_schedule_blocked
