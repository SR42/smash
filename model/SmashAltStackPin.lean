/-
  Lean 4 formalization of the alternate-signal-stack pins (companion to
  model/SmashAltStackPin.tla; code in smash_heap.h AltStackPins /
  sigaltstackPinned and the sigaltstack interposers).

  The kernel writes every SA_ONSTACK signal frame (smash's own fault signal
  included) onto the registered alternate stack; on a page smash compressed
  that kernel-mode write fails and the process is killed. An app's malloc'd
  alternate stack (Ruby: one per thread) is smash heap memory.

  One thread registers stack A, replaces it by B, disables it. The
  compressor may compress any UNPINNED stack at any time; a pin settles the
  page (not compressed). A signal may arrive at any time and is delivered on
  the registered stack: fatal iff that stack is compressed.

  Programs:
    • fixed       pin A, reg A, pin B, reg B, unpin A, dis, unpin B
    • nopin       reg A, reg B, dis                     (master)
    • unpinfirst  pin A, reg A, unpin A, reg B, pin B, unpin B, dis

  Results:
    • `reachable_safe`          — fixed: no fatal signal in any reachable
      state, the registered stack is always pinned and resident, and every
      pin is released at the end (inductive invariant `Inv`).
    • `nopin_reaches_fatal`, `unpinfirst_reaches_fatal` — both buggy
      programs reach a killed state.
-/

namespace SmashAltStackPin

inductive Stk where
  | a | b
  deriving DecidableEq, Repr

inductive Op where
  | pin (s : Stk) | unpin (s : Stk) | reg (s : Stk) | dis
  deriving DecidableEq, Repr

structure St where
  pc     : Nat
  reg    : Option Stk
  pA     : Nat
  pB     : Nat
  cA     : Bool
  cB     : Bool
  killed : Bool
  deriving DecidableEq, Repr

def comp (s : St) : Stk → Bool
  | .a => s.cA
  | .b => s.cB

def applyOp : Op → St → St
  | .pin .a,   s => { s with pA := s.pA + 1, cA := false }
  | .pin .b,   s => { s with pB := s.pB + 1, cB := false }
  | .unpin .a, s => { s with pA := s.pA - 1 }
  | .unpin .b, s => { s with pB := s.pB - 1 }
  | .reg x,    s => { s with reg := some x }
  | .dis,      s => { s with reg := none }

def fixedProg : Nat → Option Op
  | 0 => some (.pin .a)
  | 1 => some (.reg .a)
  | 2 => some (.pin .b)
  | 3 => some (.reg .b)
  | 4 => some (.unpin .a)
  | 5 => some .dis
  | 6 => some (.unpin .b)
  | _ => none

def nopinProg : Nat → Option Op
  | 0 => some (.reg .a)
  | 1 => some (.reg .b)
  | 2 => some .dis
  | _ => none

def unpinfirstProg : Nat → Option Op
  | 0 => some (.pin .a)
  | 1 => some (.reg .a)
  | 2 => some (.unpin .a)
  | 3 => some (.reg .b)
  | 4 => some (.pin .b)
  | 5 => some (.unpin .b)
  | 6 => some .dis
  | _ => none

/-- Thread step, compressor, signal delivery. -/
inductive Step (prog : Nat → Option Op) : St → St → Prop where
  | thread {s : St} {op : Op} : s.killed = false → prog s.pc = some op →
      Step prog s { applyOp op s with pc := s.pc + 1 }
  | compA {s : St} : s.killed = false → s.pA = 0 → s.cA = false →
      Step prog s { s with cA := true }
  | compB {s : St} : s.killed = false → s.pB = 0 → s.cB = false →
      Step prog s { s with cB := true }
  | signal {s : St} {x : Stk} : s.killed = false → s.reg = some x →
      Step prog s { s with killed := comp s x }

/-- Initial states: malloc'd memory may already be cold (cA, cB arbitrary). -/
def Init (s : St) : Prop :=
  s.pc = 0 ∧ s.reg = none ∧ s.pA = 0 ∧ s.pB = 0 ∧ s.killed = false

inductive Reachable (prog : Nat → Option Op) : St → Prop where
  | init {s : St} : Init s → Reachable prog s
  | step {s t : St} : Reachable prog s → Step prog s t → Reachable prog t

-- ── Fixed program: inductive invariant ──────────────────────────────────────

def Inv (s : St) : Prop :=
  s.killed = false ∧ s.pc ≤ 7 ∧
  (s.pc = 0 → s.reg = none ∧ s.pA = 0 ∧ s.pB = 0) ∧
  (s.pc = 1 → s.reg = none ∧ s.pA = 1 ∧ s.cA = false ∧ s.pB = 0) ∧
  (s.pc = 2 → s.reg = some .a ∧ s.pA = 1 ∧ s.cA = false ∧ s.pB = 0) ∧
  (s.pc = 3 → s.reg = some .a ∧ s.pA = 1 ∧ s.cA = false ∧ s.pB = 1 ∧ s.cB = false) ∧
  (s.pc = 4 → s.reg = some .b ∧ s.pA = 1 ∧ s.cA = false ∧ s.pB = 1 ∧ s.cB = false) ∧
  (s.pc = 5 → s.reg = some .b ∧ s.pA = 0 ∧ s.pB = 1 ∧ s.cB = false) ∧
  (s.pc = 6 → s.reg = none ∧ s.pA = 0 ∧ s.pB = 1) ∧
  (s.pc = 7 → s.reg = none ∧ s.pA = 0 ∧ s.pB = 0)

