/-
  SmashStdioBufPin.lean — companion to SmashStdioBufPin.tla.

  The pin on an application setvbuf buffer, released by the fclose wrapper,
  racing the compressor and a new stream B that reuses the closed stream A's
  FILE address and pins its own buffer under the same key.

  * `Mode.detach` (the code: take A's slot out of the table before fclose,
    release that slot after): `reachable_safe`, no kernel copy ever hits a
    reclaimed buffer.
  * `Mode.early` (release before fclose) and `Mode.lookup` (release "the pin
    of this address" after fclose): `early_lost`, `lookup_lost`.
-/
namespace SmashStdioBufPin

inductive Mode where | early | lookup | detach
  deriving DecidableEq, Repr
inductive Prot where | rw | gone
  deriving DecidableEq, Repr
inductive Own where | none | a | b
  deriving DecidableEq, Repr
inductive PA where | opn | closing | closed | done
  deriving DecidableEq, Repr
inductive PB where | idle | opn | done
  deriving DecidableEq, Repr

structure S where
  pinA : Nat
  pinB : Nat
  protA : Prot
  protB : Prot
  owner : Own
  held : Own
  pcA : PA
  pcB : PB
  lost : Bool
  deriving DecidableEq, Repr

def init : S := ⟨1, 0, .rw, .rw, .a, .none, .opn, .idle, false⟩

inductive Step (m : Mode) : S → S → Prop where
  | closeEarly (s : S) : m = .early → s.pcA = .opn →
      Step m s { s with pcA := .closing, pinA := 0, owner := .none }
  | closeLookup (s : S) : m = .lookup → s.pcA = .opn → Step m s { s with pcA := .closing }
  | closeDetach (s : S) : m = .detach → s.pcA = .opn →
      Step m s { s with pcA := .closing, held := s.owner, owner := .none }
  | flush (s : S) : s.pcA = .closing →
      Step m s { s with pcA := .closed, lost := s.lost || decide (s.protA ≠ .rw) }
  | relEarly (s : S) : m = .early → s.pcA = .closed → Step m s { s with pcA := .done }
  | relLookupA (s : S) : m = .lookup → s.pcA = .closed → s.owner = .a →
      Step m s { s with pcA := .done, pinA := 0, owner := .none }
  | relLookupB (s : S) : m = .lookup → s.pcA = .closed → s.owner = .b →
      Step m s { s with pcA := .done, pinB := 0, owner := .none }
  | relLookupNone (s : S) : m = .lookup → s.pcA = .closed → s.owner = .none →
      Step m s { s with pcA := .done }
  | relDetach (s : S) : m = .detach → s.pcA = .closed →
      Step m s { s with pcA := .done, pinA := 0, held := .none }
  | bOpen (s : S) : s.pcB = .idle → (s.pcA = .closed ∨ s.pcA = .done) →
      Step m s { s with pcB := .opn, pinB := 1, owner := .b, protB := .rw }
  | bUse (s : S) : s.pcB = .opn →
      Step m s { s with pcB := .done, lost := s.lost || decide (s.protB ≠ .rw) }
  | reclaimA (s : S) : s.pinA = 0 → s.protA = .rw → Step m s { s with protA := .gone }
  | reclaimB (s : S) : s.pinB = 0 → s.protB = .rw → Step m s { s with protB := .gone }

inductive Reachable (m : Mode) : S → Prop where
  | init : Reachable m init
  | step {s t : S} : Reachable m s → Step m s t → Reachable m t

/-- Inductive invariant of the code's order (detach mode). -/
def J (s : S) : Prop :=
  ((s.pcA = .opn ∨ s.pcA = .closing) → s.pinA = 1 ∧ s.protA = .rw)
  ∧ (s.pcB = .opn → s.pinB = 1 ∧ s.protB = .rw)
  ∧ s.lost = false

theorem j_init : J init := by
  refine ⟨fun _ => ⟨rfl, rfl⟩, fun h => ?_, rfl⟩
  cases h

theorem j_step (s t : S) (h : J s) (hs : Step .detach s t) : J t := by
  obtain ⟨ha, hb, hl⟩ := h
  cases hs with
  | closeEarly hm _ => exact absurd hm (by decide)
  | closeLookup hm _ => exact absurd hm (by decide)
  | closeDetach _ hpc =>
      refine ⟨fun _ => ha (Or.inl hpc), hb, hl⟩
  | flush hpc =>
      have hw := (ha (Or.inr hpc)).2
      refine ⟨fun h' => ?_, hb, ?_⟩
      · cases h' with
        | inl h1 => cases h1
        | inr h1 => cases h1
      · show (s.lost || decide (s.protA ≠ Prot.rw)) = false
        rw [hl, hw]; decide
  | relEarly hm _ => exact absurd hm (by decide)
  | relLookupA hm _ _ => exact absurd hm (by decide)
  | relLookupB hm _ _ => exact absurd hm (by decide)
  | relLookupNone hm _ _ => exact absurd hm (by decide)
  | relDetach _ hpc =>
      refine ⟨fun h' => ?_, hb, hl⟩
      cases h' with
      | inl h1 => cases h1
      | inr h1 => cases h1
  | bOpen _ hpc =>
      refine ⟨fun h' => ?_, fun _ => ⟨rfl, rfl⟩, hl⟩
      cases hpc with
      | inl h2 => cases h' with
        | inl h1 => rw [h2] at h1; cases h1
        | inr h1 => rw [h2] at h1; cases h1
      | inr h2 => cases h' with
        | inl h1 => rw [h2] at h1; cases h1
        | inr h1 => rw [h2] at h1; cases h1
  | bUse hpc =>
      have hw := (hb hpc).2
      refine ⟨ha, (fun h' => by cases h'), ?_⟩
      show (s.lost || decide (s.protB ≠ Prot.rw)) = false
      rw [hl, hw]; decide
  | reclaimA hz _ =>
      refine ⟨fun h' => ?_, hb, hl⟩
      have := (ha h').1
      rw [hz] at this; cases this
  | reclaimB hz _ =>
      refine ⟨ha, fun h' => ?_, hl⟩
      have := (hb h').1
      rw [hz] at this; cases this

theorem reachable_safe {s : S} (h : Reachable .detach s) : s.lost = false := by
  have : J s := by
    induction h with
    | init => exact j_init
    | step _ hs ih => exact j_step _ _ ih hs
  exact this.2.2

/-- Release before fclose: the final flush reads a reclaimed buffer. -/
theorem early_lost : ∃ s, Reachable .early s ∧ s.lost = true := by
  let s1 : S := { init with pcA := .closing, pinA := 0, owner := .none }
  let s2 : S := { s1 with protA := .gone }
  let s3 : S := { s2 with pcA := .closed, lost := true }
  have r1 : Reachable .early s1 := .step .init (Step.closeEarly init rfl rfl)
  have r2 : Reachable .early s2 := .step r1 (Step.reclaimA s1 rfl rfl)
  have r3 : Reachable .early s3 := .step r2 (Step.flush s2 rfl)
  exact ⟨s3, r3, rfl⟩

/-- Release by address after fclose: B's pin is dropped. -/
theorem lookup_lost : ∃ s, Reachable .lookup s ∧ s.lost = true := by
  let s1 : S := { init with pcA := .closing }
  let s2 : S := { s1 with pcA := .closed, lost := false }
  let s3 : S := { s2 with pcB := .opn, pinB := 1, owner := .b, protB := .rw }
  let s4 : S := { s3 with pcA := .done, pinB := 0, owner := .none }
  let s5 : S := { s4 with protB := .gone }
  let s6 : S := { s5 with pcB := .done, lost := true }
  have r1 : Reachable .lookup s1 := .step .init (Step.closeLookup init rfl rfl)
  have r2 : Reachable .lookup s2 := .step r1 (Step.flush s1 rfl)
  have r3 : Reachable .lookup s3 := .step r2 (Step.bOpen s2 rfl (Or.inl rfl))
  have r4 : Reachable .lookup s4 := .step r3 (Step.relLookupB s3 rfl rfl rfl)
  have r5 : Reachable .lookup s5 := .step r4 (Step.reclaimB s4 rfl rfl)
  have r6 : Reachable .lookup s6 := .step r5 (Step.bUse s5 rfl)
  exact ⟨s6, r6, rfl⟩

end SmashStdioBufPin

#print axioms SmashStdioBufPin.reachable_safe
#print axioms SmashStdioBufPin.early_lost
#print axioms SmashStdioBufPin.lookup_lost
