/-
  Lean 4 formalization of the fork gate's bounded slot table
  (companion to model/SmashForkGate.tla; code in src/util/fork_gate.h).

  Gated sections enter() before taking a page lock and leave() after; the
  fork prepare closes the gate and waits until no slot is held. A thread
  inside a section can enter again (pinWaitPage -> pinWaitIndex's tryEnter;
  a fault inside a section). The table has K slots.

  Master: every entry, nested or not, waits for a free slot. With every slot
  held by a thread about to nest, none of them can move (the akka-uct hang).
  Fix: on a full table, a nested entry goes in without a slot (kNoSlot).

  Application threads are indexed by Nat, slots by Fin K. The compressor's
  entries (tryEnter gives up on a full table; an exempt enter goes in
  slotless, covered by pauseForFork's tick wait, model/SmashForkPause) are
  checked in the TLA+ model only.

  Results:
    • `reachable_forkSafe` — with the fix, no thread is inside a section in
      any reachable state where fork() runs (inductive invariant `Inv`), for
      every K and any number of threads.
    • `fixed_nested_enabled` — with the fix, a nested entry can always step.
    • `master_nested_stuck` — on master, a thread at a nested entry on a full
      table has no step at all: no transition moves it.
    • `master_all_stuck` — on master, if every slot is held by a thread at a
      nested entry, every slot stays held by the same thread after any step:
      the table never drains, so close() (Drain) never completes either.
-/

namespace SmashForkGate

inductive PC where
  | idle | oclaim | ocheck | owait | inOuter | nclaim | inNested | leaveOuter
  deriving DecidableEq, Repr

inductive FPC where
  | fidle | drain | pause | forked
  deriving DecidableEq, Repr

inductive Inner (K : Nat) where
  | none | slot (k : Fin K) | noslot

open PC FPC

/-- In a gated section: the outer entry passed its closed check. -/
def inSec : PC → Bool
  | inOuter | nclaim | inNested | leaveOuter => true
  | idle | oclaim | ocheck | owait => false

structure St (K : Nat) where
  owner  : Fin K → Option Nat     -- none: free
  pc     : Nat → PC
  outer  : Nat → Option (Fin K)
  inner  : Nat → Inner K
  closed : Bool
  fpc    : FPC

def upd {α β : Type} [DecidableEq α] (f : α → β) (a : α) (b : β) : α → β :=
  fun x => if x = a then b else f x

@[simp] theorem upd_same {α β : Type} [DecidableEq α] (f : α → β) (a : α) (b : β) :
    upd f a b a = b := by simp [upd]
@[simp] theorem upd_other {α β : Type} [DecidableEq α] (f : α → β) {a x : α} (b : β)
    (h : x ≠ a) : upd f a b x = f x := by simp [upd, h]

def init (K : Nat) : St K :=
  { owner := fun _ => none, pc := fun _ => idle, outer := fun _ => none,
    inner := fun _ => .none, closed := false, fpc := fidle }

def releaseInner {K : Nat} (o : Fin K → Option Nat) : Inner K → (Fin K → Option Nat)
  | .slot k => upd o k none
  | .none => o
  | .noslot => o

/-- One step. `fix` selects the fixed nested entry. -/
inductive Step {K : Nat} (fix : Bool) : St K → St K → Prop where
  | start (s : St K) (t : Nat) : s.pc t = idle →
      Step fix s { s with pc := upd s.pc t oclaim }
  | oclaim (s : St K) (t : Nat) (k : Fin K) : s.pc t = oclaim → s.owner k = none →
      Step fix s { s with owner := upd s.owner k (some t), outer := upd s.outer t (some k),
                          pc := upd s.pc t ocheck }
  | ocheckOpen (s : St K) (t : Nat) : s.pc t = ocheck → s.closed = false →
      Step fix s { s with pc := upd s.pc t inOuter }
  | ocheckClosed (s : St K) (t : Nat) (k : Fin K) : s.pc t = ocheck → s.closed = true →
      s.outer t = some k →
      Step fix s { s with owner := upd s.owner k none, outer := upd s.outer t none,
                          pc := upd s.pc t owait }
  | owait (s : St K) (t : Nat) : s.pc t = owait → s.closed = false →
      Step fix s { s with pc := upd s.pc t oclaim }
  | nest (s : St K) (t : Nat) : s.pc t = inOuter →
      Step fix s { s with pc := upd s.pc t nclaim }
  | nclaimSlot (s : St K) (t : Nat) (k : Fin K) : s.pc t = nclaim → s.owner k = none →
      Step fix s { s with owner := upd s.owner k (some t), inner := upd s.inner t (.slot k),
                          pc := upd s.pc t inNested }
  | nclaimNoSlot (s : St K) (t : Nat) : fix = true → s.pc t = nclaim →
      (∀ k, s.owner k ≠ none) →
      Step fix s { s with inner := upd s.inner t .noslot, pc := upd s.pc t inNested }
  | nleave (s : St K) (t : Nat) : s.pc t = inNested →
      Step fix s { s with owner := releaseInner s.owner (s.inner t),
                          inner := upd s.inner t .none, pc := upd s.pc t leaveOuter }
  | oleave (s : St K) (t : Nat) (k : Fin K) : s.pc t = leaveOuter → s.outer t = some k →
      Step fix s { s with owner := upd s.owner k none, outer := upd s.outer t none,
                          pc := upd s.pc t idle }
  | fclose (s : St K) : s.fpc = fidle → Step fix s { s with closed := true, fpc := drain }
  | fdrain (s : St K) : s.fpc = drain → (∀ k, s.owner k = none) →
      Step fix s { s with fpc := pause }
  | fpause (s : St K) : s.fpc = pause → Step fix s { s with fpc := forked }
  | fopen (s : St K) : s.fpc = forked → Step fix s { s with closed := false, fpc := fidle }

inductive Reachable {K : Nat} (fix : Bool) : St K → Prop where
  | init : Reachable fix (init K)
  | step {s s' : St K} : Reachable fix s → Step fix s s' → Reachable fix s'

/-- fork() never runs with a thread inside a section. -/
def ForkSafe {K : Nat} (s : St K) : Prop := s.fpc = forked → ∀ t, inSec (s.pc t) = false

/-- Inductive invariant. -/
structure Inv {K : Nat} (s : St K) : Prop where
  own_outer : ∀ t k, s.outer t = some k → s.owner k = some t
  held      : ∀ t, (s.pc t = ocheck ∨ inSec (s.pc t) = true) → s.outer t ≠ none
  own_inner : ∀ t k, s.inner t = .slot k →
                s.pc t = inNested ∧ s.owner k = some t ∧ s.outer t ≠ some k
  closedF   : s.fpc ≠ fidle → s.closed = true
  drained   : (s.fpc = pause ∨ s.fpc = forked) → ∀ t, inSec (s.pc t) = false

/-- Program counters outside a section that hold no slot. -/
def idleish : PC → Bool
  | idle | oclaim | owait => true
  | ocheck | inOuter | nclaim | inNested | leaveOuter => false

theorem not_held_idleish {p : PC} (h : idleish p = true) : ¬(p = ocheck ∨ inSec p = true) := by
  intro h'; cases p <;> cases h <;> (cases h' with | inl e => cases e | inr e => cases e)

theorem inSec_idleish {p : PC} (h : idleish p = true) : inSec p = false := by
  cases p <;> first | rfl | cases h

theorem inv_init (K : Nat) : Inv (init K) where
  own_outer := fun _ _ h => by cases h
  held := fun _ h => absurd h (not_held_idleish (p := idle) rfl)
  own_inner := fun _ _ h => by cases h
  closedF := fun h => absurd rfl h
  drained := fun _ _ => rfl

theorem inv_step {K : Nat} {fix : Bool} {s s' : St K} (hi : Inv s) (hs : Step fix s s') :
    Inv s' := by
  obtain ⟨own_outer, held, own_inner, closedF, drained⟩ := hi
  cases hs with
  | start t hpc =>
    refine ⟨own_outer, ?_, ?_, closedF, ?_⟩
    · intro u hu; by_cases h : u = t
      · subst h; simp only [upd_same] at hu; exact absurd hu (not_held_idleish rfl)
      · simp [h] at hu; exact held u hu
    · intro u k hu; by_cases h : u = t
      · subst h; have := (own_inner u k hu).1; rw [hpc] at this; cases this
      · simpa [h] using own_inner u k hu
    · intro hf u; by_cases h : u = t
      · subst h; simp only [upd_same]; rfl
      · simpa [h] using drained hf u
  | oclaim t k hpc hfree =>
    refine ⟨?_, ?_, ?_, closedF, ?_⟩
    · intro u j hu; by_cases h : u = t
      · subst h; simp at hu; subst hu; simp
      · simp [h] at hu
        have hj := own_outer u j hu
        have : j ≠ k := by intro e; subst e; rw [hfree] at hj; cases hj
        simp [this, hj]
    · intro u hu; by_cases h : u = t
      · subst h; simp
      · simp [h] at hu ⊢; exact held u hu
    · intro u j hu; by_cases h : u = t
      · subst h; have := (own_inner u j hu).1; rw [hpc] at this; cases this
      · obtain ⟨a, b, c⟩ := own_inner u j hu
        have : j ≠ k := by intro e; subst e; rw [hfree] at b; cases b
        exact ⟨by simp [h, a], by simp [this, b], by simp [h, c]⟩
    · intro hf u; by_cases h : u = t
      · subst h; simp only [upd_same]; rfl
      · simpa [h] using drained hf u
  | ocheckOpen t hpc hcl =>
    refine ⟨own_outer, ?_, ?_, closedF, ?_⟩
    · intro u hu; by_cases h : u = t
      · subst h; exact held u (Or.inl hpc)
      · simp [h] at hu; exact held u hu
    · intro u k hu; by_cases h : u = t
      · subst h; have := (own_inner u k hu).1; rw [hpc] at this; cases this
      · simpa [h] using own_inner u k hu
    · intro hf
      have : s.closed = true := closedF (by intro e; rw [e] at hf; simp at hf)
      rw [hcl] at this; cases this
  | ocheckClosed t k hpc hcl hout =>
    have hk := own_outer t k hout
    refine ⟨?_, ?_, ?_, closedF, ?_⟩
    · intro u j hu; by_cases h : u = t
      · subst h; simp at hu
      · simp [h] at hu
        have hj := own_outer u j hu
        have : j ≠ k := by intro e; subst e; rw [hk] at hj; cases hj; exact h rfl
        simp [this, hj]
    · intro u hu; by_cases h : u = t
      · subst h; simp only [upd_same] at hu; exact absurd hu (not_held_idleish rfl)
      · simp [h] at hu ⊢; exact held u hu
    · intro u j hu; by_cases h : u = t
      · subst h; have := (own_inner u j hu).1; rw [hpc] at this; cases this
      · obtain ⟨a, b, c⟩ := own_inner u j hu
        have : j ≠ k := by intro e; subst e; rw [hk] at b; cases b; exact h rfl
        exact ⟨by simp [h, a], by simp [this, b], by simp [h, c]⟩
    · intro hf u; by_cases h : u = t
      · subst h; simp only [upd_same]; rfl
      · simpa [h] using drained hf u
  | owait t hpc hcl =>
    refine ⟨own_outer, ?_, ?_, closedF, ?_⟩
    · intro u hu; by_cases h : u = t
      · subst h; simp only [upd_same] at hu; exact absurd hu (not_held_idleish rfl)
      · simp [h] at hu; exact held u hu
    · intro u k hu; by_cases h : u = t
      · subst h; have := (own_inner u k hu).1; rw [hpc] at this; cases this
      · simpa [h] using own_inner u k hu
    · intro hf u; by_cases h : u = t
      · subst h; simp only [upd_same]; rfl
      · simpa [h] using drained hf u
  | nest t hpc =>
    refine ⟨own_outer, ?_, ?_, closedF, ?_⟩
    · intro u hu; by_cases h : u = t
      · subst h; exact held u (Or.inr (by rw [hpc]; rfl))
      · simp [h] at hu; exact held u hu
    · intro u k hu; by_cases h : u = t
      · subst h; have := (own_inner u k hu).1; rw [hpc] at this; cases this
      · simpa [h] using own_inner u k hu
    · intro hf u; by_cases h : u = t
      · subst h; have := drained hf u; rw [hpc] at this; cases this
      · simpa [h] using drained hf u
  | nclaimSlot t k hpc hfree =>
    refine ⟨?_, ?_, ?_, closedF, ?_⟩
    · intro u j hu
      have hj := own_outer u j hu
      have : j ≠ k := by intro e; subst e; rw [hfree] at hj; cases hj
      simp [this, hj]
    · intro u hu; by_cases h : u = t
      · subst h; exact held u (Or.inr (by rw [hpc]; rfl))
      · simp [h] at hu; exact held u hu
    · intro u j hu; by_cases h : u = t
      · subst h; simp at hu; subst hu
        refine ⟨by simp, by simp, ?_⟩
        intro e; have := own_outer u _ e; rw [hfree] at this; cases this
      · obtain ⟨a, b, c⟩ := own_inner u j (by simpa [h] using hu)
        have : j ≠ k := by intro e; subst e; rw [hfree] at b; cases b
        exact ⟨by simp [h, a], by simp [this, b], c⟩
    · intro hf u; by_cases h : u = t
      · subst h; have := drained hf u; rw [hpc] at this; cases this
      · simpa [h] using drained hf u
  | nclaimNoSlot t _ hpc _ =>
    refine ⟨own_outer, ?_, ?_, closedF, ?_⟩
    · intro u hu; by_cases h : u = t
      · subst h; exact held u (Or.inr (by rw [hpc]; rfl))
      · simp [h] at hu; exact held u hu
    · intro u j hu; by_cases h : u = t
      · subst h; simp at hu
      · obtain ⟨a, b, c⟩ := own_inner u j (by simpa [h] using hu)
        exact ⟨by simp [h, a], b, c⟩
    · intro hf u; by_cases h : u = t
      · subst h; have := drained hf u; rw [hpc] at this; cases this
      · simpa [h] using drained hf u
  | nleave t hpc =>
    -- the inner slot (if any) is t's own and not its outer one
    have rel_other : ∀ j, (∀ k, s.inner t = .slot k → j ≠ k) →
        releaseInner s.owner (s.inner t) j = s.owner j := by
      intro j hj
      cases hin : s.inner t with
      | slot k => simp [releaseInner, hj k hin]
      | none => rfl
      | noslot => rfl
    refine ⟨?_, ?_, ?_, closedF, ?_⟩
    · intro u j hu
      have hj := own_outer u j hu
      show releaseInner s.owner (s.inner t) j = some u
      rw [rel_other j ?_]; exact hj
      intro k hin e; subst e
      obtain ⟨_, b, c⟩ := own_inner t j hin
      rw [hj] at b; cases b; exact c hu
    · intro u hu; by_cases h : u = t
      · subst h; exact held u (Or.inr (by rw [hpc]; rfl))
      · simp [h] at hu; exact held u hu
    · intro u j hu; by_cases h : u = t
      · subst h; simp at hu
      · obtain ⟨a, b, c⟩ := own_inner u j (by simpa [h] using hu)
        refine ⟨by simp [h, a], ?_, c⟩
        show releaseInner s.owner (s.inner t) j = some u
        rw [rel_other j ?_]; exact b
        intro k hin e; subst e
        obtain ⟨_, b', _⟩ := own_inner t j hin
        rw [b] at b'; cases b'; exact h rfl
    · intro hf u; by_cases h : u = t
      · subst h; have := drained hf u; rw [hpc] at this; cases this
      · simpa [h] using drained hf u
  | oleave t k hpc hout =>
    have hk := own_outer t k hout
    refine ⟨?_, ?_, ?_, closedF, ?_⟩
    · intro u j hu; by_cases h : u = t
      · subst h; simp at hu
      · simp [h] at hu
        have hj := own_outer u j hu
        have : j ≠ k := by intro e; subst e; rw [hk] at hj; cases hj; exact h rfl
        simp [this, hj]
    · intro u hu; by_cases h : u = t
      · subst h; simp only [upd_same] at hu; exact absurd hu (not_held_idleish rfl)
      · simp [h] at hu ⊢; exact held u hu
    · intro u j hu; by_cases h : u = t
      · subst h; have := (own_inner u j hu).1; rw [hpc] at this; cases this
      · obtain ⟨a, b, c⟩ := own_inner u j hu
        have : j ≠ k := by intro e; subst e; rw [hk] at b; cases b; exact h rfl
        exact ⟨by simp [h, a], by simp [this, b], by simp [h, c]⟩
    · intro hf u; by_cases h : u = t
      · subst h; simp only [upd_same]; rfl
      · simpa [h] using drained hf u
  | fclose hf =>
    refine ⟨own_outer, held, own_inner, fun _ => rfl, ?_⟩
    intro h; cases h with | inl h => cases h | inr h => cases h
  | fdrain hf hall =>
    refine ⟨own_outer, held, own_inner, fun _ => closedF (by rw [hf]; simp), ?_⟩
    intro _ u
    cases hsec : inSec (s.pc u) with
    | false => rfl
    | true =>
      exfalso
      cases ho : s.outer u with
      | none => exact held u (Or.inr hsec) ho
      | some j => have := own_outer u j ho; rw [hall j] at this; cases this
  | fpause hf =>
    exact ⟨own_outer, held, own_inner, fun _ => closedF (by rw [hf]; simp),
           fun _ => drained (Or.inl hf)⟩
  | fopen hf =>
    refine ⟨own_outer, held, own_inner, ?_, ?_⟩
    · intro h; exact absurd rfl h
    · intro h; cases h with | inl h => cases h | inr h => cases h

theorem reachable_inv {K : Nat} {fix : Bool} {s : St K} (h : Reachable fix s) : Inv s := by
  induction h with
  | init => exact inv_init K
  | step _ hs ih => exact inv_step ih hs

/-- With the fix (and on master too: the safety argument does not depend on
    it), fork() never runs with a thread inside a section. -/
theorem reachable_forkSafe {K : Nat} {fix : Bool} {s : St K} (h : Reachable fix s) :
    ForkSafe s :=
  fun hf => (reachable_inv h).drained (Or.inr hf)

/-- A free slot exists or none does (constructively, by scanning). -/
theorem free_or_full {K : Nat} (o : Fin K → Option Nat) :
    (∃ k, o k = none) ∨ (∀ k, o k ≠ none) := by
  have scan : ∀ n, n ≤ K → (∃ k : Fin K, o k = none) ∨ (∀ k : Fin K, k.val < n → o k ≠ none) := by
    intro n
    induction n with
    | zero => intro _; exact Or.inr (fun k hk => absurd hk (Nat.not_lt_zero _))
    | succ n ih =>
      intro hn
      cases ih (Nat.le_of_succ_le hn) with
      | inl h => exact Or.inl h
      | inr h =>
        cases hk : o ⟨n, hn⟩ with
        | none => exact Or.inl ⟨_, hk⟩
        | some v =>
          refine Or.inr (fun k hlt => ?_)
          cases Nat.lt_or_eq_of_le (Nat.le_of_lt_succ hlt) with
          | inl hl => exact h k hl
          | inr he =>
            have : k = ⟨n, hn⟩ := Fin.ext he
            rw [this, hk]; intro e; cases e
  cases scan K (Nat.le_refl K) with
  | inl h => exact Or.inl h
  | inr h => exact Or.inr (fun k => h k k.isLt)

/-- With the fix, a nested entry can always step, full table or not. -/
theorem fixed_nested_enabled {K : Nat} (s : St K) (t : Nat) (hpc : s.pc t = nclaim) :
    ∃ s', Step true s s' := by
  cases free_or_full s.owner with
  | inl h => obtain ⟨k, hk⟩ := h; exact ⟨_, Step.nclaimSlot s t k hpc hk⟩
  | inr h => exact ⟨_, Step.nclaimNoSlot s t rfl hpc h⟩

/-- On master, a thread at a nested entry on a full table never moves: in
    every step its program counter stays `nclaim`. -/
theorem master_nested_stuck {K : Nat} (s s' : St K) (t : Nat)
    (hpc : s.pc t = nclaim) (hfull : ∀ k, s.owner k ≠ none) (hs : Step false s s') :
    s'.pc t = nclaim := by
  cases hs with
  | start u h | oclaim u _ h _ | ocheckOpen u h _ | ocheckClosed u _ h _ _
  | owait u h _ | nest u h | nleave u h | oleave u _ h _ =>
    by_cases e : t = u
    · subst e; rw [hpc] at h; cases h
    · simp [e, hpc]
  | nclaimSlot u k h hfree =>
    by_cases e : t = u
    · subst e; exact absurd hfree (hfull k)
    · simp [e, hpc]
  | nclaimNoSlot u hfix _ _ => cases hfix
  | fclose _ | fdrain _ _ | fpause _ | fopen _ => exact hpc

/-- On master, if every slot is held by a thread at a nested entry, then after
    any step every slot is still held by the same thread, still at its nested
    entry: the table never drains (no thread leaves; close() never completes). -/
theorem master_all_stuck {K : Nat} (s s' : St K) (hi : Inv s)
    (hall : ∀ k, ∃ t, s.owner k = some t ∧ s.pc t = nclaim) (hs : Step false s s') :
    ∀ k, ∃ t, s'.owner k = some t ∧ s'.pc t = nclaim := by
  have hfull : ∀ k, s.owner k ≠ none := by
    intro k h; obtain ⟨t, ht, _⟩ := hall k; rw [h] at ht; cases ht
  -- a slot owned by u means u is at nclaim
  have atN : ∀ j u, s.owner j = some u → s.pc u = nclaim := by
    intro j u h; obtain ⟨v, hv, hvpc⟩ := hall j; rw [h] at hv; cases hv; exact hvpc
  intro k
  obtain ⟨t, ht, hpc⟩ := hall k
  refine ⟨t, ?_, master_nested_stuck s s' t hpc hfull hs⟩
  cases hs with
  | start _ _ | ocheckOpen _ _ _ | owait _ _ _ | nest _ _ | fclose _ | fdrain _ _
  | fpause _ | fopen _ => exact ht
  | oclaim _ j _ hfree => exact absurd hfree (hfull j)
  | nclaimSlot _ j _ hfree => exact absurd hfree (hfull j)
  | nclaimNoSlot _ hfix _ _ => cases hfix
  | ocheckClosed u j h _ hout =>
    have := atN j u (hi.own_outer u j hout); rw [h] at this; cases this
  | oleave u j h hout =>
    have := atN j u (hi.own_outer u j hout); rw [h] at this; cases this
  | nleave u h =>
    show releaseInner s.owner (s.inner u) k = some t
    cases hin : s.inner u with
    | slot j =>
      have := atN j u (hi.own_inner u j hin).2.1; rw [h] at this; cases this
    | none => exact ht
    | noslot => exact ht

#print axioms reachable_forkSafe
#print axioms fixed_nested_enabled
#print axioms master_nested_stuck
#print axioms master_all_stuck

end SmashForkGate