theorem pc_cases (n : Nat) (h : n ≤ 7) :
    n = 0 ∨ n = 1 ∨ n = 2 ∨ n = 3 ∨ n = 4 ∨ n = 5 ∨ n = 6 ∨ n = 7 := by
  match n, h with
  | 0, _ => exact Or.inl rfl
  | 1, _ => exact Or.inr (Or.inl rfl)
  | 2, _ => exact Or.inr (Or.inr (Or.inl rfl))
  | 3, _ => exact Or.inr (Or.inr (Or.inr (Or.inl rfl)))
  | 4, _ => exact Or.inr (Or.inr (Or.inr (Or.inr (Or.inl rfl))))
  | 5, _ => exact Or.inr (Or.inr (Or.inr (Or.inr (Or.inr (Or.inl rfl)))))
  | 6, _ => exact Or.inr (Or.inr (Or.inr (Or.inr (Or.inr (Or.inr (Or.inl rfl))))))
  | 7, _ => exact Or.inr (Or.inr (Or.inr (Or.inr (Or.inr (Or.inr (Or.inr rfl))))))
  | k + 8, h => exact absurd (Nat.le_trans (Nat.le_add_left 8 k) h) (by decide)

theorem inv_init (s : St) (h : Init s) : Inv s := by
  obtain ⟨hpc, hr, ha, hb, hk⟩ := h
  refine ⟨hk, by rw [hpc]; decide, fun _ => ⟨hr, ha, hb⟩, ?_, ?_, ?_, ?_, ?_, ?_, ?_⟩ <;>
    intro h <;> rw [hpc] at h <;> exact absurd h (by decide)

theorem inv_step (s t : St) (hi : Inv s) (hs : Step fixedProg s t) : Inv t := by
  obtain ⟨hk, hle, h0, h1, h2, h3, h4, h5, h6, h7⟩ := hi
  cases hs with
  | thread _ hop =>
    have : s.pc = 0 ∨ s.pc = 1 ∨ s.pc = 2 ∨ s.pc = 3 ∨ s.pc = 4 ∨ s.pc = 5 ∨
        s.pc = 6 ∨ s.pc = 7 := pc_cases s.pc hle
    rcases this with hp | hp | hp | hp | hp | hp | hp | hp
    · obtain ⟨hr, ha, hb⟩ := h0 hp
      simp [fixedProg, hp] at hop; subst hop
      simp [Inv, applyOp, hp, hr, ha, hb, hk]
    · obtain ⟨hr, ha, hca, hb⟩ := h1 hp
      simp [fixedProg, hp] at hop; subst hop
      simp [Inv, applyOp, hp, ha, hca, hb, hk]
    · obtain ⟨hr, ha, hca, hb⟩ := h2 hp
      simp [fixedProg, hp] at hop; subst hop
      simp [Inv, applyOp, hp, hr, ha, hca, hb, hk]
    · obtain ⟨hr, ha, hca, hb, hcb⟩ := h3 hp
      simp [fixedProg, hp] at hop; subst hop
      simp [Inv, applyOp, hp, ha, hca, hb, hcb, hk]
    · obtain ⟨hr, ha, hca, hb, hcb⟩ := h4 hp
      simp [fixedProg, hp] at hop; subst hop
      simp [Inv, applyOp, hp, hr, ha, hb, hcb, hk]
    · obtain ⟨hr, ha, hb, hcb⟩ := h5 hp
      simp [fixedProg, hp] at hop; subst hop
      simp [Inv, applyOp, hp, ha, hb, hk]
    · obtain ⟨hr, ha, hb⟩ := h6 hp
      simp [fixedProg, hp] at hop; subst hop
      -- (by hand: `simp` here pulls in Classical.choice)
      have hp7 : s.pc + 1 = 7 := by rw [hp]
      refine ⟨hk, Nat.le_of_eq hp7, ?_, ?_, ?_, ?_, ?_, ?_, ?_,
        fun _ => ⟨hr, ha, by show s.pB - 1 = 0; rw [hb]⟩⟩ <;>
        intro h <;> exact absurd (hp7.symm.trans h) (by decide)
    · simp [fixedProg, hp] at hop
  | compA _ hpa _ =>
    refine ⟨hk, hle, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_⟩ <;> intro hp <;> simp_all
  | compB _ hpb _ =>
    refine ⟨hk, hle, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_⟩ <;> intro hp <;> simp_all
  | @signal x _ hreg =>
    have hc : comp s x = false := by
      have : s.pc = 0 ∨ s.pc = 1 ∨ s.pc = 2 ∨ s.pc = 3 ∨ s.pc = 4 ∨ s.pc = 5 ∨
          s.pc = 6 ∨ s.pc = 7 := pc_cases s.pc hle
      rcases this with hp | hp | hp | hp | hp | hp | hp | hp
      · simp_all
      · simp_all
      · obtain ⟨hr, -, hca, -⟩ := h2 hp
        rw [hr] at hreg; cases hreg; simp [comp, hca]
      · obtain ⟨hr, -, hca, -⟩ := h3 hp
        rw [hr] at hreg; cases hreg; simp [comp, hca]
      · obtain ⟨hr, -, -, -, hcb⟩ := h4 hp
        rw [hr] at hreg; cases hreg; simp [comp, hcb]
      · obtain ⟨hr, -, -, hcb⟩ := h5 hp
        rw [hr] at hreg; cases hreg; simp [comp, hcb]
      · simp_all
      · simp_all
    exact ⟨hc, hle, h0, h1, h2, h3, h4, h5, h6, h7⟩

