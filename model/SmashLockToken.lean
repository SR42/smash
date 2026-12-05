/-
  Lean 4 companion to model/SmashLockToken.tla: per-page lock owner tokens
  across fork() (PR #153's one-word page lock; src/vm/page_state.h).

  A lock word is 0 (free) or the holder's token. In the parent, threads
  acquire/release; at fork only the Forker survives and gets a child token
  `ctok` (Linux: its parent token, the TLS counter survives fork; macOS: a
  fresh Mach port name, ANY value). The child then runs
  releaseForeignForFork (`reconcile`) single-threaded.

  Over an ARBITRARY thread type and page type, arbitrary nonzero tokens:
    * `fixed_safe` (record_forker, release_all given the forker holds no page
      lock across fork, linux): in the child
        NoFalseHeld  -- owner p = ctok  -> the forker held p at fork
        NoStaleOwner -- owner p ≠ 0     -> the forker held p and owner p = ctok
        ForkerKeeps  -- the forker held p -> owner p = ctok.
    * `macos_violates`: PR #153 @779e4e7 on macOS (keep words equal to the
      child's CURRENT token): if the child's port name equals the token of a
      vanished parent thread that held p, the child keeps p "held by this
      thread" -> the fault handler bails (chained SIGSEGV) / lock() spins.
  No `sorry`; `#print axioms` at the end.
-/

set_option linter.unusedSectionVars false
set_option linter.deprecated false

namespace SmashLockToken

inductive Variant where
  | macosCurrent | recordForker | releaseAll | linux
  deriving DecidableEq, Repr

inductive Phase where
  | parent | forked | child
  deriving DecidableEq, Repr

variable {τ π : Type} [DecidableEq π]

structure State (π : Type) where
  owner : π → Nat
  phase : Phase
  ctok  : Nat
  fheld : π → Bool          -- ghost: the forker held p at fork

/-- Configuration: parent tokens, the forker, whether the forker may hold a
    page lock across fork (release_all's premise). -/
structure Cfg (τ : Type) where
  tok : τ → Nat
  forker : τ
  forkerMayHold : Bool

def init : State π := { owner := fun _ => 0, phase := .parent, ctok := 0, fheld := fun _ => false }

def reconcile (v : Variant) (c : Cfg τ) (s : State π) (p : π) : Nat :=
  if s.owner p = 0 then 0 else
  match v with
  | .macosCurrent | .linux => if s.owner p = s.ctok then s.ctok else 0
  | .recordForker => if s.owner p = c.tok c.forker then s.ctok else 0
  | .releaseAll => 0

inductive Step (v : Variant) (c : Cfg τ) : State π → State π → Prop
  | acquire (s : State π) (t : τ) (p : π) (hph : s.phase = .parent) (h0 : s.owner p = 0)
      (hf : t = c.forker → c.forkerMayHold = true) :
      Step v c s { s with owner := fun q => if q = p then c.tok t else s.owner q }
  | release (s : State π) (t : τ) (p : π) (hph : s.phase = .parent)
      (ho : s.owner p = c.tok t) :
      Step v c s { s with owner := fun q => if q = p then 0 else s.owner q }
  | fork (s : State π) (ct : Nat) (hph : s.phase = .parent) (hct : ct ≠ 0)
      (hlin : v = .linux → ct = c.tok c.forker) :
      Step v c s { s with phase := .forked, ctok := ct,
                          fheld := fun p => decide (s.owner p = c.tok c.forker) }
  | reconcile (s : State π) (hph : s.phase = .forked) :
      Step v c s { s with owner := reconcile v c s, phase := .child }

inductive Reachable (v : Variant) (c : Cfg τ) : State π → Prop
  | init : Reachable v c init
  | step {s t : State π} : Reachable v c s → Step v c s t → Reachable v c t

def NoFalseHeld (s : State π) : Prop := s.phase = .child → ∀ p, s.owner p = s.ctok → s.fheld p = true
def NoStaleOwner (s : State π) : Prop :=
  s.phase = .child → ∀ p, s.owner p ≠ 0 → s.fheld p = true ∧ s.owner p = s.ctok
def ForkerKeeps (s : State π) : Prop := s.phase = .child → ∀ p, s.fheld p = true → s.owner p = s.ctok

/-- The fixed variants (release_all only under its premise). -/
def Fixed (v : Variant) (c : Cfg τ) : Prop :=
  v = .recordForker ∨ v = .linux ∨ (v = .releaseAll ∧ c.forkerMayHold = false)

structure Inv (v : Variant) (c : Cfg τ) (s : State π) : Prop where
  noHold : c.forkerMayHold = false → s.phase ≠ .child → ∀ p, s.owner p ≠ c.tok c.forker
  forked : s.phase = .forked → (∀ p, s.fheld p = decide (s.owner p = c.tok c.forker)) ∧
             s.ctok ≠ 0 ∧ (v = .linux → s.ctok = c.tok c.forker)
  child  : NoFalseHeld s ∧ NoStaleOwner s ∧ ForkerKeeps s

/-- Hypotheses on the configuration, as in the TLA+ Init: tokens are nonzero
    and injective (distinct live threads have distinct tokens). -/
structure GoodCfg (c : Cfg τ) : Prop where
  nonzero : ∀ t, c.tok t ≠ 0
  inj     : ∀ t, c.tok t = c.tok c.forker → t = c.forker

theorem inv_init (v : Variant) (c : Cfg τ) (hc : GoodCfg c) : Inv v c (init : State π) :=
  ⟨fun _ _ p h => hc.nonzero c.forker h.symm, fun h => by simp [init] at h,
   ⟨fun h => by simp [init] at h, fun h => by simp [init] at h, fun h => by simp [init] at h⟩⟩

theorem child_props (v : Variant) (c : Cfg τ) (hfix : Fixed v c) (hc : GoodCfg c)
    (s : State π) (hn : c.forkerMayHold = false → ∀ p, s.owner p ≠ c.tok c.forker)
    (hfh : ∀ p, s.fheld p = decide (s.owner p = c.tok c.forker))
    (hct : s.ctok ≠ 0) (hlin : v = .linux → s.ctok = c.tok c.forker) :
    let t : State π := { s with owner := reconcile v c s, phase := .child }
    NoFalseHeld t ∧ NoStaleOwner t ∧ ForkerKeeps t := by
  intro t
  -- After reconcile, a word is ctok exactly when the forker held it.
  have key : ∀ p, reconcile v c s p = (if s.owner p = c.tok c.forker then s.ctok else 0) := by
    intro p
    unfold reconcile
    by_cases h0 : s.owner p = 0
    · rw [if_pos h0, h0, if_neg (fun e => hc.nonzero c.forker e.symm)]
    · rw [if_neg h0]
      rcases hfix with hv | hv | ⟨hv, hmh⟩
      · subst hv; rfl
      · subst hv; show (if s.owner p = s.ctok then s.ctok else 0) = _
        rw [hlin rfl]
      · subst hv; show 0 = _
        rw [if_neg (hn hmh p)]
  refine ⟨fun _ p hp => ?_, fun _ p hp => ?_, fun _ p hp => ?_⟩
  · show s.fheld p = true
    have hp' : reconcile v c s p = s.ctok := hp
    rw [key] at hp'
    rw [hfh]
    by_cases h : s.owner p = c.tok c.forker
    · exact decide_eq_true h
    · rw [if_neg h] at hp'; exact absurd hp'.symm hct
  · have hp' : reconcile v c s p ≠ 0 := hp
    rw [key] at hp'
    by_cases h : s.owner p = c.tok c.forker
    · refine ⟨by rw [hfh]; exact decide_eq_true h, ?_⟩
      show reconcile v c s p = s.ctok
      rw [key, if_pos h]
    · rw [if_neg h] at hp'; exact absurd rfl hp'
  · show reconcile v c s p = s.ctok
    rw [hfh] at hp
    rw [key, if_pos (of_decide_eq_true hp)]

theorem inv_step (v : Variant) (c : Cfg τ) (hfix : Fixed v c) (hc : GoodCfg c)
    {s t : State π} (hi : Inv v c s) (hs : Step v c s t) : Inv v c t := by
  obtain ⟨hn, hk, hch⟩ := hi
  cases hs with
  | acquire t p hph h0 hf =>
    refine ⟨?_, fun e => by simp [hph] at e,
            ⟨fun e => by simp [hph] at e, fun e => by simp [hph] at e,
             fun e => by simp [hph] at e⟩⟩
    intro hmh _ q
    show (if q = p then c.tok t else s.owner q) ≠ c.tok c.forker
    by_cases hq : q = p
    · rw [if_pos hq]
      intro he
      have := hf (hc.inj t he)
      rw [hmh] at this; cases this
    · rw [if_neg hq]; exact hn hmh (by rw [hph]; decide) q
  | release t p hph ho =>
    refine ⟨?_, fun e => by simp [hph] at e,
            ⟨fun e => by simp [hph] at e, fun e => by simp [hph] at e,
             fun e => by simp [hph] at e⟩⟩
    intro hmh _ q
    show (if q = p then 0 else s.owner q) ≠ c.tok c.forker
    by_cases hq : q = p
    · rw [if_pos hq]; exact fun e => hc.nonzero _ e.symm
    · rw [if_neg hq]; exact hn hmh (by rw [hph]; decide) q
  | fork ct hph hct hlin =>
    refine ⟨fun hmh _ q => hn hmh (by rw [hph]; decide) q, fun _ => ⟨fun _ => rfl, hct, hlin⟩,
            ⟨fun e => by simp at e, fun e => by simp at e, fun e => by simp at e⟩⟩
  | reconcile hph =>
    obtain ⟨hfh, hct, hlin⟩ := hk hph
    exact ⟨fun _ e => absurd rfl e, fun e => by simp at e,
           child_props v c hfix hc s (fun hmh => hn hmh (by rw [hph]; decide)) hfh hct hlin⟩

theorem reachable_inv (v : Variant) (c : Cfg τ) (hfix : Fixed v c) (hc : GoodCfg c)
    {s : State π} (h : Reachable v c s) : Inv v c s := by
  induction h with
  | init => exact inv_init v c hc
  | step _ hs ih => exact inv_step v c hfix hc ih hs

/-- Headline: record_forker, linux, and release_all (forker holds nothing)
    leave no stale owner and no false "held by this thread" in the child. -/
theorem fixed_safe (v : Variant) (c : Cfg τ) (hfix : Fixed v c) (hc : GoodCfg c)
    {s : State π} (h : Reachable v c s) :
    NoFalseHeld s ∧ NoStaleOwner s ∧ ForkerKeeps s :=
  (reachable_inv v c hfix hc h).child

-- ── macOS (PR #153 @779e4e7): token collision ──────────────────────────────

/-- Two threads (forker = false, holder = true), one page. -/
def cex : Cfg Bool := { tok := fun t => if t then 2 else 1, forker := false, forkerMayHold := true }

def c1 : State Unit := { (init : State Unit) with owner := fun q => if q = () then 2 else 0 }
def c2 : State Unit := { c1 with phase := .forked, ctok := 2,
                                 fheld := fun p => decide (c1.owner p = cex.tok cex.forker) }
def c3 : State Unit := { c2 with owner := reconcile .macosCurrent cex c2, phase := .child }

theorem macos_reaches : Reachable .macosCurrent cex c3 :=
  .step (.step (.step .init
    (Step.acquire _ true () rfl rfl (fun h => by cases h)))
    (Step.fork _ 2 rfl (by decide) (fun h => by cases h)))
    (Step.reconcile _ rfl)

/-- The child's thread got port name 2 = the vanished holder's token: the
    page stays locked "by this thread" although the forker never held it. -/
theorem macos_violates :
    ∃ s : State Unit, Reachable .macosCurrent cex s ∧ ¬ NoFalseHeld s ∧ ¬ NoStaleOwner s :=
  ⟨c3, macos_reaches,
   fun h => by have := h rfl () rfl; exact absurd this (by decide),
   fun h => by have := (h rfl () (by decide)).1; exact absurd this (by decide)⟩

end SmashLockToken

#print axioms SmashLockToken.fixed_safe
#print axioms SmashLockToken.macos_violates
