/-
  SmashPhase3Pin.lean — companion to SmashPhase3Pin.tla.

  A page pin (pinWaitPage: lock, pins++, settle AM -> PROT_RW/ACTIVE, unlock)
  racing Phase 3's PROT_READ arm (flushPhase3Run). The pinning thread's
  kernel side consumes a message, then writes the pinned page; a write into
  a PROT_READ page fails and the message is lost.

  * `locked = true`  (PR #175): mprotect(PROT_READ) inside the locked
    section, after the pin check. `reachable_safe`: in every reachable
    state the in-flight page is writable and no message is lost.
  * `locked = false` (pre-#175): unlock, then mprotect. `buggy_lost`: a
    concrete reachable state with the pinned page PROT_READ while the kernel
    write is in flight, and the message lost.
-/
namespace SmashPhase3Pin

inductive St where | active | am
  deriving DecidableEq, Repr
inductive Prot where | rw | ro
  deriving DecidableEq, Repr
inductive CPC where | idle | cas | gap
  deriving DecidableEq, Repr
inductive KPC where | idle | pinned | consumed | wrote
  deriving DecidableEq, Repr

structure S where
  st : St
  prot : Prot
  pins : Nat
  cpc : CPC
  kpc : KPC
  lost : Bool
  deriving DecidableEq, Repr

def init : S := ⟨.active, .rw, 0, .idle, .idle, false⟩

/-- One atomic step. Every step that holds the page lock is one step; the
    pre-#175 unlocked mprotect is the separate `p3prot` step from `cpc = gap`. -/
inductive Step (locked : Bool) : S → S → Prop where
  | p3cas (s : S) : s.cpc = .idle → s.st = .active →
      Step locked s { s with st := .am, cpc := .cas }
  | p3flushSkip (s : S) : s.cpc = .cas → s.st ≠ .am → Step locked s { s with cpc := .idle }
  | p3flushPinned (s : S) : s.cpc = .cas → s.st = .am → s.pins > 0 →
      Step locked s { s with st := .active, cpc := .idle }
  | p3flushLocked (s : S) : locked = true → s.cpc = .cas → s.st = .am → s.pins = 0 →
      Step locked s { s with prot := .ro, cpc := .idle }
  | p3flushUnlock (s : S) : locked = false → s.cpc = .cas → s.st = .am → s.pins = 0 →
      Step locked s { s with cpc := .gap }
  | p3prot (s : S) : s.cpc = .gap → Step locked s { s with prot := .ro, cpc := .idle }
  | appFault (s : S) : s.prot ≠ .rw → Step locked s { s with prot := .rw, st := .active }
  | kpinAM (s : S) : s.kpc = .idle → s.st = .am →
      Step locked s { s with pins := s.pins + 1, kpc := .pinned, st := .active, prot := .rw }
  | kpinActive (s : S) : s.kpc = .idle → s.st = .active →
      Step locked s { s with pins := s.pins + 1, kpc := .pinned }
  | kconsume (s : S) : s.kpc = .pinned → Step locked s { s with kpc := .consumed }
  | kwrite (s : S) : s.kpc = .consumed →
      Step locked s { s with kpc := .wrote, lost := s.lost || decide (s.prot ≠ .rw) }
  | kunpin (s : S) : s.kpc = .wrote → Step locked s { s with kpc := .idle, pins := s.pins - 1 }

inductive Reachable (locked : Bool) : S → Prop where
  | init : Reachable locked init
  | step {s t : S} : Reachable locked s → Step locked s t → Reachable locked t

def InFlightWritable (s : S) : Prop := s.kpc = .consumed → s.prot = .rw

/-- Inductive invariant of the #175 order. -/
def Inv (s : S) : Prop :=
  s.cpc ≠ .gap
  ∧ (s.pins = if s.kpc = .idle then 0 else 1)
  ∧ (s.st = .active → s.prot = .rw)
  ∧ (s.pins > 0 → s.prot = .rw)
  ∧ s.lost = false

theorem inv_init : Inv init := by
  refine ⟨?_, ?_, ?_, ?_, ?_⟩ <;> simp [init]

theorem inv_step (s t : S) (h : Inv s) (hs : Step true s t) : Inv t := by
  obtain ⟨hg, hp, ha, hpr, hl⟩ := h
  cases hs with
  | p3cas _ _ => exact ⟨by simp, hp, by simp, hpr, hl⟩
  | p3flushSkip _ _ => exact ⟨by simp, hp, ha, hpr, hl⟩
  | p3flushPinned _ _ h3 => exact ⟨by simp, hp, fun _ => hpr h3, hpr, hl⟩
  | p3flushLocked _ _ h2 h3 =>
      refine ⟨by simp, hp, ?_, ?_, hl⟩
      · intro hst; rw [h2] at hst; cases hst
      · intro hgt; rw [h3] at hgt; exact absurd hgt (Nat.lt_irrefl 0)
  | p3flushUnlock h0 _ _ _ => exact absurd h0 (by decide)
  | p3prot h1 => exact absurd h1 hg
  | appFault _ => exact ⟨hg, hp, by simp, by simp, hl⟩
  | kpinAM h1 _ =>
      refine ⟨hg, ?_, by simp, by simp, hl⟩
      simp [h1] at hp; simp [hp]
  | kpinActive h1 h2 =>
      refine ⟨hg, ?_, ha, fun _ => ha h2, hl⟩
      simp [h1] at hp; simp [hp]
  | kconsume h1 => exact ⟨hg, by simp [h1] at hp; simp [hp], ha, hpr, hl⟩
  | kwrite h1 =>
      have hpos : s.pins > 0 := by simp [h1] at hp; rw [hp]; exact Nat.one_pos
      refine ⟨hg, by simp [h1] at hp; simp [hp], ha, hpr, ?_⟩
      simp [hl, hpr hpos]
  | kunpin h1 =>
      refine ⟨hg, ?_, ha, ?_, hl⟩
      · simp [h1] at hp; simp [hp]
      · intro hgt; simp [h1] at hp; simp [hp] at hgt

theorem reachable_inv {s : S} (h : Reachable true s) : Inv s := by
  induction h with
  | init => exact inv_init
  | step _ hs ih => exact inv_step _ _ ih hs

/-- PR #175: the in-flight page is writable and no message is lost, in every
    reachable state. -/
theorem reachable_safe {s : S} (h : Reachable true s) : InFlightWritable s ∧ s.lost = false := by
  obtain ⟨_, hp, _, hpr, hl⟩ := reachable_inv h
  refine ⟨fun hk => hpr ?_, hl⟩
  simp [hk] at hp; rw [hp]; exact Nat.one_pos

/-- Pre-#175: CAS, flush drops the lock, the pin settles the page, consume,
    the unlocked PROT_READ lands, write: the message is lost. -/
theorem buggy_lost : ∃ s, Reachable false s ∧ ¬ InFlightWritable s ∧ ∃ t, Reachable false t ∧ t.lost = true := by
  let s1 : S := { init with st := .am, cpc := .cas }
  let s2 : S := { s1 with cpc := .gap }
  let s3 : S := { s2 with pins := 1, kpc := .pinned, st := .active, prot := .rw }
  let s4 : S := { s3 with kpc := .consumed }
  let s5 : S := { s4 with prot := .ro, cpc := .idle }
  let s6 : S := { s5 with kpc := .wrote, lost := true }
  have r1 : Reachable false s1 := .step .init (Step.p3cas init rfl rfl)
  have r2 : Reachable false s2 := .step r1 (Step.p3flushUnlock s1 rfl rfl rfl rfl)
  have r3 : Reachable false s3 := .step r2 (Step.kpinAM s2 rfl rfl)
  have r4 : Reachable false s4 := .step r3 (Step.kconsume s3 rfl)
  have r5 : Reachable false s5 := .step r4 (Step.p3prot s4 rfl)
  have r6 : Reachable false s6 := .step r5 (Step.kwrite s5 rfl)
  refine ⟨s5, r5, ?_, s6, r6, rfl⟩
  intro h
  have h' := h rfl
  cases h'

end SmashPhase3Pin

#print axioms SmashPhase3Pin.reachable_safe
#print axioms SmashPhase3Pin.buggy_lost