theorem reachable_inv (s : St) (h : Reachable fixedProg s) : Inv s := by
  induction h with
  | init hi => exact inv_init _ hi
  | step _ hs ih => exact inv_step _ _ ih hs

/-- Fixed program: no signal is ever fatal; the registered stack is pinned
    and not compressed; all pins are released once the program has ended. -/
theorem reachable_safe (s : St) (h : Reachable fixedProg s) :
    s.killed = false ∧
    (s.reg = some .a → s.pA > 0 ∧ s.cA = false) ∧
    (s.reg = some .b → s.pB > 0 ∧ s.cB = false) ∧
    (s.pc = 7 → s.pA = 0 ∧ s.pB = 0) := by
  obtain ⟨hk, hle, h0, h1, h2, h3, h4, h5, h6, h7⟩ := reachable_inv s h
  refine ⟨hk, ?_, ?_, fun hp => (h7 hp).2⟩
  · intro hr
    have : s.pc = 0 ∨ s.pc = 1 ∨ s.pc = 2 ∨ s.pc = 3 ∨ s.pc = 4 ∨ s.pc = 5 ∨
        s.pc = 6 ∨ s.pc = 7 := pc_cases s.pc hle
    rcases this with hp | hp | hp | hp | hp | hp | hp | hp <;> simp_all
  · intro hr
    have : s.pc = 0 ∨ s.pc = 1 ∨ s.pc = 2 ∨ s.pc = 3 ∨ s.pc = 4 ∨ s.pc = 5 ∨
        s.pc = 6 ∨ s.pc = 7 := pc_cases s.pc hle
    rcases this with hp | hp | hp | hp | hp | hp | hp | hp <;> simp_all

-- ── Buggy programs reach a fatal signal ─────────────────────────────────────

def s0 : St := { pc := 0, reg := none, pA := 0, pB := 0, cA := false, cB := false, killed := false }

/-- master (no pins): register A, the compressor compresses it, a signal. -/
theorem nopin_reaches_fatal :
    ∃ s, Reachable nopinProg s ∧ s.killed = true := by
  have r0 : Reachable nopinProg s0 := .init ⟨rfl, rfl, rfl, rfl, rfl⟩
  have r1 : Reachable nopinProg { applyOp (.reg .a) s0 with pc := s0.pc + 1 } :=
    .step r0 (.thread rfl rfl)
  have r2 : Reachable nopinProg
      { ({ applyOp (.reg .a) s0 with pc := s0.pc + 1 } : St) with cA := true } :=
    .step r1 (.compA rfl rfl rfl)
  exact ⟨_, .step r2 (.signal (x := .a) rfl rfl), rfl⟩

/-- Pins, but A is unpinned before B is registered: compressed while still
    registered, then a signal. -/
theorem unpinfirst_reaches_fatal :
    ∃ s, Reachable unpinfirstProg s ∧ s.killed = true := by
  have r0 : Reachable unpinfirstProg s0 := .init ⟨rfl, rfl, rfl, rfl, rfl⟩
  have r1 := Reachable.step r0 (Step.thread (op := .pin .a) rfl rfl)
  have r2 := Reachable.step r1 (Step.thread (op := .reg .a) rfl rfl)
  have r3 := Reachable.step r2 (Step.thread (op := .unpin .a) rfl rfl)
  have r4 := Reachable.step r3 (Step.compA rfl rfl rfl)
  exact ⟨_, .step r4 (.signal (x := .a) rfl rfl), rfl⟩

end SmashAltStackPin

#print axioms SmashAltStackPin.inv_step
#print axioms SmashAltStackPin.reachable_safe
#print axioms SmashAltStackPin.nopin_reaches_fatal
#print axioms SmashAltStackPin.unpinfirst_reaches_fatal
